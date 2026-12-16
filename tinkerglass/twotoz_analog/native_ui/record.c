/*
 * record — DJI native recorder bridge & cadence/timing verification while analog is active
 * (Goggles 3, fw 01.00.1600). Adapted from Tinkerglass mods/analog/record.c (AGPL-3.0-or-later).
 *
 * Uses only supported RecordManager / libMediaRecorderClient.so public APIs (no protected
 * service patching or container re-timing/stretching). Post-stop container checks are
 * strictly read-only diagnostics distinguishing requested, applied, and actual cadence.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dirent.h>
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/system_properties.h>
#include <time.h>
#include <unistd.h>

#include "bgrec_cache.h"
#include "dvr_timing.h"
#include "record.h"
#include "stock_ui.h"

enum { BY_QUICK_BAR = RECORD_BY_QUICK_BAR, BY_TOOL_BAR, BY_DEBUG_UI, BY_RC, BY_MOTOR_UP, BY_MOTOR_OFF };
enum { IDLE = 1, STARTING, RECORDING, STOPPING };

#define REC_PARAM_FPS    (1u << 6)
#define REC_SETTLE_MS    5000LL
#define REC_RATE_TRIES   3
#define REC_RATE_PAUSE   40   /* rounds (10 s) backoff after repeated failure */
#define REC_FILES_MAX    8

#define REC_LOAD(x)    __atomic_load_n(&(x), __ATOMIC_ACQUIRE)
#define REC_STORE(x,v) __atomic_store_n(&(x), (v), __ATOMIC_RELEASE)

typedef struct {
    uint32_t mask, id;
    uint8_t pad0[0x28];
    uint32_t fps_num, fps_den;   /* offset 0x30 */
    uint8_t pad1[BGREC_PARAM_SIZE - 0x38];
} rec_param_t;
_Static_assert(sizeof(rec_param_t) == BGREC_PARAM_SIZE, "rec_param_t must match 600 B ABI");

enum { RM_HANDLE = 0x18, RM_ID = 0x2c };   /* RecordManager fields for fw 01.00.1600 */

static const tg_host *H;
static struct {
    void *(*get)(void);
    int (*start)(void *), (*stop)(void *), (*state)(void *);
    void **instance;
} R;

static pthread_mutex_t g_rate = PTHREAD_MUTEX_INITIALIZER;
static struct {
    int (*get)(void *, void *), (*set)(void *, void *);
    uint32_t num, den, dji_num, dji_den;
    int known, lent, asked;
    int fails, pause;
} P;

static volatile int g_ours;
static struct bgrec_cache g_bgrec = { .lock = PTHREAD_MUTEX_INITIALIZER };
static volatile int g_bgrec_ready;
static char g_note[256];
static const char *g_dcim = "/storage/sdcard0/DCIM";
static char g_last_mov[64];

static struct {
    int armed, seen, again;
    int64_t t0, t1, real0, pending;
    int standard, audit_std;
} F;

