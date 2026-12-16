"""Host regression tests for Raven DVR native cadence selection, timing audits, and lifecycle (issue #63).

Verifies:
1. `dvr_parse_standard` handles numeric (`standard=1/2/0`) and string (`NTSC`/`PAL`) analog status.
2. `dvr_select_rate` selects 60000/1001 (NTSC) and 50/1 (PAL) on recording start, leaves unknown
   standard alone, and restores DJI's original rate when idle without overwriting an O4 rate.
3. `dvr_audit_capture` and read-only `dvr_audit_mov_fd` distinguish full-rate (50 / 59.94 fps)
   vs half-rate (25 / 29.97 fps) vs irregular/short/non-monotonic streams and duration discrepancies
   without ever fabricating timing or stretching playback.
4. Mocked `record.c` lifecycle tests: NTSC & PAL config/restore, readback verification and failed
   `set_param` fallback, unknown standard, delayed start, rapid restart, `STOPPING` guard, analog
   exit stop + rate handoff, external auto-stop, O4 digital rate change preservation, and
   preservation of `bgrec_cache` invalidation.
"""

from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
NATIVE_UI = ROOT / "tinkerglass" / "twotoz_analog" / "native_ui"
SDK_DIR = ROOT / "standalone" / "runtime" / "sdk"


def _write_stubs(stubs: Path):
    sp_dir = stubs / "sys"
    sp_dir.mkdir(parents=True, exist_ok=True)
    (sp_dir / "system_properties.h").write_text(
        "#ifndef TEST_SYSPROPS_H\n#define TEST_SYSPROPS_H\n#define PROP_VALUE_MAX 92\nstatic int __system_property_get(const char *k, char *v);\n#endif\n",
        encoding="utf-8",
    )
    (stubs / "dlfcn.h").write_text(
        "#ifndef TEST_DLFCN_H\n#define TEST_DLFCN_H\n#define RTLD_DEFAULT ((void *)0)\n#define RTLD_NEXT ((void *)-1)\nstatic inline void *dlsym(void *h, const char *s) { (void)h; (void)s; return (void *)0; }\n#endif\n",
        encoding="utf-8",
    )
    if sys.platform == "win32":
        (stubs / "pthread.h").write_text(
            """
#ifndef TEST_PTHREAD_H
#define TEST_PTHREAD_H
typedef int pthread_mutex_t;
#define PTHREAD_MUTEX_INITIALIZER 0
static inline int pthread_mutex_lock(pthread_mutex_t *m) { (void)m; return 0; }
static inline int pthread_mutex_unlock(pthread_mutex_t *m) { (void)m; return 0; }
#endif
""",
            encoding="utf-8",
        )
        (stubs / "dirent.h").write_text(
            """
#ifndef TEST_DIRENT_H
#define TEST_DIRENT_H
#include <io.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
struct dirent { char d_name[260]; };
typedef struct {
    intptr_t handle;
    int first;
    struct _finddata_t fd;
    struct dirent ent;
} DIR;
static inline DIR *opendir(const char *p) {
    char pat[300];
    snprintf(pat, sizeof pat, "%s/*", p);
    DIR *d = (DIR *)calloc(1, sizeof *d);
    if (!d) return (DIR *)0;
    d->handle = _findfirst(pat, &d->fd);
    if (d->handle == -1) { free(d); return (DIR *)0; }
    d->first = 1;
    return d;
}
static inline struct dirent *readdir(DIR *d) {
    if (!d) return (struct dirent *)0;
    if (d->first) { d->first = 0; }
    else if (_findnext(d->handle, &d->fd) != 0) return (struct dirent *)0;
    snprintf(d->ent.d_name, sizeof d->ent.d_name, "%s", d->fd.name);
    return &d->ent;
}
static inline int closedir(DIR *d) {
    if (!d) return 0;
    _findclose(d->handle);
    free(d);
    return 0;
}
#endif
""",
            encoding="utf-8",
        )


def _compile_and_run(src_c: Path, exe: Path, include_dirs: list[Path], extra_flags=None):
    cmd = [
        sys.executable, "-m", "ziglang", "cc",
        "-O2", "-UNDEBUG", "-Wall", "-Wextra",
        *[f"-I{d}" for d in include_dirs],
        str(src_c),
        "-o", str(exe),
    ]
    if extra_flags:
        cmd.extend(extra_flags)
    res = subprocess.run(cmd, capture_output=True, text=True)
    assert res.returncode == 0, f"compile failed:\n{res.stdout}\n{res.stderr}"
    run = subprocess.run([str(exe)], capture_output=True, text=True)
    assert run.returncode == 0, f"binary failed ({run.returncode}):\n{run.stdout}\n{run.stderr}"


