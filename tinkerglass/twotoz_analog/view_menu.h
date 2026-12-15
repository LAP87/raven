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

#define VM_LEASE_KEYS(keys) v0_lease_keys(keys)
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
    for (int n = 0; n < 16; n++) {
        char p[64], got[64] = "";
        snprintf(p, sizeof p, "%s/event%d", TG_PATH_INPUT_DIR, n);
        int fd = open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);   /* no grab: DJI's UI shares them */
        if (fd < 0) continue;
        if (ioctl(fd, EVIOCGNAME(sizeof got - 1), got) > 0 && !strcmp(got, name)) return fd;
        close(fd);
    }
    char p[64];
    snprintf(p, sizeof p, "%s/%s", TG_PATH_INPUT_DIR, fallback);
    return open(p, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
}

static int vm_keys_open(struct view_menu *vm)
{
    vm->key_fd[0] = vm_open_input("gpio_keys", TG_KEY_OK_DEV);
    vm->key_fd[1] = vm_open_input("omc_keys", TG_KEY_UP_DEV);
    return vm->key_fd[0] >= 0 && vm->key_fd[1] >= 0 ? 0 : -1;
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
    snprintf(vm->busy_path, sizeof vm->busy_path, "%s/%s", root && *root ? root : TG_PATH_RUN, TG_FILE_UI_BUSY);
    if (access(RK_ANALOG_IPC "/no_menu", F_OK) == 0) { vm_log("off (no_menu)"); return; }
    vm->ui = vm_canvas_open();
    vm->ovl[0] = calloc(1, sizeof *vm->ovl[0]);
    vm->ovl[1] = calloc(1, sizeof *vm->ovl[1]);
    if (!vm->ui || !vm->ovl[0] || !vm->ovl[1]) {
        vm_log("unavailable (fonts or memory)");
        return;
    }
    if (vm_keys_open(vm) < 0) {
#ifdef RK_N3
        /* Keep the channel bar and NO VIDEO message even with no joystick.
         * Discard partial input so an incomplete set cannot open a stuck menu. */
        for (int i = 0; i < 2; i++) {
            if (vm->key_fd[i] >= 0) close(vm->key_fd[i]);
            vm->key_fd[i] = -1;
        }
        vm_log("display only (button devices unavailable)");
#else
        vm_log("unavailable (buttons)");
        return;
#endif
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
    if (vm->ready && vm->key_fd[0] >= 0 && vm->key_fd[1] >= 0)
        v0_lease_keys(vm->open ? VM_KEYS_OPEN : VM_KEYS_CLOSED);
}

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
}

/* Read the buttons; video_up: a picture (or the waiting card) is on VIDEO0, the menu may open. */
static void vm_poll_keys(struct view_menu *vm, int video_up)
{
    if (!vm->ready) return;
    /* No core.display updates ui_busy in standalone mode. video_up there
     * requires a current, affirmative report that the stock UI is stopped. */
    int busy = V0.standalone ? !video_up : vm_busy(vm);
    if (V0.standalone && busy && vm->open) vm_close(vm);
    uint64_t now = vm_ms();
    for (int i = 0; i < 2; i++) {
        if (vm->key_fd[i] < 0) continue;
        struct input_event ev[16];
        ssize_t r;
        while ((r = read(vm->key_fd[i], ev, sizeof ev)) > 0) {
            for (size_t j = 0; j < (size_t)r / sizeof ev[0]; j++) {
                if (ev[j].type != EV_KEY || ev[j].value == 0) continue;
                enum vm_key k = vm_map(i, ev[j].code);
                if (k == VM_NONE) continue;
                /* DJI's own menu has the buttons while it is busy */
                if (busy) continue;
                if (!vm->open && (!video_up || ev[j].value != 1)) continue;   /* open on a press, not a repeat */
                vm->last_key_ms = now;
                vm_key(vm, k);
            }
        }
    }
    vm_tick(vm, now);
    if (!vm->osd_seen && now - vm->last_refresh_ms >= VM_REFRESH_MS) {
        vm->last_refresh_ms = now;
        int locked = vm->m.locked;
        vm_load_status(vm);
        if (locked != vm->m.locked) vm_lock_changed(vm, now);
    }
}

/* OSD visibility under OSD Mode (Classic | Rapid | Auto | Off). */
static int vm_topbar_visible(const struct view_menu *vm)
{
    if (vm->m.topbar == RAVEN_TOPBAR_OFF) return 0;
    if (vm->m.topbar == RAVEN_TOPBAR_CLASSIC || vm->m.topbar == RAVEN_TOPBAR_RAPID || !vm->ready) return 1;
    return vm->open || !vm->m.locked || vm->auto_poor || vm_ms() < vm->show_until;
}

