/*
 * view_menu.h — the RAVEN quick menu inside analog_view's VIDEO0 loop (UI/UX plan, U1).
 *
 * 5D press opens a card on the right third over the live picture: Channel ‹ ›, Band ‹ ›, Best
 * signal, Top bar, Exit to digital (Scan and Receiver come in U3/U4). Changing channel or band
 * tunes at once (the receiver keeps running), saves analog.conf, and the picture keeps playing.
 *
 * Buttons: DJI's UI stays in front of VIDEO0 (lease alpha 255), so it would get every press.
 * The lease line claims the buttons core.display keeps from DJI's UI while that UI is not busy:
 * only OK while the menu is closed (DJI's BACK and the rest keep working), all six while it is
 * open. We read the same input devices without a grab.
 *
 * Top bar (U2): channel, MHz, signal bars, lock and video standard at full resolution, fed from
 * the daemon's OSD state (shared canvas seqlock) rather than analog.status; On / Auto / Off saved
 * as topbar= in analog.conf. Auto shows it for 3 s after a channel change, a lock change or the
 * menu closing. A quiet "No video" card shows after 1 s without a lock, whatever the setting.
 * All of it (bar, card, menu) is one overlay; the old 5x7 OSD is off while this runs.
 *
 * Drawing: raven_ui.c on an off-screen tg_ui canvas (the UI library's draw code and fonts, no
 * display, no lease), turned into NV12 + alpha (ui/raven_overlay.h) only when something on the
 * card changes; video0_plane.h blends it row by row while it scales the picture. Drawing and
 * converting take ~35 ms on the A53, so they run on their own thread into the overlay the
 * present is not using (two of them), and the picture never waits for a redraw.
 * SPDX-License-Identifier: AGPL-3.0-or-later
 */
#ifndef VIEW_MENU_H
#define VIEW_MENU_H

#include <linux/input.h>
#include <sys/ioctl.h>

#include "ui_internal.h"   /* the UI library's canvas struct, for an off-screen canvas */

#ifdef RK_PROFILE_N3_0900
struct view_menu;
static void vm_record_toggle(struct view_menu *vm);

#define VM_LEASE_KEYS(keys) v0_lease_keys(keys)
#define VM_RECORD_TOGGLE(vm) vm_record_toggle(vm)
#else
#define VM_LEASE_KEYS(keys) v0_lease_keys(keys)
#endif
#include "raven_menu.h"

#define VM_KEY_FD(i) (vm.ready ? vm.key_fd[i] : -1)

static void *vm_thread(void *arg);

static tg_ui *vm_canvas_open(void)
{
    tg_ui *ui = calloc(1, sizeof *ui);
    if (!ui) return NULL;
    snprintf(ui->app, sizeof ui->app, "twotoz_analog");
    ui->lease_fd = ui->key_fd[0] = ui->key_fd[1] = ui->popup_fd = ui->popup_lock = -1;
    char fonts[256];
    const char *fe = getenv("TG_UI_FONTS");
    if (fe && *fe) snprintf(fonts, sizeof fonts, "%s", fe);
    else snprintf(fonts, sizeof fonts, "%s/%s", TG_PATH_CURRENT, TG_FILE_UI_FONTS);
    ui->px = calloc((size_t)TG_UI_W * TG_UI_H, 4);
    if (!ui->px || ui_fonts_load(ui, fonts) < 0) {
        free(ui->px);
        free(ui);
        return NULL;
    }
    return ui;
}

/* The buttons by device name: gpio_keys (OK, BACK) and omc_keys (the 5D joystick, a uinput
 * device). The contract's event numbers are what a fresh boot gives; omc_keys is renumbered
 * whenever DJI's UI is restarted (seen: event1 after a tinkerglass session switch). */