def _build_mov_bytes(timescale: int, samples: int, sample_dt: int) -> bytes:
    """Build a minimal valid ISO-BMFF (.MOV) file containing moov/trak/mdia(mdhd,hdlr)/minf/stbl/stts."""
    def box(tag: bytes, payload: bytes) -> bytes:
        return struct.pack(">I4s", 8 + len(payload), tag) + payload

    # mdhd version 0: 4B ver/flags + 4B ctime + 4B mtime + 4B timescale + 4B dur + 4B lang/qual
    duration = samples * sample_dt
    mdhd = box(b"mdhd", struct.pack(">IIIIII", 0, 0, 0, timescale, duration, 0))
    hdlr = box(b"hdlr", struct.pack(">II4s", 0, 0, b"vide") + b"\x00" * 12)
    stts = box(b"stts", struct.pack(">IIII", 0, 1, samples, sample_dt))
    stbl = box(b"stbl", stts)
    minf = box(b"minf", stbl)
    mdia = box(b"mdia", mdhd + hdlr + minf)
    trak = box(b"trak", mdia)
    moov = box(b"moov", trak)
    ftyp = box(b"ftyp", b"qt  \x00\x00\x00\x00qt  ")
    return ftyp + moov


def test_dvr_timing_cadence_rate_and_mov_audit(tmp_path):
    ntsc_full = tmp_path / "ntsc_full.mov"
    ntsc_half = tmp_path / "ntsc_half.mov"
    pal_full = tmp_path / "pal_full.mov"
    nonmono_mov = tmp_path / "nonmono.mov"
    bad_mov = tmp_path / "bad.mov"

    ntsc_full.write_bytes(_build_mov_bytes(60000, 600, 1001))    # 10.01 s @ 59.94 fps
    ntsc_half.write_bytes(_build_mov_bytes(60000, 300, 2002))    # 10.01 s @ 29.97 fps
    pal_full.write_bytes(_build_mov_bytes(50000, 500, 1000))     # 10.00 s @ 50.00 fps
    nonmono_mov.write_bytes(_build_mov_bytes(50000, 500, 0))     # zero delta -> non-monotonic
    bad_mov.write_bytes(b"NOTAMOV0000000000000000")

    src = tmp_path / "test_dvr_audit.c"
    exe = tmp_path / ("test_dvr_audit.exe" if sys.platform == "win32" else "test_dvr_audit")

    src.write_text(
        f"""
#include <assert.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>

#ifdef _WIN32
#include <io.h>
#include <BaseTsd.h>
typedef SSIZE_T ssize_t;
static inline ssize_t pread(int fd, void *buf, size_t n, off_t off) {{
    if (_lseeki64(fd, (long long)off, 0) < 0) return -1;
    return _read(fd, buf, (unsigned)n);
}}
#else
#include <unistd.h>
#endif

#include "dvr_timing.h"

static void audit_mov_path(const char *path, double wall_s, int std, struct dvr_audit_result *out, int expect_rc) {{
    struct stat st;
    int fd = open(path, O_RDONLY);
    assert(fd >= 0 && fstat(fd, &st) == 0);
    int rc = dvr_audit_mov_fd(fd, (uint64_t)st.st_size, wall_s, std, out);
    close(fd);
    assert(rc == expect_rc);
}}

int main(void) {{
    /* 1. Standard parsing */
    assert(dvr_parse_standard("state=viewing\\nstandard=1\\n") == DVR_STD_NTSC);
    assert(dvr_parse_standard("state=viewing\\nstandard=2\\n") == DVR_STD_PAL);
    assert(dvr_parse_standard("standard=NTSC\\n") == DVR_STD_NTSC);
    assert(dvr_parse_standard("standard=PAL") == DVR_STD_PAL);
    assert(dvr_parse_standard("state=paused\\nstandard=0\\n") == DVR_STD_NONE);
    assert(dvr_parse_standard(NULL) == DVR_STD_NONE);

    /* 2. Rational FPS selection & idle restoration */
    uint32_t tn = 0, td = 0;
    const uint32_t DJI60 = 60u * 65536u, DJI_DEN = 65536u;
    assert(dvr_select_rate(1, DVR_STD_NTSC, 1, 1, DJI60, DJI_DEN, DJI60, DJI_DEN, &tn, &td) == 1);
    assert(tn == 60000u && td == 1001u);
    assert(dvr_select_rate(1, DVR_STD_NTSC, 1, 1, DJI60, DJI_DEN, 60000u, 1001u, &tn, &td) == 0);
    assert(dvr_select_rate(1, DVR_STD_PAL, 1, 1, DJI60, DJI_DEN, DJI60, DJI_DEN, &tn, &td) == 1);
    assert(tn == 50u && td == 1u);
    assert(dvr_select_rate(1, DVR_STD_PAL, 1, 1, 50u * DJI_DEN, DJI_DEN, 50u * DJI_DEN, DJI_DEN, &tn, &td) == 0);
    assert(dvr_select_rate(1, DVR_STD_NONE, 1, 1, DJI60, DJI_DEN, DJI60, DJI_DEN, &tn, &td) == 0);
    assert(dvr_select_rate(0, 0, 1, 0, DJI60, DJI_DEN, 60000u, 1001u, &tn, &td) == 1 && tn == DJI60 && td == DJI_DEN);
    assert(dvr_select_rate(0, 0, 1, 1, DJI60, DJI_DEN, 60000u, 1001u, &tn, &td) == 0);
    assert(dvr_select_rate(0, 0, 0, 0, DJI60, DJI_DEN, 60000u, 1001u, &tn, &td) == 0);
    /* DJI O4 fixed rate untouched when idle */
    assert(dvr_select_rate(0, 0, 1, 0, DJI60, DJI_DEN, 50u * DJI_DEN, DJI_DEN, &tn, &td) == 0);
    assert(dvr_select_rate(1, DVR_STD_NTSC, 1, 1, 0, 0, 1, 0, &tn, &td) == 0);

    /* 3. Capture cadence audit: NTSC full vs half vs irregular/non-monotonic */
    uint64_t pts[120];
    for (int i = 0; i < 120; i++) pts[i] = 1000000000ULL + (uint64_t)i * 16683333ULL;
    struct dvr_audit_result r;
    dvr_audit_capture(pts, 120u, 120u, 120.0 * (1001.0 / 60000.0), DVR_STD_NTSC, &r);
    assert(r.cadence == DVR_CADENCE_FULL && r.monotonic_ok && r.duration_ok);

    /* Half rate (29.97 unique fps) must NOT be mislabeled full-rate */
    uint64_t pts_half[60];
    for (int i = 0; i < 60; i++) pts_half[i] = 1000000000ULL + (uint64_t)i * 33366667ULL;
    dvr_audit_capture(pts_half, 60u, 60u, 60.0 * (1001.0 / 30000.0), DVR_STD_NTSC, &r);
    assert(r.cadence == DVR_CADENCE_HALF && r.monotonic_ok && r.dropped_intervals == 59u);

    /* Duplicate repeated frames stretched to 60 entries do NOT fake unique_fps >= 59.94 */
    dvr_audit_capture(pts, 120u, 60u, 120.0 * (1001.0 / 60000.0), DVR_STD_NTSC, &r);
    assert(r.repeated_frames == 60u && r.cadence == DVR_CADENCE_HALF);

    /* Non-monotonic PTS detected cleanly */
    pts[25] = pts[24];
    dvr_audit_capture(pts, 120u, 120u, 2.002, DVR_STD_NTSC, &r);
    assert(!r.monotonic_ok && r.non_monotonic == 1u && r.cadence == DVR_CADENCE_IRREGULAR);

    /* Short clip */
    dvr_audit_capture(pts_half, 5u, 5u, 0.16, DVR_STD_NTSC, &r);
    assert(r.cadence == DVR_CADENCE_SHORT);

    /* 4. ISO-BMFF (.MOV) read-only audits */
    audit_mov_path("{ntsc_full.as_posix()}", 10.01, DVR_STD_NTSC, &r, 0);
    assert(r.cadence == DVR_CADENCE_FULL && r.duration_ok && r.monotonic_ok && r.frames == 600u);

    audit_mov_path("{ntsc_half.as_posix()}", 10.01, DVR_STD_NTSC, &r, 0);
    assert(r.cadence == DVR_CADENCE_HALF && r.duration_ok && r.frames == 300u);

    audit_mov_path("{pal_full.as_posix()}", 10.00, DVR_STD_PAL, &r, 0);
    assert(r.cadence == DVR_CADENCE_FULL && r.duration_ok && r.frames == 500u);

    audit_mov_path("{nonmono_mov.as_posix()}", 10.00, DVR_STD_PAL, &r, 0);
    assert(!r.monotonic_ok && r.cadence == DVR_CADENCE_IRREGULAR);

    audit_mov_path("{bad_mov.as_posix()}", 10.00, DVR_STD_PAL, &r, -1);
    return 0;
}}
""",
        encoding="utf-8",
    )

    _compile_and_run(src, exe, [NATIVE_UI], extra_flags=["-lm"])


