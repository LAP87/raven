/*
 * Boot trigger and boot gates.
 *
 * init on fw 01.00.1600 reads no rc file from writable storage, but DJI's boot
 * script runs `upgrade_test load_cmd` on every boot, and that runs a saved
 * command line from /cache/upgrade_test as root in u:r:start_dji_system:s0.
 * The command is a constant of this binary: it sets `ctl.loadrc` (init parses
 * /vendor/tinkerglass/boot.rc at runtime; verified in the decompiled init) and
 * then the property that rc waits for. Everything else the platform does runs
 * from init in u:r:dji_services:s0, as before.
 *
 * The files are derived state: /cache is wiped by the stock clean-log path, by
 * factory/aging scripts, by fs_mgr on a mount failure and possibly by an OTA.
 * `tgd boot` therefore re-plants them on every start, and a lost trigger only
 * costs one boot back into the stock UI.
 *
 * The stock reader (libupgrade_common, decompiled):
 *   upgrade_info:        "upgrade_tag:<name>\n" / "value:<value>\n" pairs, ints
 *                        parsed with sscanf("%x"), other lines logged and
 *                        skipped, a missing file created empty;
 *   UP_INFO_BLK_<tag>:   exactly <value> bytes, < 4096, read with
 *                        fread(&buf, size, 1).
 * It deletes both files before running the command, so an interrupted boot
 * cannot repeat it.
 *
 * The same tag carries DJI's own saved command (upgrade_test's resume after a
 * reboot). A block that is not ours is never overwritten or removed: that boot
 * belongs to DJI's flow, and the stock reader consumes it on the next boot.
 *
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#include <ctype.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>

#include "tgd.h"
#include "boot.h"

/* The whole payload, built from the contract at compile time. `: upgrade_test`
 * is the marker the stock code looks for (a no-op shell builtin). No pause
 * between the two setprops: init parses the rc inside the ctl.loadrc request,
 * before setprop returns (decompiled /init; on hardware both happen in the
 * same millisecond), and every millisecond between the stock reader deleting
 * the trigger and `tgd boot` planting it again is a window in which an
 * interrupted boot (power-on from charger mode) loses it. */
#define TG_BOOT_PAYLOAD                                                          \
    "/system/bin/setprop ctl.loadrc " TG_PATH_BOOT_RC                            \
    "; /system/bin/setprop " TG_INIT_BOOT_TRIGGER_PROPERTY " 1; : "              \
    TG_INIT_PAYLOAD_MARKER

/* A tag file longer than this is not ours to rewrite. The stock parser accepts
 * 256 tags of <= 143 + 271 bytes each. */
#define TAG_FILE_MAX (128 * 1024)

#define TAG_LINE "upgrade_tag:" TG_INIT_CACHE_TAG_KEY
#define TAG_LINE_LEN (sizeof TAG_LINE - 1)

const char *boot_payload(void) { return TG_BOOT_PAYLOAD; }

/* ---- reading small files -------------------------------------------------- */

static void tag_path(char *out, size_t n) { tgc_path(out, n, TG_PATH_CACHE_DIR "/" TG_FILE_CACHE_TAG); }
static void block_path(char *out, size_t n) { tgc_path(out, n, TG_PATH_CACHE_DIR "/" TG_FILE_CACHE_BLOCK); }

/* First line of a small file, trimmed; 0 ok, -1 unreadable. */
static int line_trimmed(const char *abs, char *out, size_t n) {
    char p[TGC_PATH_MAX];
    tgc_path(p, sizeof p, abs);
    long r = tgc_read(p, out, n);
    if (r <= 0) return -1;
    size_t l = strcspn(out, "\r\n");
    out[l] = 0;
    while (l && isspace((unsigned char)out[l - 1])) out[--l] = 0;
    size_t s = 0;
    while (out[s] && isspace((unsigned char)out[s])) s++;
    if (s) memmove(out, out + s, l - s + 1);
    return 0;
}

/* Read a whole file: 0 ok (possibly empty), -1 on error or truncation. */
static int read_all(const char *path, char *buf, size_t n) {
    struct stat st;
    buf[0] = 0;
    if (stat(path, &st) < 0) return errno == ENOENT ? 0 : -1;
    if ((size_t)st.st_size >= n) { errno = EFBIG; return -1; }
    return tgc_read(path, buf, n) < 0 ? -1 : 0;
}

/* ---- gates ---------------------------------------------------------------- */

int boot_mode_skip(char *why, size_t n) {
    char v[64];
    if (line_trimmed(TG_PATH_BOOTMODE, v, sizeof v) < 0) {
        snprintf(why, n, "cannot read %s", TG_PATH_BOOTMODE);
        return 1;
    }
    if (strcmp(v, TG_INIT_BOOTMODE_NORMAL)) {
        snprintf(why, n, "bootmode %s is not a normal boot", v);
        return 1;
    }
    if (line_trimmed(TG_PATH_AGING_STATE, v, sizeof v) == 0 && v[0]) {
        static const char *const modes[] = TG_INIT_AGING_MODES;
        for (size_t i = 0; i < TG_INIT_AGING_MODES_COUNT; i++)
            if (!strcmp(v, modes[i])) {
                snprintf(why, n, "aging mode %s", v);
                return 1;
            }
    }
    return 0;
}

