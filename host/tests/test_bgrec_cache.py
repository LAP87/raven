# SPDX-License-Identifier: AGPL-3.0-or-later
"""Regression tests for media_recorder_get_param background-clip cache (bgrec_cache.h):
- Query filtering (recorder_id == 1, mask == 0x10, valid 600 B param)
- Firmware/N3 gating (enabled == 0 passes all queries through)
- Cache hit reuse during analog idle
- Invalidation on analog exit (digital restoration), active DVR, explicit media change, and >15 s gap
- Failed upstream queries never cached
- Multi-threaded concurrency safety (no torn 600 B structs, no deadlock)
"""
from __future__ import annotations

import os
import subprocess
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def _compile_and_run(tmp_path: Path, name: str, code: str) -> str:
    src = tmp_path / f"{name}.c"
    exe = tmp_path / (f"{name}.exe" if os.name == "nt" else name)
    src.write_text(code, encoding="utf-8")
    cmd = [
        sys.executable, "-m", "ziglang", "cc",
        "-O2", "-Wall", "-Wextra", "-Werror", "-Wno-unused-function",
        "-UNDEBUG",
        f"-I{ROOT / 'tinkerglass' / 'twotoz_analog' / 'native_ui'}",
        str(src),
        *([] if os.name == "nt" else ["-lpthread"]),
        "-o", str(exe),
    ]
    subprocess.run(cmd, check=True)
    res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
    return res.stdout


def test_bgrec_cache_filtering_invalidation_and_concurrency(tmp_path: Path) -> None:
    code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bgrec_cache.h"

static volatile int g_real_calls;
static volatile int g_real_fail;
static volatile uint32_t g_real_version;

static void fill_pattern(uint8_t *buf, uint32_t ver)
{
    for (unsigned i = 0; i < BGREC_PARAM_SIZE; i++)
        buf[i] = (uint8_t)((ver * 29u + i * 7u + 3u) & 0xffu);
}

static int verify_pattern(const uint8_t *buf, uint32_t ver)
{
    for (unsigned i = 0; i < BGREC_PARAM_SIZE; i++) {
        if (buf[i] != (uint8_t)((ver * 29u + i * 7u + 3u) & 0xffu)) return 0;
    }
    return 1;
}

static int mock_real(int recorder_id, unsigned int mask, void *param)
{
    (void)recorder_id;
    (void)mask;
    __atomic_fetch_add(&g_real_calls, 1, __ATOMIC_SEQ_CST);
    if (__atomic_load_n(&g_real_fail, __ATOMIC_ACQUIRE)) return -5;
    if (param) {
        uint32_t v = __atomic_load_n(&g_real_version, __ATOMIC_ACQUIRE);
        fill_pattern((uint8_t *)param, v);
    }
    return 0;
}

