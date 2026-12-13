/*
 * tg_popup.h — the popup frame file shared by tg_ui (the app writes) and core.display (the UI
 * shows it): run/display/popup, a tg_popup_hdr and then w x h premultiplied BGRA pixels.
 *
 * One writer, one reader, no lock between them: the sequence number is a seqlock. The writer
 * makes it odd while it changes pixels and even again when the frame is complete; a reader
 * copies only while it is even and checks it did not move meanwhile. Each frame also names the
 * part that changed since the previous frame (dirty), so a reader that has the previous frame
 * copies and redraws only that part; one that missed a frame copies everything.
 *
 * Header-only so a host test can drive both sides. SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef TG_POPUP_H
#define TG_POPUP_H

#include <stdint.h>
#include <string.h>

#define TG_POPUP_MAGIC 0x32504754u   /* "TGP2" */

typedef struct {
    uint32_t magic;
    uint32_t seq;                    /* 0: no frame yet; odd: being written; even: complete */
    int32_t x, y, w, h;              /* the card on the screen */
    int32_t dx0, dy0, dx1, dy1;      /* changed since the previous frame (card coordinates, x1/y1
                                        exclusive; empty when dx1 <= dx0) */
} tg_popup_hdr;

typedef struct { int x0, y0, x1, y1; } tg_popup_rect;

static inline uint32_t *tg_popup_pixels(tg_popup_hdr *h) { return (uint32_t *)(h + 1); }

/* Writer: copy the card (w x h at the header's place) out of a canvas of `stride` pixels per
 * line, premultiplied, and publish it. Only pixels that differ from the previous frame are
 * written; a frame without changes is not published. Returns 1 published, 0 nothing changed. */
static inline int tg_popup_write(tg_popup_hdr *h, const uint32_t *canvas, int stride) {
    uint32_t seq = __atomic_load_n(&h->seq, __ATOMIC_RELAXED);
    int first = seq == 0;
    __atomic_store_n(&h->seq, seq + 1, __ATOMIC_RELAXED);
    __atomic_thread_fence(__ATOMIC_RELEASE);
    int x0 = h->w, y0 = h->h, x1 = 0, y1 = 0;
    uint32_t *o = tg_popup_pixels(h);
    for (int y = 0; y < h->h; y++) {
        const uint32_t *s = canvas + (size_t)(h->y + y) * stride + h->x;
        uint32_t *d = o + (size_t)y * h->w;
        int lo = -1, hi = -1;
        for (int x = 0; x < h->w; x++) {
            uint32_t p = s[x], a = p >> 24;
            if (a != 255) {
                uint32_t r = (((p >> 16) & 255) * a + 127) / 255, g = (((p >> 8) & 255) * a + 127) / 255,
                         b = ((p & 255) * a + 127) / 255;
                p = a << 24 | r << 16 | g << 8 | b;
            }
            if (!first && d[x] == p) continue;
            d[x] = p;
            if (lo < 0) lo = x;
            hi = x;
        }
        if (lo < 0) continue;
        if (lo < x0) x0 = lo;
        if (hi + 1 > x1) x1 = hi + 1;
        if (y < y0) y0 = y;
        y1 = y + 1;
    }
    if (x1 <= x0) {                  /* nothing changed: the previous frame stands */
        __atomic_store_n(&h->seq, seq, __ATOMIC_RELEASE);
        return 0;
    }
    h->dx0 = x0; h->dy0 = y0; h->dx1 = x1; h->dy1 = y1;
    uint32_t next = seq + 2;
    if (next == 0) next = 2;         /* 0 means "no frame" */
    __atomic_store_n(&h->seq, next, __ATOMIC_RELEASE);
    return 1;
}

/* Reader, before copying: the frame's sequence number if a complete one is there (0 if not). */
static inline uint32_t tg_popup_begin(const tg_popup_hdr *h) {
    uint32_t s = __atomic_load_n(&h->seq, __ATOMIC_ACQUIRE);
    return (s & 1) ? 0 : s;
}

/* Reader: what to copy for frame `seq` when the reader has frame `have` (0: nothing usable).
 * Only the dirty part when `seq` is the very next frame, else the whole card. */
static inline tg_popup_rect tg_popup_area(const tg_popup_hdr *h, uint32_t seq, uint32_t have) {
    uint32_t next = have + 2 ? have + 2 : 2;
    if (have && seq == next && h->dx1 > h->dx0 && h->dy1 > h->dy0 && h->dx0 >= 0 && h->dy0 >= 0 &&
        h->dx1 <= h->w && h->dy1 <= h->h)
        return (tg_popup_rect){ h->dx0, h->dy0, h->dx1, h->dy1 };
    return (tg_popup_rect){ 0, 0, h->w, h->h };
}

/* Reader, after copying: 1 if the frame did not change meanwhile (the copy is good). */
static inline int tg_popup_end(const tg_popup_hdr *h, uint32_t seq) {
    __atomic_thread_fence(__ATOMIC_ACQUIRE);
    return __atomic_load_n(&h->seq, __ATOMIC_RELAXED) == seq;
}

#endif /* TG_POPUP_H */