/* ---- the trigger files ---------------------------------------------------- */

static int payload_ok(void) {
    const char *s = TG_BOOT_PAYLOAD;
    size_t len = strlen(s);
    return len > 0 && len < TG_LIMIT_BOOT_BLOCK_MAX && strstr(s, TG_INIT_PAYLOAD_MARKER) &&
           !strchr(s, '\n') && !strchr(s, '\r');
}

static int file_matches(const char *path, const char *data, size_t len) {
    char have[65], want[65];
    long long size = -1;
    if (tgc_sha256_file(path, have, &size) < 0 || size != (long long)len) return 0;
    tgc_sha256 c;
    uint8_t d[32];
    tgc_sha256_init(&c);
    tgc_sha256_update(&c, data, len);
    tgc_sha256_final(&c, d);
    for (int i = 0; i < 32; i++) snprintf(want + 2 * i, 3, "%02x", d[i]);
    return !strcasecmp(have, want);
}

/* Value of our tag at the start of a line, or -1 when absent/unparsable. */
static long tag_value(const char *buf) {
    const char *p = buf;
    while (p && *p) {
        if (!strncmp(p, TAG_LINE, TAG_LINE_LEN) && p[TAG_LINE_LEN] == '\n' &&
            !strncmp(p + TAG_LINE_LEN + 1, "value:", 6)) {
            unsigned long v = 0;
            if (sscanf(p + TAG_LINE_LEN + 7, "%lx", &v) == 1 && v < 0x7fffffffUL) return (long)v;
        }
        p = strchr(p, '\n');
        if (p) p++;
    }
    return -1;
}

/* Copy `src` into `dst` dropping our tag pair; new length, or -1 if too long. */
static long merge_without_tag(const char *src, char *dst, size_t cap) {
    size_t n = 0;
    const char *p = src;
    while (*p) {
        const char *eol = strchr(p, '\n');
        size_t len = eol ? (size_t)(eol - p + 1) : strlen(p);
        /* our tag line, also one cut off at the end of the file (no newline) */
        if ((len == TAG_LINE_LEN + 1 || (!eol && len == TAG_LINE_LEN)) && !strncmp(p, TAG_LINE, TAG_LINE_LEN)) {
            p += len;
            if (!strncmp(p, "value:", 6)) {
                eol = strchr(p, '\n');
                p += eol ? (size_t)(eol - p + 1) : strlen(p);
            }
            continue;
        }
        if (n + len >= cap) return -1;
        memcpy(dst + n, p, len);
        n += len;
        p += len;
    }
    return (long)n;
}

/* 1 when the stock reader would run a saved command that is not ours on the
 * next boot: the tag names a size, the block holds at least that many bytes,
 * they contain the marker, and the block is neither our payload nor an older one of ours
 * (one that names our rc or property). Anything else runs
 * nothing (a missing or damaged pair is deleted unread) and may be replaced.
 * An unreadable tag file next to a block that is not ours counts as foreign. */
static int foreign_pending(const char *tp, const char *bp) {
    struct stat st;
    if (lstat(bp, &st) < 0) return 0;
    if (!S_ISREG(st.st_mode)) return 1;
    if (file_matches(bp, TG_BOOT_PAYLOAD, strlen(TG_BOOT_PAYLOAD))) return 0;
    char *tags = malloc(TAG_FILE_MAX);
    if (!tags) return 1;
    long v = read_all(tp, tags, TAG_FILE_MAX) == 0 ? tag_value(tags) : -2;
    free(tags);
    if (v == -2) return 1;
    if (v <= 0 || v >= TG_LIMIT_BOOT_BLOCK_MAX) return 0;
    char blk[TG_LIMIT_BOOT_BLOCK_MAX + 1];
    long got = tgc_read(bp, blk, (size_t)v + 1);
    if (got < v) return 0;
    blk[v] = 0;
    if (!strstr(blk, TG_INIT_PAYLOAD_MARKER)) return 0;
    /* ours from another version (the payload changed, e.g. the dropped sleep): it names our
     * rc or our property; replace it like any stale trigger of ours */
    if (strstr(blk, TG_PATH_BOOT_RC) || strstr(blk, TG_INIT_BOOT_TRIGGER_PROPERTY)) return 0;
    return 1;
}

int boot_trigger_present(void) {
    if (!payload_ok()) return 0;
    char bp[TGC_PATH_MAX], tp[TGC_PATH_MAX], *buf;
    block_path(bp, sizeof bp);
    tag_path(tp, sizeof tp);
    if (!file_matches(bp, TG_BOOT_PAYLOAD, strlen(TG_BOOT_PAYLOAD))) return 0;
    if (!(buf = malloc(TAG_FILE_MAX))) return 0;
    int ok = read_all(tp, buf, TAG_FILE_MAX) == 0 && tag_value(buf) == (long)strlen(TG_BOOT_PAYLOAD);
    free(buf);
    return ok;
}