static void test_filtering_and_lifecycle(void)
{
    struct bgrec_cache c;
    uint8_t buf[BGREC_PARAM_SIZE];

    /* 1. Disabled (e.g. N3 or unverified firmware): always pass through */
    bgrec_cache_init(&c, 0);
    g_real_calls = 0; g_real_fail = 0; g_real_version = 1u;
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, 1, 0x10u, buf) == 0);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 2000, 1, 0x10u, buf) == 0);
    assert(g_real_calls == 2 && c.hits == 0);

    /* 2. Enabled on G3 38460: unrelated recorder IDs and masks always pass through */
    bgrec_cache_init(&c, 1);
    g_real_calls = 0; g_real_version = 10u;
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, 0, 0x10u, buf) == 0);   /* wrong id */
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, 1, 0x01u, buf) == 0);   /* wrong mask */
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, 1, 0x11u, buf) == 0);   /* combined mask */
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, 1, 0x10u, NULL) == 0);  /* NULL param */
    assert(g_real_calls == 4 && c.hits == 0 && c.passthroughs == 4);

    /* 3. First analog bg-clip query misses and caches 600 B; subsequent polls hit cache */
    g_real_calls = 0; g_real_version = 42u;
    memset(buf, 0, sizeof(buf));
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, 1, 0x10u, buf) == 0);
    assert(g_real_calls == 1 && verify_pattern(buf, 42u));

    g_real_version = 99u; /* upstream changes would not be queried while cached */
    memset(buf, 0, sizeof(buf));
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 4000, 1, 0x10u, buf) == 0);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 7000, 1, 0x10u, buf) == 0);
    assert(g_real_calls == 1 && c.hits == 2 && verify_pattern(buf, 42u));

    /* 4. Extended polling gap (> 15 s) invalidates and refreshes */
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 7000 + BGREC_GAP_INVALIDATE_MS + 1, 1, 0x10u, buf) == 0);
    assert(g_real_calls == 2 && verify_pattern(buf, 99u));

    /* 5. Explicit invalidation (e.g. media/playback change) forces refresh */
    g_real_version = 100u;
    bgrec_cache_invalidate(&c);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 23000, 1, 0x10u, buf) == 0);
    assert(g_real_calls == 3 && verify_pattern(buf, 100u));

    /* 6. Active DVR recording passes through and invalidates cache */
    g_real_version = 101u;
    assert(bgrec_cache_get_param(&c, mock_real, 1, 1, 24000, 1, 0x10u, buf) == 0);
    assert(g_real_calls == 4 && verify_pattern(buf, 101u));
    g_real_version = 102u;
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 25000, 1, 0x10u, buf) == 0);
    assert(g_real_calls == 5 && verify_pattern(buf, 102u));

    /* 7. Digital-mode restoration (analog_active == 0) passes through and invalidates */
    g_real_version = 103u;
    assert(bgrec_cache_get_param(&c, mock_real, 0, 0, 26000, 1, 0x10u, buf) == 0);
    assert(g_real_calls == 6 && verify_pattern(buf, 103u));
    g_real_version = 104u;
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 27000, 1, 0x10u, buf) == 0);
    assert(g_real_calls == 7 && verify_pattern(buf, 104u));

    /* 8. Failed upstream query is never cached and clears stale entry */
    bgrec_cache_invalidate(&c);
    g_real_fail = 1;
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 28000, 1, 0x10u, buf) == -5);
    assert(c.valid == 0);
    g_real_fail = 0; g_real_version = 105u;
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 29000, 1, 0x10u, buf) == 0);
    assert(verify_pattern(buf, 105u));
}

static struct bgrec_cache g_conc_cache;
static volatile int g_conc_stop;

#ifdef _WIN32
static DWORD WINAPI invalidator_thread(LPVOID arg)
#else
static void *invalidator_thread(void *arg)
#endif
{
    (void)arg;
    while (!__atomic_load_n(&g_conc_stop, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&g_real_version, 1u, __ATOMIC_RELEASE);
        bgrec_cache_invalidate(&g_conc_cache);
    }
    return 0;
}

static void test_concurrency(void)
{
    bgrec_cache_init(&g_conc_cache, 1);
    g_real_fail = 0;
    g_real_version = 1u;
    g_conc_stop = 0;

#ifdef _WIN32
    HANDLE th = CreateThread(NULL, 0, invalidator_thread, NULL, 0, NULL);
    assert(th != NULL);
#else
    pthread_t th;
    assert(pthread_create(&th, NULL, invalidator_thread, NULL) == 0);
#endif

    uint8_t buf[BGREC_PARAM_SIZE];
    for (int i = 0; i < 10000; i++) {
        assert(bgrec_cache_get_param(&g_conc_cache, mock_real, 1, 0, 1000 + i, 1, 0x10u, buf) == 0);
        /* Every byte in the 600 B response must be internally consistent with ONE version! */
        uint8_t b0 = buf[0];
        uint8_t step = (uint8_t)((buf[1] - b0) & 0xffu);
        assert(step == 7u);
        for (unsigned k = 0; k < BGREC_PARAM_SIZE; k++) {
            assert(buf[k] == (uint8_t)((b0 + k * 7u) & 0xffu));
        }
    }

    __atomic_store_n(&g_conc_stop, 1, __ATOMIC_RELEASE);
#ifdef _WIN32
    WaitForSingleObject(th, INFINITE);
    CloseHandle(th);
#else
    pthread_join(th, NULL);
#endif
}

int main(void)
{
    test_filtering_and_lifecycle();
    test_concurrency();
    printf("bgrec_cache: OK\n");
    return 0;
}
'''
    out = _compile_and_run(tmp_path, "bgrec_cache_test", code)
    assert "OK" in out
