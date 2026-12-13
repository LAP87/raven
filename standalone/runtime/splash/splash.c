/*
 * raven-splash — RAVEN's start screen while tgd swaps the stock UI for RAVEN's.
 *
 *   raven-splash <image.nv12> <ready-file> <max-seconds>
 *
 * Between stopping the stock dji_glasses and the first picture of the new one nobody draws
 * and the goggles show black for 8-10 s. This program puts one picture (960x540 NV12, shown
 * 2x) on DJI's VIDEO0 plane, beneath the GUI plane: it is started while the stock UI still
 * covers the screen, so the picture is already there when that UI goes. It prints "shown"
 * on stdout once the first frame is pushed, and leaves (releasing the plane) shortly after
 * <ready-file> appears (core.display writes it when the new UI has its layers), after
 * <max-seconds>, or on SIGTERM. When VIDEO0 is not free (DJI's liveview holds it) it gives
 * up within 2 s: no splash, nothing else changes.
 *
 * Display HAL calls, offsets and frame layout from tinkerglass/twotoz_analog/video0_plane.h
 * (itself from tinkerglass mods/analog/view/screen.c, AGPL-3.0-or-later).
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define PANEL_W 1920
#define PANEL_H 1080
#define IMG_W (PANEL_W / 2)
#define IMG_H (PANEL_H / 2)
#define IMG_SIZE (IMG_W * IMG_H * 3 / 2)
#define VIDEO0 4
#define NBUF 2
#define FRM_SZ 0x330
#define READY_LINGER_MS 1200   /* the new UI has its layers: give it a moment to draw */
#define REPUSH_MS 500

#define U32(p, o) (*(uint32_t *)((uint8_t *)(p) + (o)))
#define PTR(p, o) (*(void **)((uint8_t *)(p) + (o)))
enum {
    FRM_MEM = 0x20, FRM_FMT = 0x28, FRM_W = 0x38, FRM_H = 0x3c, FRM_STRIDE = 0x40, FRM_LUMA_H = 0x4c,
    FRM_LUMA_SZ = 0x50, FRM_UV_STRIDE = 0x5c, FRM_UV_OFF = 0x60, FRM_UV_H = 0x68, FRM_UV_SZ = 0x6c,
    FRM_PLANES = 0xb0, FMT_NV12 = 2
};

typedef struct { const char *name; void *attach, *detach, *rsv; } hal_dev_t;
typedef struct __attribute__((packed)) {
    uint8_t enable, global_alpha, pre_blend, pad0;
    uint32_t alpha;
    uint8_t alg, order, pad1[2];
    uint32_t pos;
    int32_t x, y;
} blend_t;
typedef int (*pop_cb_t)(void *inst, int8_t plane, void *fb, void *user);

static struct {
    int (*initialize)(hal_dev_t *);
    int (*device_open)(const char *, void *, void **);
    int (*device_start)(void *, void *);
    int (*device_close)(void *);
    int (*mem_alloc)(void *, void **, uint32_t, uint32_t, uint32_t, uint32_t);
    int (*mem_map)(void *, void **);
    int (*mem_sync)(void *, uint32_t);
    int (*display_open)(void *, void **, uint8_t);
    int (*display_close)(void *, void **);
    int (*aquire_plane)(void *, uint8_t, int8_t *);
    int (*release_plane)(void *, int8_t);
    int (*on_frame_cycle)(void *, int8_t, pop_cb_t, void *);
    int (*push_frame)(void *, int8_t, void *);
    int (*blending_set)(void *, int8_t, void *);
} H;

static void *g_ion, *g_dev, *g_disp;
static int8_t g_plane = -1;
static struct { uint8_t *y, *uv; void *fb; int queued; } g_buf[NBUF];
static pthread_mutex_t g_mu = PTHREAD_MUTEX_INITIALIZER;
static volatile sig_atomic_t g_term;

static void on_term(int s) { (void)s; g_term = 1; }

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static int fail(const char *what, int rc) {
    fprintf(stderr, "raven-splash: %s failed (%d)\n", what, rc);
    return -1;
}

static int on_pop(void *inst, int8_t plane, void *fb, void *user) {
    (void)inst; (void)plane; (void)user;
    pthread_mutex_lock(&g_mu);
    for (int i = 0; i < NBUF; i++) if (g_buf[i].fb == fb) g_buf[i].queued = 0;
    pthread_mutex_unlock(&g_mu);
    return 0;
}