int boot_trigger_readable(void) {
    char bp[TGC_PATH_MAX], tp[TGC_PATH_MAX];
    block_path(bp, sizeof bp);
    tag_path(tp, sizeof tp);
    return !((access(bp, R_OK) < 0 && errno == EACCES) || (access(tp, R_OK) < 0 && errno == EACCES));
}

int boot_trigger_ensure(void) {
    return boot_trigger_present() ? 0 : boot_trigger_plant();
}

int boot_trigger_remove(void) {
    char tp[TGC_PATH_MAX], bp[TGC_PATH_MAX], dir[TGC_PATH_MAX];
    tag_path(tp, sizeof tp);
    block_path(bp, sizeof bp);
    P(dir, TG_PATH_CACHE_DIR);
    int rc = 0;
    if (foreign_pending(tp, bp)) {
        tgc_log('I', "tgd", "a saved command that is not ours is pending in %s; left alone", dir);
        return 0;
    }

    char *old = malloc(TAG_FILE_MAX), *neu = malloc(TAG_FILE_MAX);
    if (!old || !neu) { free(old); free(neu); return -1; }
    if (read_all(tp, old, TAG_FILE_MAX) < 0) rc = -1;
    else if (strstr(old, TAG_LINE)) {
        long n = merge_without_tag(old, neu, TAG_FILE_MAX);
        if (n < 0 || tgc_write_atomic(tp, neu, (size_t)n, 0600) < 0) rc = -1;
        else tgc_log('I', "tgd", "boot trigger tag removed");
    }
    free(old);
    free(neu);
    if (unlink(bp) == 0) tgc_log('I', "tgd", "boot trigger block removed");
    else if (errno != ENOENT) rc = -1;
    tgc_fsync_dir(dir);
    return rc;
}

int boot_trigger_plant(void) {
    if (!payload_ok()) {
        tgc_log('E', "tgd", "boot payload is invalid (length, newline or marker)");
        return -1;
    }
    const char *payload = TG_BOOT_PAYLOAD;
    size_t plen = strlen(payload);
    char tp[TGC_PATH_MAX], bp[TGC_PATH_MAX], dir[TGC_PATH_MAX];
    tag_path(tp, sizeof tp);
    block_path(bp, sizeof bp);
    P(dir, TG_PATH_CACHE_DIR);
    if (!tgc_is_dir(dir) && tgc_mkdirs(dir, 0700) < 0) {
        tgc_log('E', "tgd", "cannot create %s: %s", dir, strerror(errno));
        return -1;
    }

    if (foreign_pending(tp, bp)) {
        tgc_log('W', "tgd", "a saved command that is not ours is pending in %s (DJI's upgrade test); "
                "not planting, the next boot belongs to it", dir);
        return BOOT_TRIGGER_FOREIGN;
    }

    /* block first: a tag whose block is missing would only be deleted again by
     * the stock reader at the next boot */
    if (tgc_write_atomic(bp, payload, plen, 0600) < 0) {
        tgc_log('E', "tgd", "cannot write %s: %s", bp, strerror(errno));
        return -1;
    }

    char *old = malloc(TAG_FILE_MAX), *neu = malloc(TAG_FILE_MAX);
    if (!old || !neu) { free(old); free(neu); return -1; }
    if (read_all(tp, old, TAG_FILE_MAX) < 0) {
        tgc_log('E', "tgd", "cannot read %s: %s", tp, strerror(errno));
        free(old);
        free(neu);
        return -1;
    }
    long n = merge_without_tag(old, neu, TAG_FILE_MAX);
    free(old);
    if (n < 0) {
        tgc_log('E', "tgd", "%s is too long to merge, not planting", tp);
        free(neu);
        return -1;
    }
    if (n && neu[n - 1] != '\n') neu[n++] = '\n';
    int w = snprintf(neu + n, TAG_FILE_MAX - (size_t)n, TAG_LINE "\nvalue:0x%zx\n", plen);
    if (w < 0 || (size_t)w >= TAG_FILE_MAX - (size_t)n) { free(neu); return -1; }
    n += w;
    if (tgc_write_atomic(tp, neu, (size_t)n, 0600) < 0) {
        tgc_log('E', "tgd", "cannot write %s: %s", tp, strerror(errno));
        free(neu);
        return -1;
    }
    free(neu);

    /* read both back: a plant we cannot verify is no plant */
    if (!boot_trigger_present()) {
        tgc_log('E', "tgd", "boot trigger does not read back as written, removing it");
        boot_trigger_remove();
        return -1;
    }
    tgc_log('I', "tgd", "boot trigger planted (%zu bytes)", plen);
    return 0;
}
