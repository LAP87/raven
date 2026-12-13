/*
 * core.sounds — RAVEN's button sounds, for the standalone runtime: tinkerglass' "Bubble".
 *
 * The UI asks for a sound with buzzer_play(id, wav, sync, count) from libapp_util.so. DJI's
 * BuzzerManager maps the WAV name to a pattern and plays it note by note through
 * BuzzerManager::playBack(freq, duty, ms). This module interposes buzzer_play: the navigation
 * clicks (move, select, back) and the connected chime are played by our thread through that same
 * playBack; warnings, recording and every other sound go to the real buzzer_play, stock.
 *
 * Derived from tinkerglass' mods/sounds/sounds.c (v1.2.0 at tinkerglass 8c953eb, AGPL-3.0-or-later,
 * Copyright Zuim and contributors); patterns.h is unchanged. Cut down to one fixed set, Bubble at
 * tinkerglass' default volume (50 %): no settings, no live change, no preview. See standalone/NOTICE.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <dlfcn.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "tg.h"
#include "patterns.h"

TG_MOD("core.sounds");

#define RAVEN_SOUND "Bubble"

typedef int (*buzzer_play_fn)(unsigned int, const char *, bool, unsigned int);
typedef void *(*get_instance_fn)(void);
typedef int (*play_back_fn)(void *, int, int, int);

static const tg_host *H;
static int g_active;                 /* tg_mod_init ran and DJI's buzzer API was found */
static int g_choice = SND_ORIGINAL;
static int g_volume = SND_VOL_DEFAULT;
static buzzer_play_fn g_real_play;
static get_instance_fn g_instance;   /* BuzzerManager::getInstance() */
static play_back_fn g_play_back;     /* BuzzerManager::playBack(int, int, int) */

/* one pending request; a newer one replaces it (fast scrolling drops clicks
 * instead of queueing them) */
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_cv;
static const snd_pattern *g_pending;

static void request(const snd_pattern *p) {
    pthread_mutex_lock(&g_mu);
    g_pending = p;
    pthread_cond_signal(&g_cv);
    pthread_mutex_unlock(&g_mu);
}

/* Exported: preloaded into dji_glasses' children too, where tg_mod_init never
 * ran; resolve the real function lazily. */
__attribute__((visibility("default")))
int buzzer_play(unsigned int id, const char *wav, bool sync, unsigned int count) {
    if (__atomic_load_n(&g_active, __ATOMIC_ACQUIRE)) {
        const snd_pattern *p = NULL;
        switch (snd_decide(__atomic_load_n(&g_choice, __ATOMIC_RELAXED), __atomic_load_n(&g_volume, __ATOMIC_RELAXED),
                           wav, count, &p)) {
        case SND_MUTE: return 1;
        case SND_PLAY: request(p); return 1;   /* async even if sync: the UI never waits for us */
        default: break;
        }
    }
    buzzer_play_fn real = __atomic_load_n(&g_real_play, __ATOMIC_RELAXED);
    if (!real) {
        real = (buzzer_play_fn)dlsym(RTLD_NEXT, "buzzer_play");
        __atomic_store_n(&g_real_play, real, __ATOMIC_RELAXED);
    }
    return real ? real(id, wav, sync, count) : 0;
}

static void play(const snd_pattern *p) {
    void *mgr = g_instance();
    if (!mgr) return;
    int vol = __atomic_load_n(&g_volume, __ATOMIC_RELAXED);
    for (int i = 0; i < p->count; i++) {
        const snd_note *n = &p->n[i];
        if (n->duty) g_play_back(mgr, n->hz, snd_duty(n->duty, vol), n->ms);   /* blocks for the note */
        else usleep((useconds_t)n->ms * 1000);
    }
}

static void *worker(void *arg) {
    (void)arg;
    for (;;) {
        pthread_mutex_lock(&g_mu);
        while (!g_pending) pthread_cond_wait(&g_cv, &g_mu);
        const snd_pattern *p = g_pending;
        g_pending = NULL;
        pthread_mutex_unlock(&g_mu);

        play(p);
    }
    return NULL;
}

__attribute__((visibility("default")))
int tg_mod_init(const tg_host *host) {
    H = host;
    g_choice = snd_choice(RAVEN_SOUND);
    g_volume = SND_VOL_DEFAULT;

    /* C++ members of DJI's BuzzerManager (libapp_util.so), by their mangled names */
    g_instance = (get_instance_fn)dlsym(RTLD_DEFAULT, "_ZN13BuzzerManager11getInstanceEv");
    g_play_back = (play_back_fn)dlsym(RTLD_DEFAULT, "_ZN13BuzzerManager8playBackEiii");
    if (!g_instance || !g_play_back) {
        TG_LOG(H, TG_WARN, "DJI's buzzer API not found; all sounds stay stock");
        return 0;   /* harmless: stock sounds, not a failed start */
    }

    pthread_condattr_t ca;
    pthread_condattr_init(&ca);
    pthread_condattr_setclock(&ca, CLOCK_MONOTONIC);
    pthread_cond_init(&g_cv, &ca);
    pthread_condattr_destroy(&ca);
    pthread_t t;
    pthread_attr_t a;
    pthread_attr_init(&a);
    pthread_attr_setdetachstate(&a, PTHREAD_CREATE_DETACHED);
    int r = pthread_create(&t, &a, worker, NULL);
    pthread_attr_destroy(&a);
    if (r != 0) { TG_LOG(H, TG_ERROR, "no sound thread; all sounds stay stock"); return 0; }

    __atomic_store_n(&g_active, 1, __ATOMIC_RELEASE);
    TG_LOG(H, TG_INFO, "sound set: %s, volume %d %%", snd_choice_name(g_choice), g_volume);
    return 0;
}
