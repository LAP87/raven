// SPDX-License-Identifier: AGPL-3.0-or-later
#ifndef RK_VIDEO0_SCALE_H
#define RK_VIDEO0_SCALE_H
#include <stdint.h>
#include <string.h>
#ifdef __aarch64__
#include <arm_neon.h>
#endif

/* Horizontal taps for 640 -> 1440 or 1920. Each group of 16 output bytes
 * comes from one bounded vector load. Interleaved chroma uses pair indices. */
struct v0_taps {
    uint8_t left[16], right[16], weight[16];
    unsigned offset;
};

struct v0_filter {
    unsigned width;
    struct v0_taps taps[2][1920 / 16];
};

static inline void v0_filter_init(struct v0_filter *f, unsigned width)
{
    if (f->width == width) return;
    f->width = width;
#ifdef __aarch64__
    if (width == 1920) return;
#endif
    for (unsigned uv = 0; uv <= 1; ++uv) {
        int step = 1 + uv, count = 640 / step, dest = (int)width / step;
        for (int x = 0; x < (int)width; x += 16) {
            struct v0_taps *t = &f->taps[uv][x / 16];
            for (int i = 0; i < 16; ++i) {
                int pos = (2 * ((x + i) / step) + 1) * count - dest;
                if (pos < 0) pos = 0;
                int a = pos / (2 * dest), b = a + (a + 1 < count);
                if (!i) t->offset = a * step < 624 ? a * step : 624;
                t->left[i] = a * step + i % step - t->offset;
                t->right[i] = b * step + i % step - t->offset;
                t->weight[i] = ((pos % (2 * dest)) * 16 + dest) / (2 * dest);
            }
        }
    }
}

#ifdef __aarch64__
/* At 3x the centre output is the input itself. Compute the two side
 * samples from the same five-sixteenths tap as the generic filter. */
static inline uint8x16_t v0_side(uint8x16_t a, uint8x16_t b)
{
    uint8x16_t l = vdupq_n_u8(11), r = vdupq_n_u8(5);
    uint16x8_t lo = vmull_u8(vget_low_u8(a), vget_low_u8(l));
    uint16x8_t hi = vmull_high_u8(a, l);
    lo = vmlal_u8(lo, vget_low_u8(b), vget_low_u8(r));
    hi = vmlal_high_u8(hi, b, r);
    return vrshrn_high_n_u16(vrshrn_n_u16(lo, 4), hi, 4);
}

static inline void v0_wide(const uint8_t *in, uint8_t *out, unsigned uv)
{
    uint8x16_t cur = vld1q_u8(in);
    uint8x16_t prev = uv ? vreinterpretq_u8_u16(vdupq_laneq_u16(vreinterpretq_u16_u8(cur), 0))
                         : vdupq_laneq_u8(cur, 0);
    for (unsigned x = 0; x < 640; x += 16) {
        uint8x16_t next;
        if (x < 624) next = vld1q_u8(in+x+16);
        else next = uv ? vreinterpretq_u8_u16(vdupq_laneq_u16(vreinterpretq_u16_u8(cur), 7))
                       : vdupq_laneq_u8(cur, 15);
        if (uv) {
            uint16x8x3_t triplet = {{vreinterpretq_u16_u8(v0_side(cur, vextq_u8(prev,cur,14))),
                                     vreinterpretq_u16_u8(cur),
                                     vreinterpretq_u16_u8(v0_side(cur, vextq_u8(cur,next,2)))}};
            vst3q_u16((uint16_t *)(out+3*x), triplet);
        } else {
            uint8x16x3_t triplet = {{v0_side(cur, vextq_u8(prev,cur,15)), cur,
                                    v0_side(cur, vextq_u8(cur,next,1))}};
            vst3q_u8(out+3*x, triplet);
        }
        prev = cur;
        cur = next;
    }
}
#endif

static inline void v0_horizontal(const struct v0_filter *f, const uint8_t *in,
                                 uint8_t *out, unsigned uv)
{
#ifdef __aarch64__
    if (f->width == 1920) {
        v0_wide(in, out, uv);
        return;
    }
#endif
    for (unsigned x = 0; x < f->width; x += 16) {
        const struct v0_taps *t = &f->taps[uv][x / 16];
        const uint8_t *src = in + t->offset;
#ifdef __aarch64__
        uint8x16_t s = vld1q_u8(src);
        uint8x16_t a = vqtbl1q_u8(s, vld1q_u8(t->left));
        uint8x16_t b = vqtbl1q_u8(s, vld1q_u8(t->right));
        uint8x16_t w = vld1q_u8(t->weight), l = vsubq_u8(vdupq_n_u8(16), w);
        uint16x8_t lo = vmull_u8(vget_low_u8(a), vget_low_u8(l));
        uint16x8_t hi = vmull_high_u8(a, l);
        lo = vmlal_u8(lo, vget_low_u8(b), vget_low_u8(w));
        hi = vmlal_high_u8(hi, b, w);
        vst1q_u8(out + x, vrshrn_high_n_u16(vrshrn_n_u16(lo, 4), hi, 4));
#else
        for (unsigned i = 0; i < 16; ++i) {
            int w = t->weight[i];
            out[x+i] = (src[t->left[i]] * (16-w) + src[t->right[i]] * w + 8) >> 4;
        }
#endif
    }
}

/* Quarter phases use one or two halving adds. Write directly to VIDEO0
 * unless a menu or OSD needs a cached row for blending. */
