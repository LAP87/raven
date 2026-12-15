"""Host test for N3 per-band RXDFE calibration alignment (rk_s2_hook.c)."""
from pathlib import Path
import subprocess
import sys
import tempfile

cc = ["cc"] if sys.platform == "darwin" else [sys.executable, "-m", "ziglang", "cc"]
root = Path(__file__).resolve().parents[2]
hook = (root / "s2/rk_s2_hook.c").read_text(encoding="utf8")

a = hook.index("#define RK_L1C_CAL_MODE")
b = hook.index("/* the block stream between requests", a)
source = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#define LAYOUT_G3 0u
#define LAYOUT_N3 1u
#define BASE 0x73195a00u
static uint32_t mem[0x1000 / 4];
#define REG32(a) (mem[(((uint32_t)(a)) - BASE) >> 2])
static void DSB(void) {}
static struct { uint32_t layout; } g_cfg;
''' + hook[a:b] + r'''
static uint32_t get(uint32_t a) { return REG32(a); }
static void put(uint32_t a, uint32_t v) { REG32(a) = v; }
int main(void) {
    /* band 0..2 valid; band 2 ant3 (5917 MHz) is the live-failed entry. */
    const uint32_t bases[3] = { N3_L1C_CAL_BASE,
                                N3_L1C_CAL_BASE + N3_L1C_CAL_STRIDE,
                                N3_L1C_CAL_BASE + 2u * N3_L1C_CAL_STRIDE };
    for (uint32_t band = 0; band < 3; ++band)
        for (uint32_t ant = 0; ant < 4; ++ant) {
            uint32_t r = bases[band] + ant * N3_L1C_CAL_ANT;
            put(r + 0x00, (ant == 3 || ant == 0) ? 3u : 2u);
            /* c0..c3; band 2 ant3 is the real 5917 MHz entry: (-3, 0x1f9, 0x0d, -3). */
            put(r + 0x04, band == 2 && ant == 3 ? 0xfffffffdu : 0xfffffffcu);
            put(r + 0x08, band == 2 && ant == 3 ? 0x1f9u : 0x13u);
            put(r + 0x0c, band == 2 && ant == 3 ? 0x0du : 0x1f6u);
            put(r + 0x10, band == 2 && ant == 3 ? 0xfffffffdu : 0xfffffffcu);
            put(r + 0x14, 0x12345678u);
            put(r + 0x18, 0x000007fau);
            put(r + 0x20, 1u);
        }
    /* out-of-table entries must not be touched */
    uint32_t beyond = N3_L1C_CAL_BASE + N3_L1C_CAL_BANDS * N3_L1C_CAL_STRIDE;
    put(beyond + 0x00, 3u); put(beyond + 0x04, 0x11111111u); put(beyond + 0x20, 1u);

    g_cfg.layout = LAYOUT_N3;
    rk_cal_align();

    /* band 2 ant3: mode 3 -> 2 with taps (0, c0, c1, c2+c3) = (0, -3, 0x1f9, 0x0a). */
    uint32_t r = bases[2] + 3u * N3_L1C_CAL_ANT;
    assert(get(r + 0x00) == 2u);
    assert(get(r + 0x04) == 0u);
    assert(get(r + 0x08) == 0xfffffffdu);
    assert(get(r + 0x0c) == 0x1f9u);
    assert(get(r + 0x10) == 0x0au);
    assert(get(r + 0x14) == 0x12345678u && get(r + 0x18) == 0x000007fau);
    /* already mode 2 entries are unchanged */
    uint32_t r2 = bases[2] + 2u * N3_L1C_CAL_ANT;
    assert(get(r2 + 0x00) == 2u && get(r2 + 0x04) == 0xfffffffcu);
    /* band 0 is deliberately untouched: aligning it flipped RXDFE0 +0x1c to e146700c. */
    assert(get(bases[0] + 0x00) == 3u && get(bases[0] + 0x04) == 0xfffffffcu);
    /* out-of-range entries unchanged */
    assert(get(beyond + 0x00) == 3u && get(beyond + 0x04) == 0x11111111u);
    puts("PASS N3 cal align bands 1..2 (band 2 ant3 b503->b502, band 0 preserved)");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as d:
    tmp = Path(d)
    (tmp / "check.c").write_text(source, encoding="utf8")
    exe = tmp / "check.exe"
    subprocess.run(
        [*cc, "-DRK_PROFILE_N3_0900=1", "-O2", "-UNDEBUG", "-Wall", "-Wextra",
         "-Werror", str(tmp / "check.c"), "-o", str(exe)],
        check=True,
    )
    subprocess.run([str(exe)], check=True)
