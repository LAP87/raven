/*
 * Background suppression for core.display: while an app shows the GUI over its own picture
 * (a GUI-hide lease with alpha above 0), the UI's background layer must not cover that picture.
 *
 * It is done through the layer's opacity only. Its visibility is the UI's own state: DJI's UI
 * reads it back, and hiding the layer from outside moved the UI's key focus to it and left the
 * UI drawing nothing after the app had gone (BACK and OK did nothing until a restart).
 *
 *  - suppressing remembers the layer's opacity and smoothly fades it to 0 over BGSUPP_FADE_MS;
 *  - while suppressed, an opacity the UI sets itself (a fade, a theme change) is kept as the
 *    value to restore while our current target opacity stays applied;
 *  - restoring sets the remembered opacity again.
 *
 * Header-only so a host test can drive it. SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef BGSUPP_H
#define BGSUPP_H

#include <stdint.h>

#define BGSUPP_FADE_MS 700

typedef struct {
    int suppressed;
    int saved;              /* the layer's opacity before (or set by the UI during) suppression */
    int applied;            /* last opacity value we applied to the layer */
    int fading;             /* 1 while smoothly fading out toward 0 */
    int64_t fade_start_ms;  /* monotonic timestamp when suppression began */
} bg_supp;

typedef int (*bgsupp_get_fn)(void *layer);
typedef void (*bgsupp_set_fn)(void *layer, int opacity);

/* Called on the UI thread, once per round of its loop. want: suppress now. */
static inline void bgsupp_tick_ms(bg_supp *s, int want, int64_t now_ms, void *layer,
                                  bgsupp_get_fn get, bgsupp_set_fn set) {
    if (!layer) return;
    if (want && !s->suppressed) {
        s->saved = get(layer);
        s->suppressed = 1;
        s->applied = s->saved;
        if (s->saved > 0) {
            s->fading = 1;
            s->fade_start_ms = now_ms;
        } else {
            s->fading = 0;
            set(layer, 0);
        }
    } else if (want) {
        int now = get(layer);
        if (now != s->applied) {     /* the UI changed it: remember for restore */
            s->saved = now;
        }
        int target = 0;
        if (s->fading) {
            int64_t el = now_ms - s->fade_start_ms;
            if (el <= 0) {
                target = s->saved;
            } else if (el >= BGSUPP_FADE_MS) {
                target = 0;
                s->fading = 0;
            } else {
                int64_t rem = BGSUPP_FADE_MS - el;
                target = (int)((int64_t)s->saved * rem * rem / ((int64_t)BGSUPP_FADE_MS * BGSUPP_FADE_MS));
            }
        }
        if (now != target) {
            s->applied = target;
            set(layer, target);
        }
    } else if (s->suppressed) {
        s->suppressed = 0;
        s->fading = 0;
        s->applied = s->saved;
        set(layer, s->saved);
    }
}

/* Instant compatibility wrapper for callers without a clock. */
static inline void bgsupp_tick(bg_supp *s, int want, void *layer, bgsupp_get_fn get, bgsupp_set_fn set) {
    bgsupp_tick_ms(s, want, s->suppressed ? s->fade_start_ms + BGSUPP_FADE_MS : 0, layer, get, set);
    if (want && s->fading) {
        s->fading = 0;
        s->applied = 0;
        set(layer, 0);
    }
}

#endif
