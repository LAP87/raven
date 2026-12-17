# SPDX-License-Identifier: AGPL-3.0-or-later
"""Regression tests for the 2-argument media_recorder_get_param(void *handle, void *param)
background-clip cache (bgrec_cache.h):
- Exact 2-arg ABI with mask @ offset 0 (0x10) and recorder_id @ offset 4 (1) in 600 B param struct
- Handle identity (different handles do not share cached payloads)
- Firmware/N3 gating (enabled == 0 passes all queries through unmodified)
- Cache hit reuse during analog idle
- Invalidation on analog exit (digital restoration), active DVR, explicit media change, and >15 s gap
- Failed upstream queries never cached and clear stale entries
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


def test_bgrec_cache_two_arg_abi_handles_invalidation_and_concurrency(tmp_path: Path) -> None:
    code = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "bgrec_cache.h"

static volatile int g_real_calls;
static volatile int g_real_fail;
static volatile uint32_t g_real_version;
static void *g_last_handle;
static void *g_last_param;

static void init_req(uint8_t buf[BGREC_PARAM_SIZE], uint32_t mask, uint32_t recorder_id)
{
    memset(buf, 0, BGREC_PARAM_SIZE);
    memcpy(buf + 0, &mask, sizeof(mask));
    memcpy(buf + 4, &recorder_id, sizeof(recorder_id));
}

static void fill_payload(uint8_t *buf, uint32_t ver, uint8_t tag)
{
    /* Preserve header fields [0..7], fill payload [8..599] with deterministic pattern. */
    for (unsigned i = 8u; i < BGREC_PARAM_SIZE; i++)
        buf[i] = (uint8_t)((ver * 29u + i * 7u + tag) & 0xffu);
}

static int verify_payload(const uint8_t *buf, uint32_t ver, uint8_t tag)
{
    for (unsigned i = 8u; i < BGREC_PARAM_SIZE; i++) {
        if (buf[i] != (uint8_t)((ver * 29u + i * 7u + tag) & 0xffu)) return 0;
    }
    return 1;
}

static int mock_real(void *handle, void *param)
{
    __atomic_fetch_add(&g_real_calls, 1, __ATOMIC_SEQ_CST);
    g_last_handle = handle;
    g_last_param = param;
    if (__atomic_load_n(&g_real_fail, __ATOMIC_ACQUIRE)) return -5;
    if (param) {
        uint32_t v = __atomic_load_n(&g_real_version, __ATOMIC_ACQUIRE);
        uint8_t tag = (uint8_t)((uintptr_t)handle & 0xffu);
        fill_payload((uint8_t *)param, v, tag);
    }
    return 0;
}

static void test_abi_filtering_handles_and_lifecycle(void)
{
    struct bgrec_cache c;
    uint8_t buf[BGREC_PARAM_SIZE];
    int dummy_h1 = 1, dummy_h2 = 2;
    void *h1 = &dummy_h1, *h2 = &dummy_h2;
    uint8_t t1 = (uint8_t)((uintptr_t)h1 & 0xffu);
    uint8_t t2 = (uint8_t)((uintptr_t)h2 & 0xffu);

    /* 1. Disabled (N3 or unverified firmware): unmodified passthrough */
    bgrec_cache_init(&c, 0);
    g_real_calls = 0; g_real_fail = 0; g_real_version = 1u;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, h1, buf) == 0);
    assert(g_last_handle == h1 && g_last_param == buf);
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 2000, h1, buf) == 0);
    assert(g_real_calls == 2 && c.hits == 0);

    /* 2. Enabled on G3 38460: unrelated masks/IDs/NULL pass through verbatim */
    bgrec_cache_init(&c, 1);
    g_real_calls = 0; g_real_version = 10u;
    init_req(buf, 0x10u, 0u);  /* wrong recorder ID */
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, h1, buf) == 0);
    init_req(buf, 0x01u, 1u);  /* wrong mask */
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, h1, buf) == 0);
    init_req(buf, 0x11u, 1u);  /* combined mask */
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, h1, buf) == 0);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, NULL, buf) == 0); /* NULL handle */
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, h1, NULL) == 0);  /* NULL param */
    assert(g_real_calls == 5 && c.hits == 0 && c.passthroughs == 5);

    /* 3. First analog bg-clip query caches 600 B; subsequent polls for SAME handle hit cache */
    g_real_calls = 0; g_real_version = 42u;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 1000, h1, buf) == 0);
    assert(g_real_calls == 1 && verify_payload(buf, 42u, t1));

    g_real_version = 99u;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 4000, h1, buf) == 0);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 7000, h1, buf) == 0);
    assert(g_real_calls == 1 && c.hits == 2 && verify_payload(buf, 42u, t1));

    /* 4. Different recorder handle MUST NOT receive h1's cached data */
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 8000, h2, buf) == 0);
    assert(g_real_calls == 2 && verify_payload(buf, 99u, t2));
    /* Subsequent call on h2 now hits h2's cached entry */
    g_real_version = 100u;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 9000, h2, buf) == 0);
    assert(g_real_calls == 2 && verify_payload(buf, 99u, t2));

    /* 5. Extended polling gap (> 15 s) invalidates and refreshes */
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 9000 + BGREC_GAP_INVALIDATE_MS + 1, h2, buf) == 0);
    assert(g_real_calls == 3 && verify_payload(buf, 100u, t2));

    /* 6. Explicit invalidation (media/SD/playback change) forces refresh */
    g_real_version = 101u;
    bgrec_cache_invalidate(&c);
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 26000, h2, buf) == 0);
    assert(g_real_calls == 4 && verify_payload(buf, 101u, t2));

    /* 7. Active DVR recording passes through and invalidates cache */
    g_real_version = 102u;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 1, 27000, h2, buf) == 0);
    assert(g_real_calls == 5 && verify_payload(buf, 102u, t2));
    g_real_version = 103u;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 28000, h2, buf) == 0);
    assert(g_real_calls == 6 && verify_payload(buf, 103u, t2));

    /* 8. Digital-mode restoration (analog_active == 0) passes through and invalidates */
    g_real_version = 104u;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 0, 0, 29000, h2, buf) == 0);
    assert(g_real_calls == 7 && verify_payload(buf, 104u, t2));
    g_real_version = 105u;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 30000, h2, buf) == 0);
    assert(g_real_calls == 8 && verify_payload(buf, 105u, t2));

    /* 9. Failed upstream query (e.g. SD removed) never cached and clears stale entry */
    bgrec_cache_invalidate(&c);
    g_real_fail = 1;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 31000, h2, buf) == -5);
    assert(c.valid == 0);
    g_real_fail = 0; g_real_version = 106u;
    init_req(buf, 0x10u, 1u);
    assert(bgrec_cache_get_param(&c, mock_real, 1, 0, 32000, h2, buf) == 0);
    assert(verify_payload(buf, 106u, t2));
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
    int dummy_h = 42;
    void *h = &dummy_h;

#ifdef _WIN32
    HANDLE th = CreateThread(NULL, 0, invalidator_thread, NULL, 0, NULL);
    assert(th != NULL);
#else
    pthread_t th;
    assert(pthread_create(&th, NULL, invalidator_thread, NULL) == 0);
#endif

    uint8_t buf[BGREC_PARAM_SIZE];
    for (int i = 0; i < 10000; i++) {
        init_req(buf, 0x10u, 1u);
        assert(bgrec_cache_get_param(&g_conc_cache, mock_real, 1, 0, 1000 + i, h, buf) == 0);
        uint32_t out_mask = 0u, out_id = 0u;
        memcpy(&out_mask, buf + 0, sizeof(out_mask));
        memcpy(&out_id, buf + 4, sizeof(out_id));
        assert(out_mask == 0x10u && out_id == 1u);
        uint8_t b8 = buf[8];
        for (unsigned k = 8u; k < BGREC_PARAM_SIZE; k++) {
            assert(buf[k] == (uint8_t)((b8 + (k - 8u) * 7u) & 0xffu));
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
    test_abi_filtering_handles_and_lifecycle();
    test_concurrency();
    printf("bgrec_cache_2arg_abi: OK\n");
    return 0;
}
'''
    out = _compile_and_run(tmp_path, "bgrec_cache_2arg_test", code)
    assert "OK" in out