static int vm_open_input(const char *name, const char *fallback)
{
#ifdef RK_PROFILE_N3_0900
    for (int n = 0; n < 64; n++) {
#else
    for (int n = 0; n < 16; n++) {
#endif
        char p[64], got[64] = "";
        snprintf(p, sizeof p, "%s/event%d", TG_PATH_INPUT_DIR, n);
        int fd = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);   /* no grab: DJI's UI shares them */
        if (fd < 0) continue;
        if (ioctl(fd, EVIOCGNAME(sizeof got - 1), got) > 0 && !strcmp(got, name)) return fd;
        close(fd);
    }
    char p[64];
    snprintf(p, sizeof p, "%s/%s", TG_PATH_INPUT_DIR, fallback);
#ifdef RK_PROFILE_N3_0900
    int fd = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
    if (fd >= 0) {
        char got[64] = "";
        /* A known different device at the old event number is never a substitute. */
        if (ioctl(fd, EVIOCGNAME(sizeof got - 1), got) > 0 && strcmp(got, name)) {
            close(fd);
            return -1;
        }
    }
    return fd;
#else
    return open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
#endif
}

static int vm_keys_open(struct view_menu *vm)
{
    vm->key_fd[0] = vm_open_input("gpio_keys", TG_KEY_OK_DEV);
    vm->key_fd[1] = vm_open_input("omc_keys", TG_KEY_UP_DEV);
#ifdef RK_PROFILE_N3_0900
    if (vm->key_fd[0] < 0 && vm->key_fd[1] < 0) return -1;
    if (vm->key_fd[1] < 0) vm_log("omc_keys absent; using gpio_keys only");
    else if (vm->key_fd[0] < 0) vm_log("gpio_keys absent; using omc_keys only");
    else vm_log("gpio_keys and omc_keys open");
    return 0;
#else
    return vm->key_fd[0] >= 0 && vm->key_fd[1] >= 0 ? 0 : -1;
#endif
}

static int vm_busy(const struct view_menu *vm)
{
    const char *a = getenv("RK_GUI_ALPHA");
    if (a && *a && atoi(a) == 0) return 0;   /* DJI GUI hidden: invisible dialogs must not steal keys */
    return access(vm->busy_path, F_OK) == 0;
}

/* --- per loop ----------------------------------------------------------------------------- */

static void vm_init(struct view_menu *vm, const char *logo)
{
    vm_brain_init(vm, 0u);
    const char *root = getenv("RK_RUN_ROOT");
#ifdef RK_PROFILE_N3_0900
    const char *r = (root && *root) ? root : TG_PATH_RUN;
    snprintf(vm->busy_path, sizeof vm->busy_path, "%s/%s", r, TG_FILE_UI_BUSY);
    snprintf(vm->rec_cmd_path, sizeof vm->rec_cmd_path, "%s/record.cmd", r);
    snprintf(vm->rec_state_path, sizeof vm->rec_state_path, "%s/record.state", r);
#else
    snprintf(vm->busy_path, sizeof vm->busy_path, "%s/%s", root && *root ? root : TG_PATH_RUN, TG_FILE_UI_BUSY);
#endif
    if (access(RK_ANALOG_IPC "/no_menu", F_OK) == 0) { vm_log("off (no_menu)"); return; }
    vm->ui = vm_canvas_open();
    vm->ovl[0] = calloc(1, sizeof *vm->ovl[0]);
    vm->ovl[1] = calloc(1, sizeof *vm->ovl[1]);
    if (!vm->ui || !vm->ovl[0] || !vm->ovl[1] || vm_keys_open(vm) < 0) {
#ifdef RK_PROFILE_N3_0900
        char msg[128];
        snprintf(msg, sizeof msg, "unavailable (ui=%d ovl0=%d ovl1=%d fd0=%d fd1=%d)",
                 vm->ui != NULL, vm->ovl[0] != NULL, vm->ovl[1] != NULL, vm->key_fd[0], vm->key_fd[1]);
        vm_log(msg);
#else
        vm_log("unavailable (fonts, memory or buttons)");
#endif
        return;
    }
    /* touch the canvas and the block tables now, not on the first 5D press (~1 s of page faults) */
    memset(vm->ui->px, 0, (size_t)TG_UI_W * TG_UI_H * 4u);
    for (int i = 0; i < 2; i++) {
        memset(vm->ovl[i], 0, offsetof(struct raven_ovl, pool));
        memset(vm->ovl[i]->pool, 0, 1u << 20);   /* a menu uses well under 1 MB of the pool */
    }
    pthread_mutex_init(&vm->mu, NULL);
    pthread_cond_init(&vm->cv, NULL);
    if (pthread_create(&vm->th, NULL, vm_thread, vm) != 0) {
        vm_log("unavailable (thread)");
        return;
    }
    if (raven_logo_load(logo) < 0) vm_log("logo missing: text header");
    vm->ready = 1;
    vm_log("ready");
}

