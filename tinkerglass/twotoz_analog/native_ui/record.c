/*
 * record — DJI native recorder bridge while analog is active (Goggles 3, fw 01.00.1600).
 * Adapted from Tinkerglass mods/analog/record.c (AGPL-3.0-or-later).
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include <dlfcn.h>
#include <stdint.h>
#include <time.h>

#include "record.h"
#include "stock_ui.h"

enum { BY_QUICK_BAR = RECORD_BY_QUICK_BAR, BY_TOOL_BAR, BY_DEBUG_UI, BY_RC, BY_MOTOR_UP, BY_MOTOR_OFF };
enum { IDLE = 1, STARTING, RECORDING, STOPPING };
enum { REC_STATE_CACHE_MS = 500 };

static const tg_host *H;
static struct { void *(*get)(void); int (*start)(void *), (*stop)(void *), (*state)(void *); } R;
static volatile int g_ours;

/* Session-aware state cache: avoids redundant RecordManager::getRecState() IPC polls while
 * analog is active and idle, invalidating immediately on DVR button presses, analog exit,
 * or TTL expiry. (Hook point for libew_gls.so background-clip 0.mov..9.mov metadata queries
 * once the exact fw 01.00.1600 mangled symbol is dumped from hardware.) */
static struct {
    int valid;
    int state;
    int64_t at_ms;
} g_rec_cache;

static int64_t rec_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static void rec_cache_invalidate(void)
{
    g_rec_cache.valid = 0;
}

static int record_wanted(int trigger, int long_press, int running)
{
    if (long_press) return -1;
    if (trigger == BY_MOTOR_UP || trigger == BY_MOTOR_OFF) return -1;
    return !running;
}

static int state_live(void)
{
    int s = R.get ? R.state(R.get()) : IDLE;
    g_rec_cache.state = s;
    g_rec_cache.at_ms = rec_now_ms();
    g_rec_cache.valid = 1;
    return s;
}

static int state(void)
{
    if (!R.get) return IDLE;
    if (stock_ui_analog() && g_rec_cache.valid && g_rec_cache.state == IDLE &&
        rec_now_ms() - g_rec_cache.at_ms < REC_STATE_CACHE_MS)
        return g_rec_cache.state;
    return state_live();
}

int record_runs(void) { int s = state(); return s == STARTING || s == RECORDING; }

int record_press(int trigger, int long_press)
{
    if (!R.get || !stock_ui_analog()) return 0;
    rec_cache_invalidate();
    int s = state_live(), want = s == STOPPING ? -1 : record_wanted(trigger, long_press, s == STARTING || s == RECORDING);
    if (want < 0) return 1;
    int r = want ? R.start(R.get()) : R.stop(R.get());
    rec_cache_invalidate();
    if (r == 0) g_ours = want;
    TG_LOG(H, r ? TG_WARN : TG_INFO, "recording: %s (trigger %d, was %d): %d",
           want ? "start" : "stop", trigger, s, r);
    return 1;
}

__attribute__((visibility("default")))
void _ZN11GlassCoolie27handleRecordCaptureKeyEventEbh(void *self, _Bool long_press, unsigned char trigger)
{
    static void (*real)(void *, _Bool, unsigned char);
    if (!real) real = (void (*)(void *, _Bool, unsigned char))dlsym(RTLD_NEXT, "_ZN11GlassCoolie27handleRecordCaptureKeyEventEbh");
    if (!record_press(trigger, long_press) && real) real(self, long_press, trigger);
}

void record_step(int analog)
{
    if (!analog) rec_cache_invalidate();
    if (analog || !g_ours) return;
    g_ours = 0;
    if (record_runs()) TG_LOG(H, TG_INFO, "recording: stopped with analog: %d", R.stop(R.get()));
    rec_cache_invalidate();
}

void record_start(const tg_host *host)
{
    H = host;
    void *get = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11getInstanceEv");
    *(void **)&R.start = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11startRecordEv");
    *(void **)&R.stop = dlsym(RTLD_DEFAULT, "_ZN13RecordManager10stopRecordEv");
    *(void **)&R.state = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11getRecStateEv");
    if (get && R.start && R.stop && R.state) *(void **)&R.get = get;
    else TG_LOG(H, TG_WARN, "no native recording while analog: missing symbols");
}