static int load_hal(void) {
    void *h = dlopen("libduml_hal.so", RTLD_NOW | RTLD_GLOBAL);
    if (!h) return fail("load libduml_hal.so", ENOENT);
#define L(f, n) do { if (!(*(void **)&H.f = dlsym(h, n))) return fail(n, ENOSYS); } while (0)
    L(initialize, "duss_hal_initialize");
    L(device_open, "duss_hal_device_open");
    L(device_start, "duss_hal_device_start");
    L(device_close, "duss_hal_device_close");
    L(mem_alloc, "duss_hal_mem_alloc");
    L(mem_map, "duss_hal_mem_map");
    L(mem_sync, "duss_hal_mem_sync");
    L(display_open, "duss_hal_display_open");
    L(display_close, "duss_hal_display_close");
    L(aquire_plane, "duss_hal_display_aquire_plane");
    L(release_plane, "duss_hal_display_release_plane");
    L(on_frame_cycle, "duss_hal_display_register_frame_cycle_callback");
    L(push_frame, "duss_hal_display_push_frame");
    L(blending_set, "duss_hal_display_plane_blending_set");
#undef L
    static hal_dev_t devs[3];
    devs[0] = (hal_dev_t){ "/dev/ion0", dlsym(h, "duss_hal_attach_ion_mem"), dlsym(h, "duss_hal_detach_ion_mem"), NULL };
    devs[1] = (hal_dev_t){ "/dev/dji_display", dlsym(h, "duss_hal_attach_disp"), dlsym(h, "duss_hal_detach_disp"), NULL };
    if (!devs[0].attach || !devs[1].attach) return fail("resolve display devices", ENOSYS);
    int rc = H.initialize(devs);
    if (rc) return fail("initialize display library", rc);
    uint32_t zero = 0;
    rc = H.device_open("/dev/ion0", &zero, &g_ion);
    if (!rc) rc = H.device_start(g_ion, &zero);
    if (rc) return fail("open display buffers", rc);
    const uint32_t stride = (PANEL_W + 255u) & ~255u;
    const uint32_t size = (stride * PANEL_H * 3u / 2u + 4095u) & ~4095u;
    for (int i = 0; i < NBUF; i++) {
        uint8_t *f = calloc(1, FRM_SZ);
        void *va = NULL;
        if (!f || H.mem_alloc(g_ion, &PTR(f, FRM_MEM), size, 0x80, 0, 0) || H.mem_map(PTR(f, FRM_MEM), &va) || !va)
            return fail("allocate display buffers", ENOMEM);
        U32(f, FRM_FMT) = FMT_NV12;
        U32(f, FRM_W) = PANEL_W;
        U32(f, FRM_H) = PANEL_H;
        U32(f, FRM_STRIDE) = stride;
        U32(f, FRM_LUMA_H) = PANEL_H;
        U32(f, FRM_LUMA_SZ) = stride * PANEL_H;
        U32(f, FRM_UV_STRIDE) = stride;
        U32(f, FRM_UV_OFF) = stride * PANEL_H;
        U32(f, FRM_UV_H) = PANEL_H / 2u;
        U32(f, FRM_UV_SZ) = stride * PANEL_H / 2u;
        U32(f, FRM_PLANES) = 2;
        g_buf[i].y = va;
        g_buf[i].uv = (uint8_t *)va + stride * PANEL_H;
        g_buf[i].fb = f;
    }
    return 0;
}

static void close_plane(void) {
    if (g_disp) {
        if (g_plane >= 0) H.release_plane(g_disp, g_plane);
        H.display_close(g_dev, &g_disp);
    }
    if (g_dev) H.device_close(g_dev);
    g_disp = g_dev = NULL;
    g_plane = -1;
}

