"""Dedicated host unit test for N3 4-chain DTCM batching, guards, restore, and fallback."""
from pathlib import Path
import subprocess
import sys
import tempfile

cc = ["cc"] if sys.platform == "darwin" else [sys.executable, "-m", "ziglang", "cc"]
root = Path(__file__).resolve().parents[2]
daemon = (root / "device/rk_analogd.c").read_text(encoding="utf8")
mod = root / "tinkerglass/twotoz_analog"


def part(text: str, start: str, stop: str) -> str:
    a = text.index(start)
    return text[a:text.index(stop, a)]


source = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "analog_conf.h"
#include "rk_demod_mode.h"
#include "rk_n3_4chain.h"
typedef uint32_t u32;
typedef uint8_t u8;
#define ldi(p) (*(p))
#define sti(p,v) (*(p)=(v))
#define ld_acq(p) (*(p))
''' + part(daemon, '#define CMD_R32 ', '#define RK_CFG_BYTES') + r'''
static u32 g_gain_state = 0;
static u32 r9_mem[14];
static u32 rxdfe_state[4];
static u32 batch_log[16][5][2];
static int batch_calls;
static int fail_batch;
static int warned_sig;

static void out_str(const char *s) {
    if (strstr(s, "unexpected r9 sig")) warned_sig++;
}
static void reset_r9_stock(void) {
    memset(r9_mem, 0, sizeof r9_mem);
    r9_mem[0] = 0x00020200u;
    r9_mem[1] = 0x00000202u;
    r9_mem[2] = 0x01010001u;
    r9_mem[3] = 0x01000100u;
    r9_mem[4] = 0xd9000000u;
    r9_mem[10] = 0x01010001u;
    r9_mem[11] = 0x01000100u;
    r9_mem[12] = 0xd9000000u;
}
static int s2_cmd(u32 cmd, u32 a0, u32 a1, u32 a2, u32 a3, const void *data, u32 len,
                  struct odji_rsp *rsp, void *rb, u32 rb_cap, u32 timeout) {
    (void)a2; (void)a3; (void)timeout;
    rsp->status = 0; rsp->len = rb_cap;
    if (cmd == CMD_R32) {
        if (a0 == N3_RX_BASE) {
            assert(a1 <= 14 && rb_cap == a1 * 4u);
            memcpy(rb, r9_mem, a1 * 4u);
            return 0;
        }
        for (u32 i = 0; i < 4; ++i) {
            if (a0 == N3_RXDFE(i) + 4u) {
                assert(a1 == 1 && rb_cap == 4);
                *(u32 *)rb = rxdfe_state[i];
                return 0;
            }
        }
        assert(0);
    }
    if (cmd == CMD_W32_BATCH) {
        assert(a0 == 5 && len == 40);
        const u32 (*pairs)[2] = (const u32 (*)[2])data;
        memcpy(batch_log[batch_calls], pairs, 40);
        batch_calls++;
        if (fail_batch) { rsp->status = 0; return -1; }
        for (int i = 0; i < 5; ++i) {
            u32 addr = pairs[i][0], val = pairs[i][1];
            /* CRITICAL SAFETY INVARIANTS: never touch num_groups (0x712533ac) or b8/d8! */
            assert(addr != 0x712533acu);
            assert(addr != 0x712533b8u);
            assert(addr != 0x712533d8u);
            assert(addr >= N3_RX_BASE && addr < N3_RX_BASE + 14u * 4u && (addr & 3u) == 0);
            r9_mem[(addr - N3_RX_BASE) / 4u] = val;
        }
        rsp->status = 5u;
        rsp->len = 0;
        return 0;
    }
    assert(0);
    return -1;
}
''' + part(daemon, '/* N3 0900 receive tables.', '/* Gate B:') + r'''
int main(void) {
    /* 1. Pure batch ordering invariants */
    u32 en[5][2], rs[5][2];
    n3_rx_batch(en, NULL);
    assert(en[0][0] == 0x712533b0u && en[0][1] == 0x00030201u);
    assert(en[1][0] == 0x712533b4u && en[1][1] == 0x01030201u);
    assert(en[2][0] == 0x712533d0u && en[2][1] == 0x00030201u);
    assert(en[3][0] == 0x712533d4u && en[3][1] == 0x01030201u);
    assert(en[4][0] == 0x712533a8u && en[4][1] == 0x00040400u); /* count flipped LAST */
    n3_rx_batch(rs, n3_rx_stock);
    assert(rs[0][0] == 0x712533a8u && rs[0][1] == 0x00020200u); /* count flipped FIRST */
    assert(rs[1][0] == 0x712533b0u && rs[1][1] == 0x01010001u);
    assert(rs[2][0] == 0x712533b4u && rs[2][1] == 0x01000100u);
    assert(rs[3][0] == 0x712533d0u && rs[3][1] == 0x01010001u);
    assert(rs[4][0] == 0x712533d4u && rs[4][1] == 0x01000100u);
    for (int i = 0; i < 5; ++i) {
        assert(en[i][0] != 0x712533acu && rs[i][0] != 0x712533acu);
    }

    /* 2. Signature rejection: wrong num_groups or unknown rx_ant_cnt refuses to write */
    reset_r9_stock();
    r9_mem[1] = 0x00000404u;
    assert(n3_4chain_apply() != 0 && batch_calls == 0 && warned_sig == 1);
    reset_r9_stock();
    r9_mem[0] = 0x00030300u;
    assert(n3_4chain_apply() != 0 && batch_calls == 0);

    /* 3. Enable from stock -> applies 5 words, preserves ac/b8/d8, idempotent */
    reset_r9_stock();
    assert(n3_4chain_apply() == 0);
    assert(batch_calls == 1 && g_n3_4chain_active == 1);
    assert(r9_mem[0] == 0x00040400u && r9_mem[1] == 0x00000202u);
    assert(r9_mem[4] == 0xd9000000u && r9_mem[12] == 0xd9000000u);
    assert(n3_4chain_apply() == 0 && batch_calls == 1); /* idempotent: no redundant batch */

    /* 4. Live RXDFE0..3 chain probe */
    rxdfe_state[0] = 1; rxdfe_state[1] = 1; rxdfe_state[2] = 1; rxdfe_state[3] = 1;
    n3_probe_rx_chains();
    assert(g_rx_chain_mask == 0x0fu);
    rxdfe_state[0] = 0; rxdfe_state[1] = 0;
    n3_probe_rx_chains();
    assert(g_rx_chain_mask == 0x0cu);

    /* 5. Pure batch restore ordering invariant (never called live mid-session) */
    assert(rs[0][0] == 0x712533a8u && rs[0][1] == 0x00020200u);

    /* 6. Fallback rules */
    assert(!n3_rx_fallback(3, 3));
    assert(n3_rx_fallback(4, 3));   /* constant lane at retry 4 -> fallback */
    assert(n3_rx_fallback(4, 10));
    assert(!n3_rx_fallback(4, 11)); /* NO SIGNAL at retry 4 -> keep trying 4-chain */
    assert(!n3_rx_fallback(5, 11));
    assert(n3_rx_fallback(6, 11));  /* 6 retries -> safe fallback to 2-chain */

    /* 7. analog_conf.h quad4 persistence */
    rk_conf_t cfg;
    rk_conf_parse(&cfg, "band=R\nchannel=8\n");
    assert(cfg.quad4 == 1);
    rk_conf_parse(&cfg, "quad4=0\n");
    assert(cfg.quad4 == 0);
    rk_conf_parse(&cfg, "quad4=off\n");
    assert(cfg.quad4 == 0);
    rk_conf_parse(&cfg, "quad4=on\n");
    assert(cfg.quad4 == 1);

    puts("PASS N3 4-chain batch order, num_groups guard, idempotent apply, reverse restore, probe, fallback and conf");
    return 0;
}
'''

with tempfile.TemporaryDirectory() as d:
    tmp = Path(d)
    (tmp / "tg_contract.h").write_text('#define TG_PATH_RUN "."\n', encoding="utf8")
    (tmp / "check4.c").write_text(source, encoding="utf8")
    exe = tmp / "check4.exe"
    subprocess.run(
        [*cc, "-DRK_PROFILE_N3_0900=1", "-O2", "-UNDEBUG", "-Wall", "-Wextra", "-Werror",
         "-I", tmp, "-I", mod, "-I", root / "s2", "-I", root / "device", tmp / "check4.c", "-o", exe],
        check=True,
    )
    subprocess.run([exe], check=True)