/* The daemon's OSD state (NULL: none yet): tuned channel, signal quality, and QuadFusion weights. */
static void vm_osd(struct view_menu *vm, const struct rk_osd_state *st)
{
    if (!st) return;
    uint64_t now = vm_ms();
    vm->osd_seen = 1;
    int locked = (st->flags & RK_OSD_LOCK) != 0;
    int chan_changed = (st->freq_mhz && (int)st->freq_mhz != vm->m.freq);
    if (st->freq_mhz) vm->m.freq = (int)st->freq_mhz;
    int b = rk_band_index(st->band[0]);
    if (b >= 0 && st->band[1] >= '1' && st->band[1] <= '8') {
        int ch = st->band[1] - '1';
        if (b != vm->m.band || ch != vm->m.ch) chan_changed = 1;
        vm->m.band = b;
        vm->m.ch = ch;
    }
    if (chan_changed) vm->show_until = now + VM_AUTO_SHOW_MS;
    vm->m.dbm = st->dbm;
    vm->m.signal_pct = locked ? (st->signal_pct <= 100u ? (int)st->signal_pct : 100) : 0;
    vm->m.fusion_lanes = (st->fusion_lanes == 2u) ? 2 : 4;
    for (int i = 0; i < 4; i++) {
        int raw_q8 = (int)st->fusion_weights[i] << 8;
        if (!vm->fusion_smooth_init) vm->fusion_w_q8[i] = raw_q8;
        else vm->fusion_w_q8[i] += ((raw_q8 - vm->fusion_w_q8[i]) * 3) / 8;
        int v = (vm->fusion_w_q8[i] + 128) >> 8;
        if (v < 0) v = 0;
        if (v > 255) v = 255;
        vm->m.fusion_w[i] = v;
    }
    vm->fusion_smooth_init = 1;
    vm->m.std = !locked ? RAVEN_STD_NONE : st->std == 2 ? RAVEN_STD_PAL : st->std == 1 ? RAVEN_STD_NTSC : RAVEN_STD_NONE;
    if (locked != vm->m.locked) {
        vm->m.locked = locked;
        vm_lock_changed(vm, now);
    }
    vm_auto_update(vm, now);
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
    sc.novideo = (vm->m.topbar != RAVEN_TOPBAR_OFF) && !vm->m.locked && vm_ms() - vm->nolock_since >= VM_NOVIDEO_MS;
    if (!sc.bar && !sc.menu && !sc.novideo) return sc;
    sc.osd_mode = sc.bar ? vm->m.topbar : 0;
    sc.sel = vm->sel;
    if (sc.menu) {
        sc.screen = vm->screen;
        sc.cur = vm_cur(vm);
        sc.scan_seq = vm->scan_seq;
    }
    sc.band = vm->m.band;
    sc.ch = vm->m.ch;
    sc.freq = vm->m.freq;
    if (sc.bar && sc.osd_mode == RAVEN_TOPBAR_RAPID) {
        int raw_bar[4];
        raven_rapid_bar_lengths(vm->m.fusion_w, vm->m.fusion_lanes, vm->m.signal_pct,
                                RAVEN_RAPID_BAR_MAX_W, raw_bar, NULL);
        /* Quantize to 4-px steps so 1-px RF jitter doesn't trigger full overlay rebuilds */
        for (int i = 0; i < 4; i++) sc.fusion_bar[i] = raw_bar[i] & ~3;
    }
    if (sc.menu || sc.novideo || (sc.bar && sc.osd_mode != RAVEN_TOPBAR_RAPID)) {
        sc.locked = vm->m.locked;
        sc.std = vm->m.std;
    }
    if (sc.menu || (sc.bar && sc.osd_mode != RAVEN_TOPBAR_RAPID)) {
        sc.level = raven_signal_level(vm->m.dbm);
        sc.dbm = vm->m.dbm;
    }
    if (sc.bar && sc.osd_mode != RAVEN_TOPBAR_RAPID) {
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
    int front = -1, prev_rapid_only = 0;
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
        if (prev_rapid_only) {
            /* Clear only the two Rapid OSD X-spans (top-left pill + top-center bars) */
            for (unsigned y = bb_top; y < bb_bottom; y++) {
                uint32_t *row = px + (size_t)y * TG_UI_W;
                memset(row + 24, 0, 320u * 4u);
                memset(row + 800, 0, 320u * 4u);
            }
        } else {
            for (unsigned y = bb_top; y < bb_bottom; y++) memset(px + (size_t)y * TG_UI_W, 0, TG_UI_W * 4u);
        }
        prev_rapid_only = sc.bar && !sc.menu && !sc.novideo && sc.osd_mode == RAVEN_TOPBAR_RAPID;
        int top = TG_UI_H, bottom = 0, t, b;
        if (sc.bar) {
            if (sc.osd_mode == RAVEN_TOPBAR_RAPID) {
                raven_draw_rapid_osd(vm->ui, &m);
                raven_rapid_osd_rows(&t, &b);
            } else {
                raven_draw_topbar(vm->ui, &m);
                raven_topbar_rows(&t, &b);
            }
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
        if (sc.osd_mode == RAVEN_TOPBAR_RAPID && vm->want.osd_mode == RAVEN_TOPBAR_RAPID) {
            a.signal_pct = b.signal_pct = 0;
            memset(a.fusion_bar, 0, sizeof a.fusion_bar);
            memset(b.fusion_bar, 0, sizeof b.fusion_bar);
            if (!memcmp(&a, &b, sizeof a) && now - vm->last_req_ms < VM_RAPID_MS) return;
        } else {
            a.level = b.level = a.dbm = b.dbm = 0;
            if (!memcmp(&a, &b, sizeof a) && now - vm->last_req_ms < VM_SIGNAL_MS) return;
        }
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