/* VIDEO0 or nothing, within ~2 s: a liveview holding it means a link, and then no splash. */
static int open_plane(void) {
    uint32_t zero = 0;
    int r = H.device_open("/dev/dji_display", &zero, &g_dev);
    if (!r) r = H.display_open(g_dev, &g_disp, 0);
    if (r || !g_disp) { close_plane(); return fail("open display", r ? r : ENODEV); }
    for (int tries = 0; tries < 10 && !g_term; tries++) {
        int8_t plane = VIDEO0;
        r = H.aquire_plane(g_disp, 6, &plane);
        if (!r && plane == VIDEO0) { g_plane = plane; break; }
        if (!r) { if (plane >= 0) H.release_plane(g_disp, plane); break; }
        usleep(200000);
    }
    if (g_plane != VIDEO0) { close_plane(); return fail("acquire video plane", r ? r : ENODEV); }
    blend_t b = { .enable = 1, .global_alpha = 1, .alpha = 255 };
    r = H.blending_set(g_disp, g_plane, &b);
    if (!r) r = H.on_frame_cycle(g_disp, g_plane, on_pop, NULL);
    if (r) { close_plane(); return fail("set up video plane", r); }
    return 0;
}

/* 960x540 NV12 -> 1920x1080 NV12, every pixel doubled. */
static void fill(int i, const uint8_t *img) {
    const uint32_t stride = (PANEL_W + 255u) & ~255u;
    const uint8_t *sy = img, *suv = img + IMG_W * IMG_H;
    for (int y = 0; y < IMG_H; y++) {
        uint8_t *d0 = g_buf[i].y + (size_t)(2 * y) * stride, *d1 = d0 + stride;
        const uint8_t *s = sy + (size_t)y * IMG_W;
        for (int x = 0; x < IMG_W; x++) d0[2 * x] = d0[2 * x + 1] = s[x];
        memcpy(d1, d0, PANEL_W);
    }
    for (int y = 0; y < IMG_H / 2; y++) {
        uint8_t *d0 = g_buf[i].uv + (size_t)(2 * y) * stride, *d1 = d0 + stride;
        const uint8_t *s = suv + (size_t)y * IMG_W;
        for (int x = 0; x < IMG_W / 2; x++) {
            d0[4 * x] = d0[4 * x + 2] = s[2 * x];
            d0[4 * x + 1] = d0[4 * x + 3] = s[2 * x + 1];
        }
        memcpy(d1, d0, PANEL_W);
    }
    H.mem_sync(PTR(g_buf[i].fb, FRM_MEM), 1);
}

static int push(void) {
    int i = -1;
    pthread_mutex_lock(&g_mu);
    for (int k = 0; k < NBUF && i < 0; k++) if (!g_buf[k].queued) { g_buf[k].queued = 1; i = k; }
    pthread_mutex_unlock(&g_mu);
    if (i < 0) return 1;   /* both on screen or queued: the picture is up anyway */
    int r = H.push_frame(g_disp, g_plane, g_buf[i].fb);
    if (r) {
        pthread_mutex_lock(&g_mu);
        g_buf[i].queued = 0;
        pthread_mutex_unlock(&g_mu);
    }
    return r;
}

static uint8_t *read_image(const char *path) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) { fail("open image", errno); return NULL; }
    uint8_t *img = malloc(IMG_SIZE);
    size_t got = 0;
    while (img && got < IMG_SIZE) {
        ssize_t r = read(fd, img + got, IMG_SIZE - got);
        if (r <= 0) break;
        got += (size_t)r;
    }
    close(fd);
    if (!img || got != IMG_SIZE) { free(img); fail("read image (size)", EINVAL); return NULL; }
    return img;
}

int main(int argc, char **argv) {
    if (argc != 4) { fprintf(stderr, "usage: raven-splash <image.nv12> <ready-file> <max-seconds>\n"); return 2; }
    const char *ready = argv[2];
    int64_t end = now_ms() + (int64_t)atoi(argv[3]) * 1000;
    signal(SIGTERM, on_term);
    signal(SIGINT, on_term);
    signal(SIGPIPE, SIG_IGN);

    uint8_t *img = read_image(argv[1]);
    if (!img || load_hal() < 0 || open_plane() < 0) return 1;
    for (int i = 0; i < NBUF; i++) fill(i, img);
    free(img);
    if (push() != 0) { close_plane(); fail("push frame", EIO); return 1; }
    fputs("shown\n", stdout);
    fflush(stdout);
    fclose(stdout);

    int64_t leave = end, last = now_ms();
    while (!g_term && now_ms() < leave) {
        usleep(100000);
        if (leave == end && access(ready, F_OK) == 0) leave = now_ms() + READY_LINGER_MS;
        if (now_ms() - last >= REPUSH_MS) { (void)push(); last = now_ms(); }
    }
    close_plane();
    return 0;
}