static int64_t rec_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int64_t rec_now_ns(clockid_t clk)
{
    struct timespec ts;
    clock_gettime(clk, &ts);
    return (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
}

static int is_verified_g3_1600(void)
{
#ifdef RK_N3
    return 0;
#else
    char build[PROP_VALUE_MAX] = {0};
    return __system_property_get("ro.build.version.incremental", build) > 0 &&
           strcmp(build, "38460") == 0;
#endif
}

static void *manager_existing(void) { return R.instance ? *R.instance : NULL; }
static int state_of(void *rm) { return rm && R.state ? R.state(rm) : IDLE; }
static int state(void) { return R.get ? R.state(R.get()) : IDLE; }
int record_runs(void) { int s = state(); return s == STARTING || s == RECORDING; }

void record_invalidate_bg_cache(void)
{
    if (REC_LOAD(g_bgrec_ready))
        bgrec_cache_invalidate(&g_bgrec);
}

static int rate_io(void *rm, int set, uint32_t *num, uint32_t *den)
{
    void *handle = rm ? *(void **)((uint8_t *)rm + RM_HANDLE) : NULL;
    if (!handle || !P.get || !P.set) return -1;
    rec_param_t p;
    memset(&p, 0, sizeof p);
    p.mask = REC_PARAM_FPS;
    p.id = *(uint32_t *)((uint8_t *)rm + RM_ID);
    if (set) { p.fps_num = *num; p.fps_den = *den; }
    int r = set ? P.set(handle, &p) : P.get(handle, &p);
    if (!set && !r) { *num = p.fps_num; *den = p.fps_den; }
    return r;
}

static void boot_id(char *b, size_t n)
{
    FILE *f = fopen("/proc/sys/kernel/random/boot_id", "re");
    if (!f || !fgets(b, (int)n, f)) snprintf(b, n, "?");
    if (f) fclose(f);
    b[strcspn(b, "\r\n")] = 0;
}

static int note_write(uint32_t num, uint32_t den)
{
    if (!g_note[0]) return -1;
    char boot[64], line[96], tmp[280];
    boot_id(boot, sizeof boot);
    int n = snprintf(line, sizeof line, "%u %u %s\n", num, den, boot);
    if (n <= 0 || n >= (int)sizeof line) return -1;
    snprintf(tmp, sizeof tmp, "%s.tmp", g_note);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
    if (fd < 0) return -1;
    ssize_t w = write(fd, line, (size_t)n);
    close(fd);
    if (w != n || rename(tmp, g_note) < 0) { unlink(tmp); return -1; }
    return 0;
}

static int note_read(uint32_t *num, uint32_t *den)
{
    if (!g_note[0]) return 0;
    char boot[64], was[64];
    uint32_t n = 0, d = 0;
    FILE *f = fopen(g_note, "re");
    if (!f) return 0;
    int ok = fscanf(f, "%u %u %63s", &n, &d, was) == 3 && n && d;
    fclose(f);
    boot_id(boot, sizeof boot);
    if (!ok || boot[0] == '?' || strcmp(was, boot)) return 0;
    *num = n; *den = d;
    return 1;
}

/* Under g_rate: read DJI's active recorder frame rate if not cached yet. */
static int rate_known(void *rm)
{
    if (P.known) return 0;
    if (rate_io(rm, 0, &P.num, &P.den)) return -1;
    P.known = 1;
    if (!P.asked) { P.asked = 1; note_read(&P.dji_num, &P.dji_den); }
    P.lent = dvr_is_ours_rate(P.num, P.den);
    if (P.den && !P.lent) {
        P.dji_num = P.num;
        P.dji_den = P.den;
        if (g_note[0]) unlink(g_note);
    }
    return 0;
}

/* Under g_rate: set requested camera cadence on start (distinguishing requested vs readback),
 * or restore DJI's saved rate when idle and not starting. Returns 1 when a set call ran. */
static int rate_change(void *rm, int start, int standard, int idle, int pending)
{
    uint32_t req_n = 0, req_d = 0;
    if (!start && P.lent && idle && !pending) P.known = 0;
    if (rate_known(rm) ||
        !dvr_select_rate(start, standard, idle, pending, P.dji_num, P.dji_den, P.num, P.den, &req_n, &req_d))
        return 0;
    if (!start && P.dji_den) { req_n = P.dji_num; req_d = P.dji_den; }
    if (start && P.dji_den && note_write(P.dji_num, P.dji_den) < 0)
        TG_LOG(H, TG_WARN, "recording: could not persist DJI rate %u/%u", P.dji_num, P.dji_den);

    int r = rate_io(rm, 1, &req_n, &req_d);
    uint32_t app_n = 0, app_d = 0;
    int got_back = (r == 0 && rate_io(rm, 0, &app_n, &app_d) == 0);
    int applied = got_back && dvr_same_fps(app_n, app_d, req_n, req_d);
    if (!r && (start ? applied : !dvr_is_ours_rate(app_n, app_d)))
        P.lent = start;
    if (!P.lent && g_note[0]) unlink(g_note);
    if (r == 0 && got_back)
        TG_LOG(H, applied ? TG_INFO : TG_WARN,
               "recording: fps req %u/%u, applied %u/%u (was %u/%u)",
               req_n, req_d, app_n, app_d, P.num, P.den);
    else
        TG_LOG(H, TG_WARN, "recording: fps req %u/%u failed (%d, was %u/%u)",
               req_n, req_d, r, P.num, P.den);
    P.known = 0;
    return 1;
}

static void rate_step(void *rm)
{
    if (!P.get || !P.set) return;
    if (P.pause > 0) { P.pause--; return; }
    int64_t before = REC_LOAD(F.pending);
    int s = state_of(rm);
    pthread_mutex_lock(&g_rate);
    int64_t pending = REC_LOAD(F.pending);
    if (pending && pending == before &&
        (s != IDLE || rec_now_ns(CLOCK_MONOTONIC) - pending > REC_SETTLE_MS * 1000000LL))
        REC_STORE(F.pending, 0);
    if (!rate_change(rm, 0, 0, s == IDLE, REC_LOAD(F.pending) != 0)) P.fails = 0;
    else if (++P.fails >= REC_RATE_TRIES) {
        TG_LOG(H, TG_WARN, "recording: frame rate restore failed; retrying in %d s", REC_RATE_PAUSE / 4);
        P.fails = 0;
        P.pause = REC_RATE_PAUSE;
    }
    pthread_mutex_unlock(&g_rate);
}

static int is_mov_file(const char *dir, const char *name)
{
    size_t l = strlen(name);
    return l > 8u && l <= 39u && strlen(dir) <= 23u &&
           !strncmp(name, "DJI_", 4u) && !strcmp(name + l - 4u, ".MOV");
}

static void newest_mov(char last[64])
{
    DIR *top = opendir(g_dcim);
    struct dirent *d, *e;
    while (top && (d = readdir(top))) {
        if (d->d_name[0] == '.') continue;
        char dir[288], name[64];
        snprintf(dir, sizeof dir, "%.200s/%.80s", g_dcim, d->d_name);
        DIR *sub = opendir(dir);
        while (sub && (e = readdir(sub))) {
            if (!is_mov_file(d->d_name, e->d_name)) continue;
            snprintf(name, sizeof name, "%.23s/%.39s", d->d_name, e->d_name);
            if (strcmp(name, last) > 0) memcpy(last, name, sizeof name);
        }
        if (sub) closedir(sub);
    }
    if (top) closedir(top);
}

static int collect_our_movs(char paths[][560], char names[][64], time_t from)
{
    int n = 0;
    DIR *top = opendir(g_dcim);
    struct dirent *d, *e;
    while (top && n >= 0 && (d = readdir(top))) {
        if (d->d_name[0] == '.') continue;
        char dir[288];
        snprintf(dir, sizeof dir, "%.200s/%.80s", g_dcim, d->d_name);
        DIR *sub = opendir(dir);
        while (sub && n >= 0 && (e = readdir(sub))) {
            char path[560], name[64];
            struct stat st;
            if (!is_mov_file(d->d_name, e->d_name)) continue;
            snprintf(name, sizeof name, "%.23s/%.39s", d->d_name, e->d_name);
            snprintf(path, sizeof path, "%s/%s", dir, e->d_name);
            if (stat(path, &st) || !S_ISREG(st.st_mode) ||
                (g_last_mov[0] ? strcmp(name, g_last_mov) <= 0 : st.st_mtime < from - 1))
                continue;
            if (n == REC_FILES_MAX) { n = -1; break; }
            memcpy(paths[n], path, sizeof path);
            memcpy(names[n], name, sizeof name);
            n++;
        }
        if (sub) closedir(sub);
    }
    if (top) closedir(top);
    return n;
}

static int audit_finished_movs(double wall_s, int std)
{
    char paths[REC_FILES_MAX][560], names[REC_FILES_MAX][64];
    int n = collect_our_movs(paths, names, (time_t)REC_LOAD(F.real0));
    if (n < 0) {
        TG_LOG(H, TG_WARN, "recording: more than %d files; skipping audit", REC_FILES_MAX);
        return 1;
    }
    if (n == 0) return 0;

    int all_ready = 1;
    for (int i = 0; i < n; i++) {
        struct stat st;
        int fd = open(paths[i], O_RDONLY | O_CLOEXEC);
        struct dvr_audit_result res;
        if (fd < 0 || fstat(fd, &st) < 0 || dvr_audit_mov_fd(fd, (uint64_t)st.st_size, wall_s, std, &res) < 0) {
            all_ready = 0;
        } else {
            const char *cad = res.cadence == DVR_CADENCE_FULL ? "full"
                            : res.cadence == DVR_CADENCE_HALF ? "half"
                            : res.cadence == DVR_CADENCE_SHORT ? "short" : "irregular";
            TG_LOG(H, (res.monotonic_ok && res.duration_ok) ? TG_INFO : TG_WARN,
                   "recording: %s: %u frames in %.2fs (%.2f fps, nom %.2f, cadence %s, cont %.2fs, err %+.0fms%s)",
                   names[i], res.frames, res.wall_s, res.measured_fps, res.nominal_fps,
                   cad, res.container_s, res.duration_err_ms, res.monotonic_ok ? "" : ", non-monotonic");
        }
        if (fd >= 0) close(fd);
    }
    if (all_ready) {
        for (int i = 0; i < n; i++)
            if (strcmp(names[i], g_last_mov) > 0) memcpy(g_last_mov, names[i], sizeof g_last_mov);
    }
    return all_ready;
}

static void audit_step(void *rm)
{
    int64_t t0 = REC_LOAD(F.t0), t1 = REC_LOAD(F.t1);
    int s = state_of(rm);
    int64_t t = rec_now_ns(CLOCK_MONOTONIC);
    if (s == RECORDING && (REC_LOAD(F.again) || (t1 && t - t1 > 1000000000LL))) {
        TG_LOG(H, TG_INFO, "recording: new clip started before prior audit; skipping");
        REC_STORE(F.armed, 0);
        return;
    }
    if (s == RECORDING) REC_STORE(F.seen, 1);
    if (s != IDLE) return;
    if (!REC_LOAD(F.seen)) {
        if (t - t0 > REC_SETTLE_MS * 1000000LL) REC_STORE(F.armed, 0);
        return;
    }
    if (!t1) { REC_STORE(F.t1, t); t1 = t; }   /* recorder stopped externally (card full / stop) */
    if (audit_finished_movs((double)(t1 - t0) * 1.0e-9, REC_LOAD(F.audit_std))) {
        REC_STORE(F.armed, 0);
    } else if (t - t1 > REC_SETTLE_MS * 1000000LL) {
        TG_LOG(H, TG_WARN, "recording: finalized file not readable within %lld ms", REC_SETTLE_MS);
        REC_STORE(F.armed, 0);
    }
}

static int record_wanted(int trigger, int long_press, int running)
{
    if (long_press) return -1;
    if (trigger == BY_MOTOR_UP || trigger == BY_MOTOR_OFF) return -1;
    return !running;
}

int record_press(int trigger, int long_press)
{
    if (!R.get || !stock_ui_analog()) return 0;
    record_invalidate_bg_cache();
    int s = state();
    int want = s == STOPPING ? -1 : record_wanted(trigger, long_press, s == STARTING || s == RECORDING);
    if (want < 0) return 1;
    void *rm = R.get();
    if (want && P.get && P.set) {
        pthread_mutex_lock(&g_rate);
        REC_STORE(F.pending, rec_now_ns(CLOCK_MONOTONIC));
        int std_now = REC_LOAD(F.standard);
        P.known = 0;
        rate_change(rm, 1, std_now, s == IDLE, 1);
        pthread_mutex_unlock(&g_rate);
    }
    int r = want ? R.start(rm) : R.stop(rm);
    if (r && want) REC_STORE(F.pending, 0);
    record_invalidate_bg_cache();
    if (r == 0) g_ours = want;
    if (r == 0 && want) {
        if (!REC_LOAD(F.armed) || (!REC_LOAD(F.seen) && !REC_LOAD(F.t1))) {
            REC_STORE(F.again, 0);
            REC_STORE(F.seen, 0);
            REC_STORE(F.t1, 0);
            REC_STORE(F.t0, rec_now_ns(CLOCK_MONOTONIC));
            REC_STORE(F.real0, rec_now_ns(CLOCK_REALTIME) / 1000000000LL);
            REC_STORE(F.audit_std, REC_LOAD(F.standard));
            REC_STORE(F.armed, 1);
        } else {
            REC_STORE(F.again, 1);
        }
    } else if (r == 0) {
        REC_STORE(F.t1, rec_now_ns(CLOCK_MONOTONIC));
    }
    TG_LOG(H, r ? TG_WARN : TG_INFO, "recording: %s (trigger %d, was %d): %d",
           want ? "start" : "stop", trigger, s, r);
    return 1;
}

static bgrec_real_fn g_real_get_param;

static bgrec_real_fn resolve_real_get_param(void)
{
    bgrec_real_fn fn = REC_LOAD(g_real_get_param);
    if (!fn) {
        fn = (bgrec_real_fn)dlsym(RTLD_NEXT, "media_recorder_get_param");
        if (fn) REC_STORE(g_real_get_param, fn);
    }
    return fn;
}

__attribute__((visibility("default")))
int media_recorder_get_param(void *handle, void *param)
{
    bgrec_real_fn real = resolve_real_get_param();
    if (!real) return -1;
    if (!REC_LOAD(g_bgrec_ready))
        return real(handle, param);
    int analog = stock_ui_analog();
    int recording = g_ours != 0;
    return bgrec_cache_get_param(&g_bgrec, real, analog, recording, rec_now_ms(),
                                 handle, param);
}

__attribute__((visibility("default")))
void _ZN11GlassCoolie27handleRecordCaptureKeyEventEbh(void *self, _Bool long_press, unsigned char trigger)
{
    static void (*real)(void *, _Bool, unsigned char);
    if (!real) real = (void (*)(void *, _Bool, unsigned char))dlsym(RTLD_NEXT, "_ZN11GlassCoolie27handleRecordCaptureKeyEventEbh");
    if (!record_press(trigger, long_press) && real) real(self, long_press, trigger);
}

void record_step(int analog, const char *status)
{
    static int was_analog;
    if (!analog && was_analog) record_invalidate_bg_cache();
    was_analog = analog;

    int std_now = analog ? dvr_parse_standard(status) : DVR_STD_NONE;
    REC_STORE(F.standard, std_now);
    if (std_now && REC_LOAD(F.armed) && !REC_LOAD(F.audit_std))
        REC_STORE(F.audit_std, std_now);

    void *rm = manager_existing();
    if (rm) {
        rate_step(rm);
        if (REC_LOAD(F.armed)) audit_step(rm);
        if (analog && !REC_LOAD(F.armed) && !REC_LOAD(F.pending) && state_of(rm) == IDLE) {
            static int look;
            if (look-- <= 0) {
                look = 20;
                char last[64] = "";
                newest_mov(last);
                if (last[0] && !REC_LOAD(F.armed) && !REC_LOAD(F.pending) && state_of(rm) == IDLE)
                    memcpy(g_last_mov, last, sizeof g_last_mov);
            }
        }
    }

    if (analog || !g_ours) return;
    g_ours = 0;
    if (record_runs()) {
        int sr = R.stop(R.get());
        if (sr == 0) REC_STORE(F.t1, rec_now_ns(CLOCK_MONOTONIC));
        TG_LOG(H, TG_INFO, "recording: stopped with analog: %d", sr);
    }
    record_invalidate_bg_cache();
}

void record_start(const tg_host *host)
{
    H = host;
    int g3_ok = is_verified_g3_1600();
    bgrec_cache_init(&g_bgrec, g3_ok);
    REC_STORE(g_bgrec_ready, 1);
    if (H && H->path) {
        char data[200] = "";
        if (H->path(TG_PATH_KIND_DATA, NULL, data, sizeof data) == 0 && data[0])
            snprintf(g_note, sizeof g_note, "%s/recorder.rate", data);
    }
    if (g3_ok)
        TG_LOG(H, TG_INFO, "bgrec: media_recorder_get_param(id=1, mask=0x10) cache enabled for G3 38460");
    void *get = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11getInstanceEv");
    *(void **)&R.start = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11startRecordEv");
    *(void **)&R.stop = dlsym(RTLD_DEFAULT, "_ZN13RecordManager10stopRecordEv");
    *(void **)&R.state = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11getRecStateEv");
    R.instance = dlsym(RTLD_DEFAULT, "_ZN13RecordManager9mInstanceE");
    if (g3_ok) {
        P.get = resolve_real_get_param();
        *(void **)&P.set = dlsym(RTLD_DEFAULT, "media_recorder_set_param");
    }
    if (get && R.start && R.stop && R.state) *(void **)&R.get = get;
    else TG_LOG(H, TG_WARN, "no native recording while analog: missing symbols");
    if (g3_ok && (!R.instance || !P.get || !P.set)) {
        P.get = P.set = NULL;
        TG_LOG(H, TG_WARN, "recording: camera rate config unavailable (missing recorder param symbols)");
    }
}
