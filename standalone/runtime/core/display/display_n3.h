/* N3 alpha-zero subset of core.display. No Embedded Wizard objects, callbacks,
 * code patches or loader services. SPDX-License-Identifier: AGPL-3.0-or-later */
static char g_hide[128], g_hidden[128], g_ready[128];
static void *g_gui_handle;
static int g_gui_plane = -1;
static push_frame_fn g_push;

/* Use the first successful GUI push from the UI, as core.display does. Never
 * take the viewer's VIDEO0 or the secondary GRAPH1 plane for the main GUI. */
__attribute__((visibility("default")))
int duss_hal_display_push_frame(void *handle, int plane, void *frame)
{
    push_frame_fn push = __atomic_load_n(&g_push, __ATOMIC_ACQUIRE);
    if (!push) {
        push = (push_frame_fn)dlsym(RTLD_NEXT, "duss_hal_display_push_frame");
        if (!push) return -ENOSYS;
        __atomic_store_n(&g_push, push, __ATOMIC_RELEASE);
    }
    int rc = push(handle, plane, frame);
    if (!rc && handle && plane >= 0 && plane < 8 && plane != 4 && plane != 6 && ui_active()) {
        int expected = -1;
        if (__atomic_compare_exchange_n(&g_gui_plane, &expected, plane, 0, __ATOMIC_RELAXED, __ATOMIC_RELAXED))
            __atomic_store_n(&g_gui_handle, handle, __ATOMIC_RELEASE);
    }
    return rc;
}

static int publish(const char *path, const char *line)
{
    char tmp[160];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return 0;
    size_t n = strlen(line);
    int ok = write(fd, line, n) == (ssize_t)n;
    if (close(fd) == 0 && ok && !rename(tmp, path)) return 1;
    unlink(tmp);
    return 0;
}

/* Keep the inode stable across opens. Only an exclusive lock plus a complete
 * alpha-zero request counts. Stale contents alone never hide the UI. */
static int lease_pid(void)
{
    int fd = open(g_hide, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0) return 0;
    int pid = 0;
    if (flock(fd, LOCK_SH | LOCK_NB) < 0 && errno == EWOULDBLOCK) {
        char line[65] = {0};
        if (pread(fd, line, 64, 0) == 64 && line[63] == '\n') {
            char *end;
            long v = strtol(line, &end, 10);
            if (v > 1 && v <= INT32_MAX && !strncmp(end, " alpha=0 keys=", 14)) pid = (int)v;
        }
    }
    close(fd);
    return pid;
}

/* Single worker owns the applied lease. Keep input filtered until stock
 * blending has actually returned, including during a failed restore. */
static int n3_update(void *handle, int plane, blending_set_fn blend)
{
    static int applied;
    int pid = lease_pid();
    if (pid != applied) {
        gui_blend_t b = { .enable = 1, .glb_alpha_en = !!pid,
                          .glb_alpha_val = pid ? 0u : 255u, .order = 2 };
        if (pid) __atomic_store_n(&g_hidden_now, 1, __ATOMIC_RELEASE);
        int rc = blend(handle, (signed char)plane, &b);
        if (rc) {
            __atomic_store_n(&g_hidden_now, !!applied, __ATOMIC_RELEASE);
            return applied ? 0 : rc;
        }
        applied = pid;
        unlink(g_hidden);
        if (!pid) __atomic_store_n(&g_hidden_now, 0, __ATOMIC_RELEASE);
    }
    if (pid && access(g_hidden, F_OK)) publish(g_hidden, "alpha=0\n");
    return 0;
}

static void *n3_worker(void *unused)
{
    (void)unused;
    void *handle;
    while (!(handle = __atomic_load_n(&g_gui_handle, __ATOMIC_ACQUIRE))) usleep(20000);
    int plane = __atomic_load_n(&g_gui_plane, __ATOMIC_RELAXED);
    blending_set_fn blend = (blending_set_fn)dlsym(RTLD_DEFAULT, "duss_hal_display_plane_blending_set");
    if (!blend) { fprintf(stderr, "core.display: missing blending_set\n"); return NULL; }
    char line[32];
    snprintf(line, sizeof line, "%d\n", (int)getpid());
    unlink(g_hidden);
    n3_rec_resolve();
    if (!publish(g_ready, line)) return NULL;
    fprintf(stderr, "core.display: GUI plane %d ready\n", plane);
    int rc;
    do {
        usleep(20000);
        n3_record_tick();
        rc = n3_update(handle, plane, blend);
    } while (!rc);
    fprintf(stderr, "core.display: hide failed (%d)\n", rc);
    unlink(g_ready);
    return NULL;
}

__attribute__((constructor)) static void n3_init(void)
{
    char comm[32] = {0};
    int fd = open("/proc/self/comm", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return;
    ssize_t n = read(fd, comm, sizeof comm - 1);
    close(fd);
    if (n <= 0 || strcmp(comm, "dji_glasses\n")) return;
    const char *root = getenv("TG_RUN_ROOT");
    if (!root || strcmp(root, TG_PATH_RUN)) return;
    snprintf(g_hide, sizeof g_hide, "%s/%s", root, TG_FILE_GUI_HIDE);
    snprintf(g_hidden, sizeof g_hidden, "%s/%s", root, TG_FILE_GUI_HIDDEN);
    snprintf(g_ready, sizeof g_ready, "%s/%s", root, TG_FILE_N3_READY);
    n3_record_set_root(root);
    __atomic_store_n(&g_owner, getpid(), __ATOMIC_RELEASE);
    pthread_t thread;
    if (pthread_create(&thread, NULL, n3_worker, NULL) == 0) pthread_detach(thread);
    else __atomic_store_n(&g_owner, 0, __ATOMIC_RELEASE);
}
