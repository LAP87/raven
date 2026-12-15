# SPDX-License-Identifier: AGPL-3.0-or-later
"""Host regressions for v0.1.08 fastpath optimizations:
- Fused rk_fx_yuv_nv12 vs reference rk_fx_yuv + rk_nv12_row (bit-exact)
- In-place rk_pq_luma vs stack-copy reference (bit-exact)
- Zero-copy beam watermark slot pinning (rk_canvas_reserve + beam.reader_slot + slot_gen)
"""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _compile_and_run(tmp_path: Path, name: str, code: str, extra_flags: list[str] | None = None) -> str:
    src = tmp_path / f"{name}.c"
    exe = tmp_path / (f"{name}.exe" if os.name == "nt" else name)
    src.write_text(code, encoding="utf-8")
    cmd = [
        sys.executable, "-m", "ziglang", "cc",
        "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
        "-UNDEBUG",
        f"-I{ROOT / 's2'}",
        f"-I{ROOT / 'device'}",
        f"-I{ROOT / 'third_party' / 'opendji' / 'sdr'}",
        f"-I{ROOT / 'tinkerglass' / 'twotoz_analog'}",
        str(src),
        *(extra_flags or []),
        "-o", str(exe),
    ]
    if os.name != "nt":
        cmd.append("-lm")
    subprocess.run(cmd, check=True)
    res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
    return res.stdout


def test_fused_yuv_nv12_and_inplace_pq_luma_bit_exact(tmp_path: Path) -> None:
    """rk_fx_yuv_nv12 must match rk_fx_yuv + rk_nv12_row, and in-place rk_pq_luma must match copy ref."""
    code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "rk_cvbs_demod.c"

static uint32_t rng = 0x51a7c0deu;
static int32_t next_s32(int32_t lo, int32_t hi)
{
    rng = rng * 1664525u + 1013904223u;
    uint32_t span = (uint32_t)(hi - lo + 1);
    return lo + (int32_t)((rng >> 8) % span);
}

static void rk_pq_luma_ref(int16_t *ycol, int level)
{
    const int k = (level * RK_PQ_STEPS + RK_PQ_ONE / 2) / RK_PQ_ONE;
    if (k <= 0) return;
    rk_pq_tables();
    const int32_t t0 = g_pq_taps[k][0], t1 = g_pq_taps[k][1], t2 = g_pq_taps[k][2], t3 = g_pq_taps[k][3];
    int16_t src[CVBS_OUT_W + 6];
    for (int x = 0; x < CVBS_OUT_W; x++) src[x + 3] = ycol[x];
    src[0] = src[1] = src[2] = ycol[0];
    src[CVBS_OUT_W + 3] = src[CVBS_OUT_W + 4] = src[CVBS_OUT_W + 5] = ycol[CVBS_OUT_W - 1];
    const int16_t *s = src + 3;
    for (int x = 0; x < CVBS_OUT_W; x++) {
        int32_t a = t0 * s[x] + t1 * (s[x - 1] + s[x + 1]) + t2 * (s[x - 2] + s[x + 2]) +
                    t3 * (s[x - 3] + s[x + 3]);
        ycol[x] = (int16_t)((a + 8192) >> 14);
    }
}