static __attribute__((noinline)) void v0_vertical(const uint8_t *a, const uint8_t *b, unsigned phase,
                               uint8_t *out, unsigned width)
{
    if (!phase) {
        memcpy(out, a, width);
        return;
    }
    if (phase == 3) { const uint8_t *tmp = a; a = b; b = tmp; }
#ifdef __aarch64__
    /* Both active widths are multiples of 96 bytes. */
    for (unsigned base = 0; base < width; base += 96) {
        for (unsigned x = base; x < base+96; x += 16) {
            uint8x16_t l = vld1q_u8(a+x), r = vld1q_u8(b+x);
            uint8x16_t v = phase == 2 ? vrhaddq_u8(l,r) : vrhaddq_u8(l,vhaddq_u8(l,r));
            vst1q_u8(out+x, v);
        }
    }
#else
    for (unsigned x = 0; x < width; x += 16) {
        for (unsigned i = x; i < x+16; ++i)
            out[i] = phase == 2 ? (a[i]+b[i]+1)/2 : (3*a[i]+b[i]+2)/4;
    }
#endif
}

/* docs/PICTURE-PLAN.md: the picture level of the field being scaled (0..256, from the canvas
 * header). Sharpening a noisy field sharpens its noise, so it fades out with the level. */
static unsigned v0_pq_level;

/* Recover contrast on soft transitions before enlargement. Use samples two
 * columns away to match the horizontal CVBS blur. Flat areas, isolated
 * peaks and whole-row offsets get no boost. Keep within the local range.
 * floor: differences up to it are left alone; cap: the most a pixel moves. */
static inline void v0_detail_k(const uint8_t *in, uint8_t *out, unsigned floor_v, unsigned cap_v)
{
    unsigned x = 2;
    out[0] = in[0];
    out[1] = in[1];
#ifdef __aarch64__
    const uint8x16_t floor = vdupq_n_u8((uint8_t)floor_v), cap = vdupq_n_u8((uint8_t)cap_v);
    for (; x + 16 <= 638; x += 16) {
        uint8x16_t a = vld1q_u8(in+x-2), b = vld1q_u8(in+x+2), c = vld1q_u8(in+x);
        uint8x16_t avg = vrhaddq_u8(a,b);
        uint8x16_t d = vminq_u8(cap, vshrq_n_u8(vqsubq_u8(vabdq_u8(c,avg),floor),1));
        uint8x16_t up = vqsubq_u8(vmaxq_u8(a,b),c);
        uint8x16_t down = vqsubq_u8(c,vminq_u8(a,b));
        uint8x16_t plus = vaddq_u8(c,vminq_u8(d,up));
        uint8x16_t minus = vsubq_u8(c,vminq_u8(d,down));
        vst1q_u8(out+x,vbslq_u8(vcgtq_u8(c,avg),plus,minus));
    }
#endif
    for (; x < 638; ++x) {
        int a = in[x-2], b = in[x+2], c = in[x];
        int delta = c - (a+b+1)/2;
        int d = ((delta < 0 ? -delta : delta) - (int)floor_v)/2;
        if (d > (int)cap_v) d = (int)cap_v;
        int room = delta > 0 ? (a > b ? a : b) - c : c - (a < b ? a : b);
        if (d > room) d = room;
        out[x] = d <= 0 ? c : delta > 0 ? c+d : c-d;
    }
    out[638] = in[638];
    out[639] = in[639];
}

static inline void v0_detail(const uint8_t *in, uint8_t *out)
{
    v0_detail_k(in, out, 3, 12);
}

static inline void v0_resample(const struct v0_filter *f, const uint8_t *src,
                               unsigned height, unsigned first, unsigned end,
                               unsigned top, unsigned bottom, unsigned uv,
                               uint8_t *dst, unsigned stride,
                               void *ctx, int (*active)(void *, unsigned, unsigned),
                               void (*blend)(void *, unsigned, unsigned, uint8_t *))
{
    uint8_t cache[2][1920] __attribute__((aligned(64)));
    unsigned tag[2] = {~0u, ~0u};
    /* sharpening: full on a clean field, none from half the picture level up */
    const unsigned pq = v0_pq_level < 128u ? v0_pq_level : 128u;
    const unsigned d_floor = 3u + pq / 32u, d_cap = 12u * (128u - pq) / 128u;
    unsigned panel = 1080 >> uv, pad = (1920 - f->width) / 2;
    for (unsigned y = top; y < bottom; ++y) {
        /* Centre aligned, clamp to published stripe boundaries. */
        int q = (int)(((2*y+1)*height*2 + panel/2) / panel) - 2;
        if (q < (int)first*4) q = first*4;
        if (q > (int)(end-1)*4) q = (end-1)*4;
        unsigned a = (unsigned)q / 4, b = a + !!(q & 3);
        for (unsigned i = a; i <= b; ++i) {
            if (tag[i&1] == i) continue;
            const uint8_t *line = src + (i-first)*640;
            uint8_t detail[640] __attribute__((aligned(64)));
            if (!uv && d_cap) {
                v0_detail_k(line, detail, d_floor, d_cap);
                line = detail;
            }
            v0_horizontal(f, line, cache[i&1], uv);
            tag[i&1] = i;
        }
        uint8_t scratch[1920] __attribute__((aligned(64)));
        uint8_t *target = dst + y*stride;
        uint8_t *row = active && active(ctx, y, uv) ? scratch : target;
        if (pad) {
            memset(row, uv ? 128 : 16, pad);
            memset(row+1920-pad, uv ? 128 : 16, pad);
        }
        v0_vertical(cache[a&1], cache[b&1], q & 3, row+pad, f->width);
        if (row == scratch) {
            blend(ctx, y, uv, row);
            memcpy(target, row, 1920);
        }
    }
}
#endif
