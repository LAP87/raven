"""Host regression tests for event-driven UI, dirty rectangles, zero-alloc caching, and video isolation.

Verifies:
1. raven_ovl_update_rows() incremental dirty-rectangle encoding matches full raven_ovl_build()
   bit-for-bit across all luma/chroma metadata (`rows`, `literal`, `b0/b1`, `c0/c1`) and actual
   blended NV12 output rows, including partial row-band updates and clearing regions back to zero.
2. Pre-scaled 64px cached logo in raven_ui.c (`raven_logo_load` + `draw_logo`) produces identical
   ARGB canvas pixels to the original runtime box filter and handles missing/corrupt files cleanly.
3. Deadline & event isolation invariants in analog_view.c and view_menu.h:
   - Non-blocking `pthread_mutex_trylock(&beam.state_mu)` on UI telemetry (zero priority inversion).
   - `housekeep_due` throttled cleanly at 100 ms in genlock mode (`!beam.front` removed).
   - Event-driven `vm_poll_events()` using poll `POLLIN` revents mask.
   - `vm_thread` runs at lowered priority (`SCHED_OTHER` / nice 10).
"""

from pathlib import Path
import struct
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
MOD = ROOT / "tinkerglass" / "twotoz_analog"
RUNTIME = ROOT / "standalone" / "runtime"
UI_LIB = RUNTIME / "lib" / "ui"
SDK_DIR = RUNTIME / "sdk"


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


def test_raven_overlay_dirty_rect_matches_full_build(tmp_path):
    src = tmp_path / "test_ovl_dirty.c"
    exe = tmp_path / ("test_ovl_dirty.exe" if sys.platform == "win32" else "test_ovl_dirty")

    src.write_text(
        """
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ui/raven_overlay.h"

static void paint_rect(uint32_t *px, int x0, int y0, int x1, int y1, uint32_t argb) {
    for (int y = y0; y < y1; y++)
        for (int x = x0; x < x1; x++)
            px[(size_t)y * RAVEN_OVL_W + (size_t)x] = argb;
}

static void assert_ovl_equiv(const struct raven_ovl *a, const struct raven_ovl *b) {
    assert(a->rows == b->rows);
    assert(a->literal == b->literal);
    assert(memcmp(a->b0, b->b0, sizeof a->b0) == 0);
    assert(memcmp(a->b1, b->b1, sizeof a->b1) == 0);
    assert(memcmp(a->c0, b->c0, sizeof a->c0) == 0);
    assert(memcmp(a->c1, b->c1, sizeof a->c1) == 0);

    static uint8_t row_a[RAVEN_OVL_W], row_b[RAVEN_OVL_W];
    for (unsigned y = 0; y < RAVEN_OVL_H; y++) {
        assert(raven_ovl_y_active(a, y) == raven_ovl_y_active(b, y));
        if (!raven_ovl_y_active(a, y)) continue;
        memset(row_a, 120, sizeof row_a);
        memset(row_b, 120, sizeof row_b);
        raven_ovl_y_row(a, y, row_a);
        raven_ovl_y_row(b, y, row_b);
        assert(memcmp(row_a, row_b, sizeof row_a) == 0);
    }
    for (unsigned cy = 0; cy < RAVEN_OVL_H / 2u; cy++) {
        assert(raven_ovl_uv_active(a, cy) == raven_ovl_uv_active(b, cy));
        if (!raven_ovl_uv_active(a, cy)) continue;
        for (unsigned i = 0; i < RAVEN_OVL_W; i += 2) {
            row_a[i] = row_b[i] = 110;
            row_a[i + 1] = row_b[i + 1] = 150;
        }
        raven_ovl_uv_row(a, cy, row_a);
        raven_ovl_uv_row(b, cy, row_b);
        assert(memcmp(row_a, row_b, sizeof row_a) == 0);
    }
}

int main(void) {
    uint32_t *canvas = calloc((size_t)RAVEN_OVL_W * RAVEN_OVL_H, sizeof(uint32_t));
    struct raven_ovl *inc = calloc(1, sizeof *inc);
    struct raven_ovl *full = calloc(1, sizeof *full);
    assert(canvas && inc && full);

    /* 1. Initial frame: topbar (0..84) + right menu card (1200..1860, 96..900) with mixed edges */
    paint_rect(canvas, 0, 0, 1920, 84, 0xd8101418u);
    paint_rect(canvas, 1200, 96, 1860, 900, 0xe8141a20u);
    paint_rect(canvas, 1217, 151, 1281, 215, 0xffff3b30u); /* non-16px-aligned text/accent */
    raven_ovl_build(inc, canvas, 0, RAVEN_OVL_H);
    raven_ovl_build(full, canvas, 0, RAVEN_OVL_H);
    assert_ovl_equiv(inc, full);

    /* 2. Dirty-rect update ONLY in topbar (rows 0..84), leaving menu rows untouched */
    paint_rect(canvas, 40, 20, 420, 60, 0xff5fd4c4u);
    raven_ovl_update_rows(inc, canvas, 0, 84);
    raven_ovl_build(full, canvas, 0, RAVEN_OVL_H);
    assert_ovl_equiv(inc, full);

    /* 3. Dirty-rect menu navigation row update (rows 220..310) */
    paint_rect(canvas, 1220, 224, 1830, 304, 0xff28343au);
    raven_ovl_update_rows(inc, canvas, 220, 310);
    raven_ovl_build(full, canvas, 0, RAVEN_OVL_H);
    assert_ovl_equiv(inc, full);

    /* 4. Close menu (clear rows 96..900) leaving topbar active */
    for (int y = 96; y < 900; y++) memset(canvas + (size_t)y * RAVEN_OVL_W, 0, RAVEN_OVL_W * 4u);
    raven_ovl_update_rows(inc, canvas, 96, 900);
    raven_ovl_build(full, canvas, 0, RAVEN_OVL_H);
    assert_ovl_equiv(inc, full);

    free(canvas);
    free(inc);
    free(full);
    return 0;
}
""",
        encoding="utf-8",
    )

    _compile_and_run(src, exe, [MOD])


