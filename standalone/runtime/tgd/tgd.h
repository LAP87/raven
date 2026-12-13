/* tgd — Raven's standalone launcher, supervisor and installer (from tinkerglass' tgd).
 * SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef TGD_H
#define TGD_H

#include <stdio.h>

#include "tgc.h"
#include "index.h"
#include "plat.h"

#ifndef TG_BUILD_VERSION
#define TG_BUILD_VERSION "dev"
#endif

/* Real path of a contract path, or of a file in a contract dir. */
#define P(buf, abs) tgc_path((buf), sizeof(buf), (abs))
#define PJ(buf, dir, name) tgc_join((buf), sizeof(buf), (dir), (name))

/* Print {"ok":false,"error":...} and return 1. */
int tgd_fail(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

/* Load the index of the current version. 0 ok. */
int tgd_load_current(idx_t *x, char *err, int errlen);
/* Name of the directory `current` points to (no path), or "" */
void tgd_current_dir(char *out, int n);
/* Build properties joined, for the "build changed since install" check. */
void tgd_build_id(char *out, int n);
/* 1 while the vendor root is the RAM install tmpfs (install.c). */
int tgd_is_ram(void);
/* Ask a running session to stop and wait. 0 when stopped (or none ran). */
int tgd_session_stop(int timeout_ms);
/* Ask for a reboot or the power button's power-off; 0 when taken. */
int tgd_power_reboot(void);
int tgd_power_off(void);
/* How long the session may need to wait before stopping a dji_glasses (session.c). */
long tgd_ui_settle_ms(void);
/* How long a stop may take: a UI that just started settles first (up to tgd_ui_settle_ms),
 * then apps, cores and the UI each get their bounded stop. */
#define TGD_STOP_WAIT_MS ((int)tgd_ui_settle_ms() + TG_LIMIT_STOP_TIMEOUT_MS + 6000)

/* Directory tree (tree.c). tree_dir: 0 ok, 1 mode/label not fixable (why set),
 * -1 missing / not a directory. */
int tree_dir(const char *real, mode_t mode, const char *label, int create, int check_only, char *why, size_t n);
/* Create/repair the data tree (+ per-mod dirs of x, may be NULL). 0 ok, 1 warning in err, -1 error. */
int tgd_tree_ensure(const idx_t *x, char *err, int n);
/* Same, read-only. */
int tgd_tree_check(const idx_t *x, char *err, int n);

int cmd_session(int boot, int detach);
/* selinux.c: 0 when the kernel is permissive now, -1 (logged) otherwise */
int selinux_boot_permissive(void);
int cmd_commit(const char *stage, int ram);
int cmd_finalize(void);
int cmd_rollback(void);
int cmd_uninstall(int purge);
int cmd_leave_ram(void);

#endif