/* After the lease is taken: claim the 5D press. */
static void vm_lease_ready(struct view_menu *vm)
{
    if (vm->ready) v0_lease_keys(vm->open ? VM_KEYS_OPEN : VM_KEYS_CLOSED);
}

#ifdef RK_PROFILE_N3_0900
static enum vm_key vm_map(unsigned code)
{
    switch (code) {
    case TG_KEY_OK_CODE: return VM_OK;
    case TG_KEY_BACK_CODE: return VM_BACK;
    case TG_KEY_UP_CODE: return VM_UP;
    case TG_KEY_DOWN_CODE: return VM_DOWN;
    case TG_KEY_LEFT_CODE: return VM_LEFT;
    case TG_KEY_RIGHT_CODE: return VM_RIGHT;
    default: return VM_NONE;
    }
}

static void vm_record_toggle(struct view_menu *vm)
{
    if (!vm->rec_cmd_path[0]) return;
    char tmp[272];
    snprintf(tmp, sizeof tmp, "%s.tmp", vm->rec_cmd_path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        vm_log("record command open failed");
        return;
    }
    static const char cmd[] = "toggle\n";
    ssize_t wr = write(fd, cmd, sizeof cmd - 1);
    int ok = close(fd) == 0 && wr == (ssize_t)(sizeof cmd - 1);
    if (!ok || rename(tmp, vm->rec_cmd_path) != 0) {
        unlink(tmp);
        vm_log("record command write failed");
        return;
    }
    vm->show_until = vm_ms() + VM_AUTO_SHOW_MS;
    vm->last_rec_poll_ms = 0;   /* pick up the updated state on the next poll */
    vm->dirty = 1;
}

static void vm_poll_record(struct view_menu *vm, uint64_t now)
{
    if (!vm->rec_state_path[0] || (vm->last_rec_poll_ms && now - vm->last_rec_poll_ms < 200)) return;
    vm->last_rec_poll_ms = now;
    char buf[128];
    long n = rk_read_text(vm->rec_state_path, buf, sizeof buf);
    if (n <= 0) return;
    int rec = rk_kv_int(buf, "rec", 0) != 0;
    if (rec != vm->m.rec) {
        vm->m.rec = rec;
        vm->show_until = now + VM_AUTO_SHOW_MS;
        vm->dirty = 1;
    }
#else
static enum vm_key vm_map(int dev, unsigned code)
{
    if (dev == 0) {
        if (code == TG_KEY_OK_CODE) return VM_OK;
        if (code == TG_KEY_BACK_CODE) return VM_BACK;
    } else {
        if (code == TG_KEY_UP_CODE) return VM_UP;
        if (code == TG_KEY_DOWN_CODE) return VM_DOWN;
        if (code == TG_KEY_LEFT_CODE) return VM_LEFT;
        if (code == TG_KEY_RIGHT_CODE) return VM_RIGHT;
    }
    return VM_NONE;
#endif
}

/* Read the buttons; video_up: a picture (or the waiting card) is on VIDEO0, the menu may open. */
static void vm_poll_keys(struct view_menu *vm, int video_up)
{
    if (!vm->ready) return;
    int busy = vm_busy(vm);
    uint64_t now = vm_ms();
    for (int i = 0; i < 2; i++) {
#ifdef RK_PROFILE_N3_0900
        if (vm->key_fd[i] < 0) continue;
#endif
        struct input_event ev[16];
        ssize_t r;
        while ((r = read(vm->key_fd[i], ev, sizeof ev)) > 0) {
            for (size_t j = 0; j < (size_t)r / sizeof ev[0]; j++) {
                if (ev[j].type != EV_KEY || ev[j].value == 0) continue;
#ifdef RK_PROFILE_N3_0900
                enum vm_key k = vm_map(ev[j].code);
#else
                enum vm_key k = vm_map(i, ev[j].code);
#endif
                if (k == VM_NONE) continue;
                /* DJI's own menu has the buttons while it is busy */
                if (busy) continue;
                if (!vm->open && (!video_up || ev[j].value != 1)) continue;   /* open on a press, not a repeat */
                vm->last_key_ms = now;
                vm_key(vm, k);
            }
        }
#ifdef RK_PROFILE_N3_0900
        if (!r || (r < 0 && errno == ENODEV)) {
            close(vm->key_fd[i]);
            vm->key_fd[i] = -1;
            vm_log("input disconnected; continuing VIDEO0");
        }
    }
    vm_tick(vm, now);
    vm_poll_record(vm, now);
#else
    }
    vm_tick(vm, now);
#endif
    if (!vm->osd_seen && now - vm->last_refresh_ms >= VM_REFRESH_MS) {
        vm->last_refresh_ms = now;
        int locked = vm->m.locked;
        vm_load_status(vm);
        if (locked != vm->m.locked) vm_lock_changed(vm, now);
    }
}