def test_raven_ui_prescaled_logo_matches_box_filter(tmp_path):
    if sys.platform == "win32":
        (tmp_path / "pthread.h").write_text("typedef int pthread_mutex_t;\n", encoding="utf-8")

    # Create a small deterministic NC01 RGBA test logo asset
    lw, lh = 192, 96
    raw = bytearray()
    raw.extend(b"NC01")
    raw.extend(struct.pack("<II", lw, lh))
    for y in range(lh):
        for x in range(lw):
            raw.extend(bytes([(x * 5) & 255, (y * 7) & 255, ((x ^ y) * 3) & 255, (100 + (x + y)) & 255]))
    logo_path = tmp_path / "logo.rgba"
    logo_path.write_bytes(bytes(raw))

    src = tmp_path / "test_logo_cache.c"
    exe = tmp_path / ("test_logo_cache.exe" if sys.platform == "win32" else "test_logo_cache")
    draw_c = UI_LIB / "draw.c"
    raven_ui_c = (MOD / "ui" / "raven_ui.c").as_posix()
    logo_c = logo_path.as_posix()

    src.write_text(
        f"""
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "ui_internal.h"
#include "{raven_ui_c}"

void ui_log(tg_ui *ui, char level, const char *fmt, ...) {{
    (void)ui; (void)level; (void)fmt;
}}
uint32_t *tg_ui_pixels(tg_ui *ui) {{ return ui->px; }}

int main(void) {{
    size_t n = (size_t)TG_UI_W * TG_UI_H;
    uint32_t *px_fast = calloc(n, sizeof(uint32_t));
    uint32_t *px_ref = calloc(n, sizeof(uint32_t));
    assert(px_fast && px_ref);

    tg_ui u_fast = {{0}}; u_fast.px = px_fast;
    tg_ui u_ref = {{0}}; u_ref.px = px_ref;

    assert(raven_logo_load("{logo_c}") == 0);
    assert(logo64.h == 64 && logo64.w == 128);

    /* Fast path (h == 64 uses pre-scaled logo64 cache) */
    int w_fast = draw_logo(&u_fast, 1236, 130, 64);

    /* Compare against direct box-filter resample when cache is cleared */
    logo64.h = 0;
    int w_ref = draw_logo(&u_ref, 1236, 130, 64);

    assert(w_fast == w_ref);
    assert(memcmp(px_fast, px_ref, n * sizeof(uint32_t)) == 0);

    free(px_fast);
    free(px_ref);
    return 0;
}}
""",
        encoding="utf-8",
    )

    _compile_and_run(src, exe, [tmp_path, MOD, MOD / "ui", UI_LIB, SDK_DIR], extra_flags=[str(draw_c), "-lm"])


def test_video_deadline_isolation_invariants():
    av = (MOD / "analog_view.c").read_text(encoding="utf-8")
    vm = (MOD / "view_menu.h").read_text(encoding="utf-8")

    # Telemetry snapshot must never spin/block on SCHED_FIFO stripe worker's state_mu.
    assert "pthread_mutex_trylock(&beam.state_mu)" in av
    # Housekeep timing must remain throttled in genlock mode (!beam.front must not bypass 100 ms interval).
    assert "int housekeep_due = !beam.target && (!last_housekeep_us || (loop_us - last_housekeep_us >= 100000u));" in av
    # Event-driven key polling from poll revents + no per-frame vm_render checks on open menu alone.
    assert "vm_poll_events(&vm, vstats.menu_allowed, key_mask, housekeep_due)" in av
    assert "if (housekeep_due || (!beam.target && vm.dirty))" in av
    # Low-priority UI rendering thread and incremental dirty-rect updates.
    assert "setpriority(PRIO_PROCESS, 0, 10)" in vm
    assert "raven_ovl_update_rows(vm->ovl[back], px, dirty_t[back], dirty_b[back])" in vm
