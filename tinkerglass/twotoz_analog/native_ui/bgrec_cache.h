/*
 * bgrec_cache — session-aware, thread-safe cache for DJI's background clip
 * metadata query (`media_recorder_get_param`, recorder ID 1, mask 0x10, 600 B
 * param struct on Goggles 3 firmware 01.00.1600 / build 38460).
 *
 * Prevents dji_media_serve from repeatedly opening 0.mov..9.mov and running
 * avformat_find_stream_info every ~3 s while analog is active and idle.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef RK_NATIVE_BGREC_CACHE_H
#define RK_NATIVE_BGREC_CACHE_H

#include <stdint.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <pthread.h>
#endif

#define BGREC_RECORDER_ID        1
#define BGREC_CLIP_QUERY_MASK    0x10u
#define BGREC_PARAM_SIZE         600u
#define BGREC_GAP_INVALIDATE_MS  15000

typedef int (*bgrec_real_fn)(int recorder_id, unsigned int mask, void *param);

struct bgrec_cache {
#ifdef _WIN32
    CRITICAL_SECTION lock;
    int lock_init;
#else
    pthread_mutex_t lock;
#endif
    int enabled;                 /* 1 only on verified G3 fw 01.00.1600 (build 38460) */
    int valid;
    uint32_t gen;                /* bumped on every invalidation to prevent stale fill races */
    int64_t cached_at_ms;
    int64_t last_hit_ms;
    uint32_t hits;
    uint32_t misses;
    uint32_t passthroughs;
    uint32_t invalidations;
    uint8_t data[BGREC_PARAM_SIZE];
};

static inline void bgrec_lock_init(struct bgrec_cache *c)
{
#ifdef _WIN32
    if (!c->lock_init) {
        InitializeCriticalSection(&c->lock);
        c->lock_init = 1;
    }
#else
    pthread_mutex_init(&c->lock, NULL);
#endif
}

static inline void bgrec_lock(struct bgrec_cache *c)
{
#ifdef _WIN32
    EnterCriticalSection(&c->lock);
#else
    pthread_mutex_lock(&c->lock);
#endif
}

static inline void bgrec_unlock(struct bgrec_cache *c)
{
#ifdef _WIN32
    LeaveCriticalSection(&c->lock);
#else
    pthread_mutex_unlock(&c->lock);
#endif
}

static inline void bgrec_cache_init(struct bgrec_cache *c, int enabled)
{
    memset(c, 0, sizeof(*c));
    bgrec_lock_init(c);
    c->enabled = enabled ? 1 : 0;
}

static inline void bgrec_cache_invalidate(struct bgrec_cache *c)
{
    bgrec_lock(c);
    if (c->valid) c->invalidations++;
    c->valid = 0;
    c->gen++;
    bgrec_unlock(c);
}

/* Intercept `media_recorder_get_param(recorder_id, mask, param)`.
 * Never holds the mutex across `real()` so Binder IPC to dji_media_serve cannot deadlock. */
static inline int bgrec_cache_get_param(struct bgrec_cache *c, bgrec_real_fn real,
                                        int analog_active, int recording_active, int64_t now_ms,
                                        int recorder_id, unsigned int mask, void *param)
{
    if (!real) return -1;

    /* Narrow filter: only cache exact (recorder_id == 1, mask == 0x10) while analog is active,
     * firmware is verified, no DVR recording is active, and param pointer is plausible. */
    const int is_bg_clip_query =
        c->enabled &&
        analog_active &&
        !recording_active &&
        recorder_id == BGREC_RECORDER_ID &&
        mask == BGREC_CLIP_QUERY_MASK &&
        param != NULL &&
        (uintptr_t)param >= 0x10000u;

    if (!is_bg_clip_query) {
        bgrec_lock(c);
        c->passthroughs++;
        if (!analog_active || recording_active) {
            if (c->valid) c->invalidations++;
            c->valid = 0;
            c->gen++;
        }
        bgrec_unlock(c);
        return real(recorder_id, mask, param);
    }

    uint32_t observed_gen = 0u;
    bgrec_lock(c);
    if (c->valid) {
        if (now_ms >= c->last_hit_ms && (now_ms - c->last_hit_ms) <= BGREC_GAP_INVALIDATE_MS) {
            memcpy(param, c->data, BGREC_PARAM_SIZE);
            c->last_hit_ms = now_ms;
            c->hits++;
            bgrec_unlock(c);
            return 0;
        }
        /* Extended polling interruption: invalidate and refresh from upstream. */
        c->valid = 0;
        c->gen++;
        c->invalidations++;
    }
    observed_gen = c->gen;
    c->misses++;
    bgrec_unlock(c);

    int ret = real(recorder_id, mask, param);

    bgrec_lock(c);
    if (ret == 0 && c->gen == observed_gen) {
        memcpy(c->data, param, BGREC_PARAM_SIZE);
        c->cached_at_ms = now_ms;
        c->last_hit_ms = now_ms;
        c->valid = 1;
    } else if (ret != 0) {
        /* Failed query: never cache, and clear any stale entry. */
        if (c->valid) c->invalidations++;
        c->valid = 0;
        c->gen++;
    }
    bgrec_unlock(c);
    return ret;
}

#endif
