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
#include <string.h>
#include <sys/system_properties.h>
#include <time.h>

#include "bgrec_cache.h"
#include "record.h"
#include "stock_ui.h"

enum { BY_QUICK_BAR = RECORD_BY_QUICK_BAR, BY_TOOL_BAR, BY_DEBUG_UI, BY_RC, BY_MOTOR_UP, BY_MOTOR_OFF };
enum { IDLE = 1, STARTING, RECORDING, STOPPING };

static const tg_host *H;
static struct { void *(*get)(void); int (*start)(void *), (*stop)(void *), (*state)(void *); } R;
static volatile int g_ours;
static struct bgrec_cache g_bgrec = { .lock = PTHREAD_MUTEX_INITIALIZER };
static volatile int g_bgrec_ready;

static int64_t rec_now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

static int is_verified_g3_1600(void)
{
#ifdef RK_N3
    return 0;
#else
    char build[PROP_VALUE_MAX] = {0};
    return __system_property_get("ro.build.version.incremental", build) > 0 &&
           strcmp(build, "38460") == 0;
#endif
}

void record_invalidate_bg_cache(void)
{
    if (__atomic_load_n(&g_bgrec_ready, __ATOMIC_ACQUIRE))
        bgrec_cache_invalidate(&g_bgrec);
}

static int record_wanted(int trigger, int long_press, int running)
{
    if (long_press) return -1;
    if (trigger == BY_MOTOR_UP || trigger == BY_MOTOR_OFF) return -1;
    return !running;
}

static int state(void) { return R.get ? R.state(R.get()) : IDLE; }
int record_runs(void) { int s = state(); return s == STARTING || s == RECORDING; }

int record_press(int trigger, int long_press)
{
    if (!R.get || !stock_ui_analog()) return 0;
    record_invalidate_bg_cache();
    int s = state(), want = s == STOPPING ? -1 : record_wanted(trigger, long_press, s == STARTING || s == RECORDING);
    if (want < 0) return 1;
    int r = want ? R.start(R.get()) : R.stop(R.get());
    record_invalidate_bg_cache();
    if (r == 0) g_ours = want;
    TG_LOG(H, r ? TG_WARN : TG_INFO, "recording: %s (trigger %d, was %d): %d",
           want ? "start" : "stop", trigger, s, r);
    return 1;
}

/* Intercept libMediaRecorderClient.so's exported C API:
 *   int media_recorder_get_param(void *handle, void *param);
 * (called via libapp_util.so). Caches only the idle background-clip metadata query
 * (param[0] == 0x10 mask, param[4] == 1 recorder ID, 600 B param struct, keyed by handle)
 * on verified G3 fw 01.00.1600 (build 38460) during analog operation so dji_media_serve
 * does not re-open 0.mov..9.mov and run avformat_find_stream_info every ~3 s.
 * Unsupported firmware and N3 pass through unmodified. */
static bgrec_real_fn g_real_get_param;

static bgrec_real_fn resolve_real_get_param(void)
{
    bgrec_real_fn fn = __atomic_load_n(&g_real_get_param, __ATOMIC_ACQUIRE);
    if (!fn) {
        fn = (bgrec_real_fn)dlsym(RTLD_NEXT, "media_recorder_get_param");
        if (fn) __atomic_store_n(&g_real_get_param, fn, __ATOMIC_RELEASE);
    }
    return fn;
}

__attribute__((visibility("default")))
int media_recorder_get_param(void *handle, void *param)
{
    bgrec_real_fn real = resolve_real_get_param();
    if (!real) return -1;
    if (!__atomic_load_n(&g_bgrec_ready, __ATOMIC_ACQUIRE))
        return real(handle, param);
    int analog = stock_ui_analog();
    int recording = g_ours != 0;
    return bgrec_cache_get_param(&g_bgrec, real, analog, recording, rec_now_ms(),
                                 handle, param);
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
    static int was_analog;
    if (!analog && was_analog) record_invalidate_bg_cache();
    was_analog = analog;
    if (analog || !g_ours) return;
    g_ours = 0;
    if (record_runs()) TG_LOG(H, TG_INFO, "recording: stopped with analog: %d", R.stop(R.get()));
    record_invalidate_bg_cache();
}

void record_start(const tg_host *host)
{
    H = host;
    int g3_ok = is_verified_g3_1600();
    bgrec_cache_init(&g_bgrec, g3_ok);
    __atomic_store_n(&g_bgrec_ready, 1, __ATOMIC_RELEASE);
    if (g3_ok)
        TG_LOG(H, TG_INFO, "bgrec: media_recorder_get_param(id=1, mask=0x10) cache enabled for G3 38460");
    void *get = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11getInstanceEv");
    *(void **)&R.start = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11startRecordEv");
    *(void **)&R.stop = dlsym(RTLD_DEFAULT, "_ZN13RecordManager10stopRecordEv");
    *(void **)&R.state = dlsym(RTLD_DEFAULT, "_ZN13RecordManager11getRecStateEv");
    if (get && R.start && R.stop && R.state) *(void **)&R.get = get;
    else TG_LOG(H, TG_WARN, "no native recording while analog: missing symbols");
}