#ifdef RK_PROFILE_N3_0900
/* The receiver OSD (the old top bar) under the Top bar setting. Auto: while there is no lock,
 * while recording, and for a few seconds after a change. */
static int vm_topbar_visible(const struct view_menu *vm)
{
    if (vm->m.topbar == RAVEN_TOPBAR_ON || (!vm->ready && vm->m.topbar != RAVEN_TOPBAR_OFF)) return 1;
    if (vm->m.topbar == RAVEN_TOPBAR_OFF) return 0;
    return vm->open || vm->m.rec || vm_ms() < vm->show_until;
#else
/* The receiver OSD (the old top bar) under the Top bar setting. Auto: while there is no lock and
 * for a few seconds after a change. */
static int vm_topbar_visible(const struct view_menu *vm)
{
    if (vm->m.topbar == RAVEN_TOPBAR_ON || (!vm->ready && vm->m.topbar != RAVEN_TOPBAR_OFF)) return 1;
    if (vm->m.topbar == RAVEN_TOPBAR_OFF) return 0;
    return vm->open || vm_ms() < vm->show_until;
#endif
}

/* The daemon's OSD state (NULL: none yet): the tuned channel and what the receiver sees. */
static void vm_osd(struct view_menu *vm, const struct rk_osd_state *st)
{
    if (!st) return;
    uint64_t now = vm_ms();
    vm->osd_seen = 1;
    int locked = (st->flags & RK_OSD_LOCK) != 0;
    if (st->freq_mhz && (int)st->freq_mhz != vm->m.freq) vm->show_until = now + VM_AUTO_SHOW_MS;
    if (st->freq_mhz) vm->m.freq = (int)st->freq_mhz;
    int b = rk_band_index(st->band[0]);
    if (b >= 0 && st->band[1] >= '1' && st->band[1] <= '8') {
        vm->m.band = b;
        vm->m.ch = st->band[1] - '1';
    }
    vm->m.dbm = st->dbm;
    vm->m.std = !locked ? RAVEN_STD_NONE : st->std == 2 ? RAVEN_STD_PAL : st->std == 1 ? RAVEN_STD_NTSC : RAVEN_STD_NONE;
    if (locked != vm->m.locked) {
        vm->m.locked = locked;
        vm_lock_changed(vm, now);
    }
}

/* The view's frame rate for the bar: fields in, frames shown, per second (fps_frame). */
static void vm_fps(struct view_menu *vm, unsigned feed, unsigned out)
{
    vm->m.fps_feed = (int)feed;
    vm->m.fps_out = (int)out;
}

static struct vm_scene vm_scene_now(const struct view_menu *vm)
{
    struct vm_scene sc;
    memset(&sc, 0, sizeof sc);
    sc.bar = vm_topbar_visible(vm);
    sc.menu = vm->open;
    sc.novideo = !vm->m.locked && vm_ms() - vm->nolock_since >= VM_NOVIDEO_MS;
    if (!sc.bar && !sc.menu && !sc.novideo) return sc;
    sc.sel = vm->sel;
    if (sc.menu) {
        sc.screen = vm->screen;
        sc.cur = vm_cur(vm);
        sc.scan_seq = vm->scan_seq;
    }
    sc.band = vm->m.band;
    sc.ch = vm->m.ch;
    sc.freq = vm->m.freq;
    sc.locked = vm->m.locked;
    sc.std = vm->m.std;
#ifdef RK_PROFILE_N3_0900
    sc.rec = vm->m.rec;
#endif
    if (sc.bar || sc.menu) {   /* the signal is drawn in the bar and the menu header */
        sc.level = raven_signal_level(vm->m.dbm);
        sc.dbm = vm->m.dbm;
    }
    if (sc.bar) {              /* the frame rate too (it changes once a second at most) */
        sc.fps_feed = vm->m.fps_feed;
        sc.fps_out = vm->m.fps_out;
    }
    return sc;
}

/* The menu thread: draw the latest request into the overlay the present is not using, then
 * publish it (unless the menu was closed or asked again meanwhile). */
static void *vm_thread(void *arg)
{
    struct view_menu *vm = arg;
    int front = -1;
    unsigned bb_top = 0, bb_bottom = 0;
    pthread_mutex_lock(&vm->mu);
    for (;;) {
        while (vm->req == vm->done) pthread_cond_wait(&vm->cv, &vm->mu);
        unsigned gen = vm->req;
        raven_model m = vm->snap;
        struct vm_scene sc = vm->snap_scene;
        raven_diag d = vm->snap_diag;
        pthread_mutex_unlock(&vm->mu);

        uint32_t *px = vm->ui->px;
        for (unsigned y = bb_top; y < bb_bottom; y++) memset(px + (size_t)y * TG_UI_W, 0, TG_UI_W * 4u);
        int top = TG_UI_H, bottom = 0, t, b;
        if (sc.bar) {
            raven_draw_topbar(vm->ui, &m);
            raven_topbar_rows(&t, &b);
            if (t < top) top = t;
            if (b > bottom) bottom = b;
        }
        if (sc.novideo) {
            raven_draw_novideo(vm->ui, &m);
            raven_novideo_rows(&t, &b);
            if (t < top) top = t;
            if (b > bottom) bottom = b;
        }
        if (sc.menu) {
            vm_draw_screen(vm->ui, &m, sc.screen, sc.sel, sc.cur, &d, &t, &b);
            if (t < top) top = t;
            if (b > bottom) bottom = b;
        }
        if (top > bottom) top = bottom = 0;
        bb_top = (unsigned)top;
        bb_bottom = (unsigned)bottom;
        int back = front == 0 ? 1 : 0;
        while (__atomic_load_n(&v0_menu_reading, __ATOMIC_SEQ_CST) == vm->ovl[back]) usleep(500);
        raven_ovl_build(vm->ovl[back], px, bb_top, bb_bottom);

        pthread_mutex_lock(&vm->mu);
        vm->done = gen;
        if (vm->visible && vm->req == gen) {
            __atomic_store_n(&v0_menu, vm->ovl[back], __ATOMIC_SEQ_CST);
            front = back;
        }
    }
    return NULL;
}

/* Ask for a redraw when what is on screen changed (signal-only changes at most every 500 ms);
 * nothing left to show takes the overlay off VIDEO0 at once. */
static void vm_render(struct view_menu *vm)
{
    if (!vm->ready) return;
    struct vm_scene sc = vm_scene_now(vm);
    uint64_t now = vm_ms();
    if (!vm->dirty) {
        if (!memcmp(&sc, &vm->want, sizeof sc)) return;
        struct vm_scene a = sc, b = vm->want;
        a.level = b.level = a.dbm = b.dbm = 0;
        if (!memcmp(&a, &b, sizeof a) && now - vm->last_req_ms < VM_SIGNAL_MS) return;
    }
    vm->dirty = 0;
    vm->want = sc;
    vm->last_req_ms = now;
    pthread_mutex_lock(&vm->mu);
    vm->visible = sc.bar || sc.menu || sc.novideo;
    if (!vm->visible) {
        __atomic_store_n(&v0_menu, NULL, __ATOMIC_SEQ_CST);
    } else {
        vm->snap = vm->m;
        vm->snap_scene = sc;
        vm->snap_diag = vm->diag;
        vm->req++;
        pthread_cond_signal(&vm->cv);
    }
    pthread_mutex_unlock(&vm->mu);
}

static void vm_close_all(struct view_menu *vm)
{
    __atomic_store_n(&v0_menu, NULL, __ATOMIC_SEQ_CST);
    for (int i = 0; i < 2; i++) if (vm->key_fd[i] >= 0) close(vm->key_fd[i]);
    vm->key_fd[0] = vm->key_fd[1] = -1;
    vm->ready = 0;
}

#endif
