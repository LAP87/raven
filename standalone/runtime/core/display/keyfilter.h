/*
 * Key filter for the stock UI's input reads while an app is in front.
 *
 * Apps read the button devices themselves. One that doesn't take them
 * exclusively (tg_ui's EVIOCGRAB works in permissive sessions; under enforcing
 * it is not in dji_services' ioctl allowlist) leaves the hidden stock UI every
 * press, so it could navigate, or change settings, behind the app.
 * core.display filters the UI's own reads instead:
 *
 *  - only the watched keys (the contract's buttons); other input passes;
 *  - presses and repeats of the keys an app takes now are dropped: all of
 *    them while the GUI is hidden, the app's claimed keys while it shows;
 *  - a release passes only if the UI got the press, so the UI never thinks a
 *    key is still down (e.g. the OK that launched the app) and never sees a
 *    release without its press.
 *
 * Header-only so a host test can drive it. SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef KEYFILTER_H
#define KEYFILTER_H

#include <linux/input.h>
#include <stddef.h>

/* One bit per key code: the UI got this key's press and not yet its release. */
typedef struct {
    unsigned char down[(KEY_MAX + 8) / 8];
} kf_state;

static inline int kf_watched(unsigned code, const unsigned *codes, int ncodes) {
    for (int i = 0; i < ncodes; i++)
        if (codes[i] == code) return 1;
    return 0;
}

static inline int kf_is_down(const kf_state *s, unsigned code) {
    return (__atomic_load_n(&s->down[code / 8], __ATOMIC_RELAXED) >> (code % 8)) & 1;
}

static inline void kf_set_down(kf_state *s, unsigned code, int on) {
    unsigned char bit = (unsigned char)(1u << (code % 8));
    if (on) __atomic_fetch_or(&s->down[code / 8], bit, __ATOMIC_RELAXED);
    else __atomic_fetch_and(&s->down[code / 8], (unsigned char)~bit, __ATOMIC_RELAXED);
}

/* Filter n input events in place; returns how many are left (in order).
 * drop: the watched keys whose presses the UI must not get now. */
static inline size_t kf_filter(kf_state *s, struct input_event *ev, size_t n, const unsigned *drop, int ndrop,
                               const unsigned *codes, int ncodes) {
    size_t out = 0;
    for (size_t i = 0; i < n; i++) {
        const struct input_event *e = &ev[i];
        int keep = 1;
        if (e->type == EV_KEY && e->code <= KEY_MAX && kf_watched(e->code, codes, ncodes)) {
            if (e->value == 0) {                 /* release: only after a press the UI got */
                keep = kf_is_down(s, e->code);
                kf_set_down(s, e->code, 0);
            } else if (kf_watched(e->code, drop, ndrop)) {   /* press or repeat the app takes */
                keep = 0;
            } else if (e->value == 1) {
                kf_set_down(s, e->code, 1);
            }
        }
        if (keep) {
            if (out != i) ev[out] = *e;
            out++;
        }
    }
    return out;
}

#endif
