/*
 * core.background — RAVEN's home screen background, for the standalone runtime.
 *
 * The stock UI loads its idle-screen background from
 * /system/etc/extern_bitmap/background_disconnect.jpg once, when it starts; its image loader
 * opens it on a worker thread and decodes it in hardware. This module interposes open/openat
 * (and stat, which the loader's cache key uses) for that one name and serves RAVEN's picture,
 * <current>/core/assets/raven_background.jpg, instead. /system is never touched; without the
 * file (or before init) the stock picture shows. DJI's screensaver pictures are left alone.
 *
 * Derived from tinkerglass' mods/background/background.c (v0.3.0, AGPL-3.0-or-later,
 * Copyright Zuim and contributors), itself based on natartos' hook_bitmap (grom-labs); cut
 * down to one fixed picture: no presets, settings, upload or live reload. See standalone/NOTICE.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

#include "tg.h"

TG_MOD("core.background");

#define PICTURE "background_disconnect.jpg"
#define OURS "assets/raven_background.jpg"

static const tg_host *H;
static char g_pic[320];              /* RAVEN's picture; empty: serve the stock one */
static int g_ready;                  /* tg_mod_init ran and found the picture */

static const char *const SOURCES[] = { "/system/etc/extern_bitmap/", "/etc/extern_bitmap/" };

/* 1 and RAVEN's picture in out, when `path` is the stock background */
static int redirect(const char *path, const char **out) {
    if (!__atomic_load_n(&g_ready, __ATOMIC_ACQUIRE) || !path || path[0] != '/') return 0;
    for (size_t i = 0; i < sizeof SOURCES / sizeof SOURCES[0]; i++) {
        size_t l = strlen(SOURCES[i]);
        if (strncmp(path, SOURCES[i], l)) continue;
        if (strcmp(path + l, PICTURE)) return 0;
        *out = g_pic;
        return 1;
    }
    return 0;
}

/* the image loader's cache key: report the file that open() will serve */
__attribute__((visibility("default"))) int stat(const char *path, struct stat *st) {
    redirect(path, &path);
    return (int)syscall(__NR_newfstatat, AT_FDCWD, path, st, 0);
}

__attribute__((visibility("default"))) int stat64(const char *path, struct stat64 *st) {
    return stat(path, (struct stat *)st);
}

static int mode_arg(int flags, va_list ap) {
    return (flags & O_CREAT) ? va_arg(ap, int) : 0;
}

static int do_openat(int dirfd, const char *path, int flags, int mode) {
    redirect(path, &path);
    return (int)syscall(__NR_openat, dirfd, path, flags, mode);
}

__attribute__((visibility("default"))) int open(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = mode_arg(flags, ap);
    va_end(ap);
    return do_openat(AT_FDCWD, path, flags, mode);
}

__attribute__((visibility("default"))) int open64(const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = mode_arg(flags, ap);
    va_end(ap);
    return do_openat(AT_FDCWD, path, flags | O_LARGEFILE, mode);
}

/* The image loader uses openat(); relative paths keep their dirfd. */
__attribute__((visibility("default"))) int openat(int dirfd, const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = mode_arg(flags, ap);
    va_end(ap);
    return do_openat(dirfd, path, flags, mode);
}

__attribute__((visibility("default"))) int openat64(int dirfd, const char *path, int flags, ...) {
    va_list ap;
    va_start(ap, flags);
    int mode = mode_arg(flags, ap);
    va_end(ap);
    return do_openat(dirfd, path, flags | O_LARGEFILE, mode);
}

__attribute__((visibility("default"))) int tg_mod_init(const tg_host *host) {
    H = host;
    char files[256];
    if (H->path(TG_PATH_KIND_FILES, NULL, files, sizeof files) < 0) return -1;
    snprintf(g_pic, sizeof g_pic, "%s/%s", files, OURS);
    if (access(g_pic, R_OK) != 0) {
        TG_LOG(H, TG_WARN, "background: %s missing, the stock picture shows", g_pic);
        return 0;
    }
    TG_LOG(H, TG_INFO, "background: RAVEN's picture");
    __atomic_store_n(&g_ready, 1, __ATOMIC_RELEASE);
    return 0;
}