def test_dvr_record_lifecycle_and_rate_handoff(tmp_path):
    stubs = tmp_path / "stubs"
    _write_stubs(stubs)

    dcim = tmp_path / "DCIM" / "100MEDIA"
    dcim.mkdir(parents=True)
    # Only DJI_0001.MOV exists initially; DJI_0002.MOV is written during Step 5 recording.
    old_mov = dcim / "DJI_0001.MOV"
    new_mov = dcim / "DJI_0002.MOV"
    old_mov.write_bytes(_build_mov_bytes(50000, 100, 1000))

    src = tmp_path / "test_record_lifecycle.c"
    exe = tmp_path / ("test_record_lifecycle.exe" if sys.platform == "win32" else "test_record_lifecycle")
    record_c = (NATIVE_UI / "record.c").as_posix()

    src.write_text(
        f"""
#include <assert.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <io.h>
#include <BaseTsd.h>
typedef SSIZE_T ssize_t;
static inline ssize_t pread(int fd, void *buf, size_t n, off_t off) {{
    if (_lseeki64(fd, (long long)off, 0) < 0) return -1;
    return _read(fd, buf, (unsigned)n);
}}
#define O_CLOEXEC _O_BINARY
#else
#include <unistd.h>
#endif

static int g_analog_flag = 1;
int stock_ui_analog(void) {{ return g_analog_flag; }}

static int __system_property_get(const char *k, char *v) {{
    if (!strcmp(k, "ro.build.version.incremental")) {{ strcpy(v, "38460"); return 5; }}
    v[0] = 0; return 0;
}}

#include "record.c"

/* Mock RecordManager & libMediaRecorderClient.so param functions */
static struct {{
    int state, start_fails, set_fails, start_slow;
    uint32_t num, den;
    uint8_t mgr[64];
    void *instance;
    int starts, stops, set_calls, logs;
}} M;

#define DJI60 (60u * 65536u)
#define DJI_DEN 65536u

static void *mock_get(void) {{ return M.mgr; }}
static int mock_start(void *rm) {{ (void)rm; M.starts++; if (M.start_fails) return M.start_fails; if (!M.start_slow) M.state = STARTING; return 0; }}
static int mock_stop(void *rm) {{ (void)rm; M.stops++; M.state = STOPPING; return 0; }}
static int mock_state(void *rm) {{ (void)rm; return M.state; }}
static int mock_get_param(void *h, void *p) {{
    (void)h; rec_param_t *rp = (rec_param_t *)p;
    rp->fps_num = M.num; rp->fps_den = M.den;
    return 0;
}}
static int mock_set_param(void *h, void *p) {{
    (void)h; rec_param_t *rp = (rec_param_t *)p;
    M.set_calls++;
    if (!M.set_fails) {{ M.num = rp->fps_num; M.den = rp->fps_den; }}
    return M.set_fails;
}}
static void mock_log(char level, const char *comp, const char *fmt, ...) {{
    (void)level; (void)comp; (void)fmt; M.logs++;
}}
static int mock_path(int kind, const char *rel, char *out, int cap) {{
    (void)rel;
    if (kind == TG_PATH_KIND_DATA) {{
        return snprintf(out, (size_t)cap, "%s", "{tmp_path.as_posix()}");
    }}
    return -1;
}}

int main(void) {{
    const tg_host host = {{ .mod_id = "twotoz_analog", .log = mock_log, .path = mock_path }};
    H = &host;
    bgrec_cache_init(&g_bgrec, 1);
    REC_STORE(g_bgrec_ready, 1);
    snprintf(g_note, sizeof g_note, "%s/recorder.rate", "{tmp_path.as_posix()}");
    g_dcim = "{(tmp_path / 'DCIM').as_posix()}";

    R.get = mock_get; R.start = mock_start; R.stop = mock_stop; R.state = mock_state; R.instance = &M.instance;
    P.get = mock_get_param; P.set = mock_set_param;
    *(void **)(M.mgr + RM_HANDLE) = M.mgr;
    M.instance = M.mgr;
    M.state = IDLE; M.num = DJI60; M.den = DJI_DEN;

    /* Populate bgrec cache entry to prove record_press invalidates it */
    g_bgrec.valid = 1;
    uint8_t dummy[BGREC_PARAM_SIZE];
    memset(dummy, 0, sizeof dummy);

    /* 1. Unknown standard: starts without mutating DJI rate */
    record_step(1, "state=viewing\\nstandard=0\\n");
    assert(record_press(BY_QUICK_BAR, 0) == 1);
    assert(M.starts == 1 && M.state == STARTING && M.num == DJI60 && !g_bgrec.valid);
    M.state = IDLE; record_step(1, "state=viewing\\nstandard=0\\n");
    assert(M.num == DJI60);

    /* 2. NTSC start sets 60000/1001; long press & motor events ignored */
    assert(record_press(BY_QUICK_BAR, 1) == 1 && M.starts == 1);
    assert(record_press(BY_MOTOR_UP, 0) == 1 && M.starts == 1);
    record_step(1, "state=viewing\\nstandard=1\\n");
    assert(record_press(BY_RC, 0) == 1);
    assert(M.starts == 2 && M.num == 60000u && M.den == 1001u && P.lent == 1);
    M.state = RECORDING; record_step(1, "state=viewing\\nstandard=1\\n");
    assert(M.num == 60000u && M.den == 1001u);

    /* Stopping -> STOPPING prevents duplicate stop/start toggle */
    assert(record_press(BY_RC, 0) == 1 && M.stops == 1 && M.state == STOPPING);
    assert(record_press(BY_RC, 0) == 1 && M.stops == 1 && M.starts == 2);
    M.state = IDLE; record_step(1, "state=viewing\\nstandard=1\\n");
    assert(M.num == DJI60 && M.den == DJI_DEN && !P.lent);

    /* 3. PAL start sets 50/1 and leaving analog stops + restores DJI rate */
    record_step(1, "state=viewing\\nstandard=2\\n");
    assert(record_press(BY_QUICK_BAR, 0) == 1);
    assert(M.num == 50u && M.den == 1u && M.state == STARTING);
    M.state = RECORDING; record_step(1, "state=viewing\\nstandard=2\\n");
    g_analog_flag = 0;
    record_step(0, "");
    assert(M.stops == 2 && M.state == STOPPING);
    M.state = IDLE; record_step(0, "");
    assert(M.num == DJI60 && M.den == DJI_DEN && !P.lent);

    /* 4. Delayed start + failed set_param fallback retains safe start */
    g_analog_flag = 1;
    record_step(1, "state=viewing\\nstandard=1\\n");
    M.start_slow = 1;
    assert(record_press(BY_RC, 0) == 1);
    record_step(1, "state=viewing\\nstandard=1\\n");
    assert(M.num == 60000u && M.den == 1001u); /* kept while start pending */
    M.start_slow = 0; M.state = RECORDING; record_step(1, "state=viewing\\nstandard=1\\n");
    M.state = IDLE; record_step(1, "state=viewing\\nstandard=1\\n");
    assert(M.num == DJI60);

    M.set_fails = -1;
    assert(record_press(BY_RC, 0) == 1);
    assert(M.state == STARTING && M.num == DJI60 && !P.lent);
    M.set_fails = 0; M.state = IDLE; record_step(1, "state=viewing\\nstandard=1\\n");

    /* 5. Read-only DCIM audit completes cleanly once stopped */
    REC_STORE(F.armed, 0);
    memcpy(g_last_mov, "100MEDIA/DJI_0001.MOV", 22);
    assert(record_press(BY_RC, 0) == 1);
    M.state = RECORDING; record_step(1, "state=viewing\\nstandard=2\\n");
    FILE *mf = fopen("{new_mov.as_posix()}", "wb");
    assert(mf != NULL);
    /* Write a valid MOV header+moov matching old_mov layout */
    uint8_t movbuf[256];
    FILE *of = fopen("{old_mov.as_posix()}", "rb");
    size_t ml = fread(movbuf, 1, sizeof movbuf, of);
    fclose(of);
    assert(ml > 16u && fwrite(movbuf, 1, ml, mf) == ml);
    fclose(mf);
    M.state = IDLE; record_step(1, "state=viewing\\nstandard=2\\n");
    assert(!REC_LOAD(F.armed) && strcmp(g_last_mov, "100MEDIA/DJI_0002.MOV") == 0);

    /* 6. O4 rate set while idle is never overwritten by analog restore */
    uint32_t dji50 = 50u * DJI_DEN;
    M.num = dji50; M.den = DJI_DEN;
    record_step(1, "state=viewing\\nstandard=1\\n");
    assert(M.num == dji50 && M.den == DJI_DEN);
    return 0;
}}
""",
        encoding="utf-8",
    )

    _compile_and_run(src, exe, [stubs, NATIVE_UI, SDK_DIR], extra_flags=["-lm"])