int main(void)
{
    /* 1. Fused rk_fx_yuv_nv12 vs rk_fx_yuv + rk_nv12_row */
    struct rk_fx_mat m;
    rk_fx_matrix(1.15f, 1.05f, &m);

    int16_t ycol[CVBS_OUT_W];
    int32_t ucol[CVBS_OUT_W], vcol[CVBS_OUT_W];
    uint8_t y8[CVBS_OUT_W], cb8[CVBS_OUT_W], cr8[CVBS_OUT_W];
    uint8_t ry[CVBS_OUT_W], ruv[CVBS_OUT_W], rhist[CVBS_OUT_W];
    uint8_t fy[CVBS_OUT_W], fuv[CVBS_OUT_W], fhist[CVBS_OUT_W];

    for (int trial = 0; trial < 40; trial++) {
        for (int x = 0; x < CVBS_OUT_W; x++) {
            ycol[x] = (int16_t)next_s32(-12000, 12000);
            ucol[x] = next_s32(-40000, 40000);
            vcol[x] = next_s32(-40000, 40000);
            rhist[x] = fhist[x] = (uint8_t)next_s32(16, 240);
        }
        int use_chroma = (trial & 1) != 0;
        int top = (trial & 2) != 0;
        int has_hist = (trial & 4) != 0 || top;

        struct rk_nv12_out o_ref = { .y = ry, .uv = ruv, .hist = has_hist ? rhist : NULL, .top = top };
        struct rk_nv12_out o_fus = { .y = fy, .uv = fuv, .hist = has_hist ? fhist : NULL, .top = top };

        rk_fx_yuv(ycol, use_chroma ? ucol : NULL, use_chroma ? vcol : NULL, &m, y8, cb8, cr8);
        rk_nv12_row(&o_ref, y8, cb8, cr8);
        rk_fx_yuv_nv12(ycol, use_chroma ? ucol : NULL, use_chroma ? vcol : NULL, &m, &o_fus);

        assert(memcmp(ry, fy, sizeof(ry)) == 0);
        assert(memcmp(ruv, fuv, sizeof(ruv)) == 0);
        assert(memcmp(rhist, fhist, sizeof(rhist)) == 0);
    }

    /* 2. In-place rk_pq_luma vs reference */
    for (int level = 0; level <= RK_PQ_ONE; level += 16) {
        int16_t a[CVBS_OUT_W], b[CVBS_OUT_W];
        for (int x = 0; x < CVBS_OUT_W; x++)
            a[x] = b[x] = (int16_t)next_s32(-20000, 20000);
        rk_pq_luma(a, level);
        rk_pq_luma_ref(b, level);
        assert(memcmp(a, b, sizeof(a)) == 0);
    }

    printf("fused_yuv_nv12_and_pq_luma: OK\n");
    return 0;
}
'''
    out = _compile_and_run(tmp_path, "fused_yuv_test", code, extra_flags=["-DRK_NEON=0"])
    assert "OK" in out


def test_zero_copy_beam_slot_ownership(tmp_path: Path) -> None:
    """Zero-copy beam stripes hold no pixel arrays and beam.reader_slot blocks slot reuse."""
    code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "rk_canvas.h"

int main(void)
{
    /* Stripe descriptor must be compact metadata only (no Y/UV pixel copy arrays). */
    assert(sizeof(struct rk_beam_stripe) <= 32u);
    assert(RK_CANVAS_SLOTS == RK_BEAM_CANVAS_SLOTS);
    assert(RK_CANVAS_SLOTS == 5u);

    static struct rk_canvas_shared shared;
    memset(&shared, 0, sizeof(shared));
    uint32_t reserved[RK_CANVAS_SLOTS] = {0};

    /* Pin slot 1 as beam.reader_slot, slot 2 as front, slot 3 as whole-field reader. */
    shared.beam.reader_slot = 1u;
    shared.front = 2u;
    shared.reader = 3u;

    /* rk_canvas_reserve must skip slots 1, 2, 3 and return slot 4, then slot 5, then 0. */
    unsigned s1 = rk_canvas_reserve(&shared, reserved);
    unsigned s2 = rk_canvas_reserve(&shared, reserved);
    unsigned s3 = rk_canvas_reserve(&shared, reserved);
    assert(s1 == 4u);
    assert(s2 == 5u);
    assert(s3 == 0u);

    /* Unpin beam.reader_slot: slot 1 becomes reservable again. */
    shared.beam.reader_slot = 0u;
    unsigned s4 = rk_canvas_reserve(&shared, reserved);
    assert(s4 == 1u);

    printf("zero_copy_beam_ownership: OK (stripe=%zu B)\n", sizeof(struct rk_beam_stripe));
    return 0;
}
'''
    out = _compile_and_run(tmp_path, "beam_zc_test", code)
    assert "OK" in out
