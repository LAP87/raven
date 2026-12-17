"""Host regression tests for SmartRuntime UI/display fixes (raven#61).

Covers:
1. Row-span rectangle fill optimization in standalone/runtime/lib/ui/draw.c
   (`tg_ui_rect`) produces bit-identical BGRA pixels to a naive per-pixel
   reference implementation across opaque/translucent/zero-alpha colours, radii,
   clipping edges, corner-only crops, and degenerate dimensions.
2. Core display popup fixes in standalone/runtime/core/display/display.c
   (`popup_apply` / `popup_remove` + compilation check): parent-rect invalidation
   on popup removal (`g_pop_at`) and torn-initial-frame retry before attaching to
   root or calling `popup_ack(1)`.
"""

from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[2]
RUNTIME = ROOT / "standalone" / "runtime"
UI_DIR = RUNTIME / "lib" / "ui"
SDK_DIR = RUNTIME / "sdk"
DISPLAY_C = RUNTIME / "core" / "display" / "display.c"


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
    assert run.returncode == 0, f"test binary failed ({run.returncode}):\n{run.stdout}\n{run.stderr}"


def test_tg_ui_rect_span_matches_pixel_reference(tmp_path):
    # Provide a minimal pthread.h stub only on Windows hosts (Linux already has pthread.h).
    if sys.platform == "win32":
        (tmp_path / "pthread.h").write_text("typedef int pthread_mutex_t;\n", encoding="utf-8")

    src = tmp_path / "test_draw_span.c"
    exe = tmp_path / ("test_draw_span.exe" if sys.platform == "win32" else "test_draw_span")
    draw_c = (UI_DIR / "draw.c").as_posix()

    src.write_text(
        f"""
#include <assert.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "{draw_c}"

void ui_log(tg_ui *ui, char level, const char *fmt, ...) {{
    (void)ui; (void)level; (void)fmt;
}}

static void tg_ui_rect_ref(tg_ui *ui, int x, int y, int w, int h, int r, uint32_t argb) {{
    if (w <= 0 || h <= 0) return;
    if (r < 0) r = 0;
    if (r * 2 > w) r = w / 2;
    if (r * 2 > h) r = h / 2;
    int x0 = x < 0 ? 0 : x, y0 = y < 0 ? 0 : y;
    int x1 = x + w > TG_UI_W ? TG_UI_W : x + w, y1 = y + h > TG_UI_H ? TG_UI_H : y + h;
    for (int py = y0; py < y1; py++) {{
        uint32_t *row = ui->px + (size_t)py * TG_UI_W;
        int corner_row = py < y + r || py >= y + h - r;
        for (int px = x0; px < x1; px++) {{
            unsigned cov = 255;
            if (corner_row && (px < x + r || px >= x + w - r)) cov = corner_cov(px, py, x, y, w, h, r);
            if (cov) blend(&row[px], argb, cov);
        }}
    }}
}}

static void fill_bg(uint32_t *px, int mode) {{
    size_t n = (size_t)TG_UI_W * TG_UI_H;
    if (mode == 0) {{
        for (size_t i = 0; i < n; i++) px[i] = 0xff131e21u;
    }} else if (mode == 1) {{
        for (size_t i = 0; i < n; i++) px[i] = ((i / TG_UI_W) ^ i) & 4 ? 0xff223344u : 0x80102030u;
    }} else {{
        uint32_t s = 0x12345678u;
        for (size_t i = 0; i < n; i++) {{
            s = s * 1664525u + 1013904223u;
            px[i] = s;
        }}
    }}
}}

int main(void) {{
    size_t n = (size_t)TG_UI_W * TG_UI_H;
    uint32_t *px_opt = malloc(n * sizeof(uint32_t));
    uint32_t *px_ref = malloc(n * sizeof(uint32_t));
    assert(px_opt && px_ref);

    tg_ui u_opt = {{0}}; u_opt.px = px_opt;
    tg_ui u_ref = {{0}}; u_ref.px = px_ref;

    const uint32_t colors[] = {{ 0xff5fd4c4u, 0x735fd4c4u, 0x22ffffffu, 0x01123456u, 0x00abcdefu }};
    struct {{ int x, y, w, h, r; }} cases[] = {{
        {{ 100, 80, 400, 220, 0 }},
        {{ 100, 80, 400, 220, 1 }},
        {{ 100, 80, 400, 220, 24 }},
        {{ 100, 80, 40, 20, 999 }},
        {{ 50, 50, 1, 1, 8 }},
        {{ 50, 50, 0, 20, 4 }},
        {{ 50, 50, 20, -3, 4 }},
        {{ 50, 50, 40, 40, -5 }},
        {{ -12, -10, 120, 90, 24 }},
        {{ TG_UI_W - 80, TG_UI_H - 60, 120, 90, 24 }},
        {{ -20, 300, TG_UI_W + 40, 80, 16 }},
        {{ TG_UI_W - 8, 200, 40, 60, 20 }},   /* only left rounded corners visible */
        {{ -32, 200, 40, 60, 20 }},           /* only right rounded corners visible */
        {{ -100, -100, 50, 50, 10 }},         /* completely off-screen */
        {{ TG_UI_W + 10, 10, 50, 50, 10 }},   /* completely off-screen */
    }};

    for (int bg = 0; bg < 3; bg++) {{
        fill_bg(px_opt, bg);
        memcpy(px_ref, px_opt, n * sizeof(uint32_t));
        for (size_t ci = 0; ci < sizeof(colors) / sizeof(colors[0]); ci++) {{
            for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {{
                tg_ui_rect(&u_opt, cases[i].x, cases[i].y, cases[i].w, cases[i].h, cases[i].r, colors[ci]);
                tg_ui_rect_ref(&u_ref, cases[i].x, cases[i].y, cases[i].w, cases[i].h, cases[i].r, colors[ci]);
                if (memcmp(px_opt, px_ref, n * sizeof(uint32_t)) != 0) {{
                    fprintf(stderr, "mismatch bg=%d color=%zu case=%zu\\n", bg, ci, i);
                    return 1;
                }}
            }}
        }}
    }}
    free(px_opt);
    free(px_ref);
    return 0;
}}
""",
        encoding="utf-8",
    )

    _compile_and_run(src, exe, [tmp_path, UI_DIR, SDK_DIR], extra_flags=["-lm"])


def test_display_popup_invalidation_and_torn_initial_frame_present():
    text = DISPLAY_C.read_text(encoding="utf-8")
    assert "static XRect g_pop_at;" in text
    assert "E.invalidate(g_pop_parent, g_pop_at);" in text
    assert "for (int again = 0; !tg_popup_end(hd, seq); again++)" in text
    assert "if (!g_pop_view)" in text
    # Verify initial attach + ack happen only after the torn retry loop succeeds.
    retry_pos = text.index("for (int again = 0; !tg_popup_end(hd, seq); again++)")
    ack_pos = text.index("popup_ack(1);")
    attach_pos = text.index("E.add(root, group, 0);")
    assert retry_pos < attach_pos < ack_pos
