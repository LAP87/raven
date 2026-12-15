/* N3 analog recording bridge. SPDX-License-Identifier: AGPL-3.0-or-later */
#ifndef RAVEN_N3_UI_H
#define RAVEN_N3_UI_H

static void n3_ui_log(const char *fmt, ...)
{
    FILE *f = stderr;
    va_list ap;
    va_start(ap, fmt);
    fputs("[n3-ui] ", f);
    vfprintf(f, fmt, ap);
    fputc('\n', f);
    va_end(ap);
}

static void *n3_ui_sym(const char *name)
{
    void *p = dlsym(RTLD_DEFAULT, name);
    if (!p) {
        void *ew = dlopen("libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
        if (!ew) ew = dlopen("/system/lib64/libew_gls.so", RTLD_NOW | RTLD_NOLOAD);
        if (ew) p = dlsym(ew, name);
    }
    return p;
}

/* ---- recording bridge (DJI native DVR while analog is active) ------------ */

enum { N3_REC_IDLE = 1, N3_REC_STARTING, N3_REC_RECORDING, N3_REC_STOPPING };

static struct {
    int tried;
    void *(*get)(void);
    int (*start)(void *);
    int (*stop)(void *);
    int (*state)(void *);
} n3_rec;
static pthread_mutex_t n3_rec_mu = PTHREAD_MUTEX_INITIALIZER;
static int n3_rec_owned;
static int n3_rec_last_pub = -1;
static char n3_rec_cmd_path[160];
static char n3_rec_state_path[160];

static void n3_record_set_root(const char *root)
{
    if (!root || !*root) return;
    snprintf(n3_rec_cmd_path, sizeof n3_rec_cmd_path, "%s/record.cmd", root);
    snprintf(n3_rec_state_path, sizeof n3_rec_state_path, "%s/record.state", root);
}

static void n3_rec_publish_state(int rec, int rc, int force)
{
    if (!n3_rec_state_path[0]) return;
    if (!force && rec == n3_rec_last_pub) return;
    char tmp[176], line[48];
    snprintf(tmp, sizeof tmp, "%s.tmp", n3_rec_state_path);
    int len = snprintf(line, sizeof line, "rec=%d\nrc=%d\n", rec ? 1 : 0, rc);
    if (len <= 0 || len >= (int)sizeof line) return;
    int fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) return;
    ssize_t wr = write(fd, line, (size_t)len);
    if (close(fd) == 0 && wr == len && rename(tmp, n3_rec_state_path) == 0)
        n3_rec_last_pub = rec ? 1 : 0;
    else
        unlink(tmp);
}

static void n3_rec_resolve_locked(void)
{
    if (n3_rec.tried) return;
    n3_rec.tried = 1;
    *(void **)&n3_rec.get   = n3_ui_sym("_ZN13RecordManager11getInstanceEv");
    *(void **)&n3_rec.start = n3_ui_sym("_ZN13RecordManager11startRecordEv");
    *(void **)&n3_rec.stop  = n3_ui_sym("_ZN13RecordManager10stopRecordEv");
    *(void **)&n3_rec.state = n3_ui_sym("_ZN13RecordManager11getRecStateEv");
    n3_ui_log("record symbols: get=%p start=%p stop=%p state=%p",
              (void *)n3_rec.get, (void *)n3_rec.start,
              (void *)n3_rec.stop, (void *)n3_rec.state);
}

static void n3_rec_resolve(void)
{
    pthread_mutex_lock(&n3_rec_mu);
    n3_rec_resolve_locked();
    pthread_mutex_unlock(&n3_rec_mu);
}

static int n3_record_apply_locked(int want, int trigger)
{
    n3_rec_resolve_locked();
    if (!n3_rec.get || !n3_rec.start || !n3_rec.stop || !n3_rec.state) {
        n3_rec_publish_state(0, -ENOSYS, 1);
        return 0;
    }
    void *r = n3_rec.get();
    if (!r) { n3_rec_publish_state(0, -ENODEV, 1); return 0; }
    int s = n3_rec.state(r);
    if (s == N3_REC_STOPPING || s == N3_REC_STARTING) {
        n3_rec_publish_state(0, -EBUSY, 1);
        return 1;
    }
    if (s != N3_REC_IDLE && s != N3_REC_RECORDING) {
        n3_rec_publish_state(0, -EIO, 1);
        return 1;
    }
    int run = s == N3_REC_RECORDING;
    int target = want < 0 ? !run : !!want;
    if (target == run) {
        n3_rec_publish_state(run, 0, 1);
        return 1;
    }
    int rc = target ? n3_rec.start(r) : n3_rec.stop(r);
    n3_ui_log("record %s trigger=%d was=%d rc=%d", target ? "start" : "stop", trigger, s, rc);
    if (rc == 0) {
        n3_rec_owned = target ? 1 : 0;
        n3_rec_publish_state(n3_rec.state(r) == N3_REC_RECORDING, 0, 1);
    } else {
        n3_rec_publish_state(run, rc, 1);
    }
    return 1;
}

static int n3_record_toggle(int trigger, int long_press)
{
    if (!__atomic_load_n(&g_hidden_now, __ATOMIC_ACQUIRE)) return 0;
    if (long_press || trigger == 4 || trigger == 5) return 1; /* motor triggers / long press: ignore */
    pthread_mutex_lock(&n3_rec_mu);
    (void)n3_record_apply_locked(-1, trigger);
    pthread_mutex_unlock(&n3_rec_mu);
    return 1; /* Never forward a failed request to the invisible stock UI. */
}

static void n3_record_tick(void)
{
    static unsigned poll_div;
    int hidden = __atomic_load_n(&g_hidden_now, __ATOMIC_ACQUIRE);
    if (!hidden) {
        if (n3_rec_cmd_path[0]) unlink(n3_rec_cmd_path);
        pthread_mutex_lock(&n3_rec_mu);
        if (n3_rec_owned) {
            void *r = n3_rec.get();
            int rc = r ? n3_rec.stop(r) : -ENODEV;
            n3_ui_log("record stop on analog exit rc=%d", rc);
            n3_rec_owned = 0;
            n3_rec_publish_state(r && n3_rec.state(r) == N3_REC_RECORDING, rc, 1);
        } else if (n3_rec_last_pub < 0) {
            n3_rec_publish_state(0, 0, 0);
        }
        pthread_mutex_unlock(&n3_rec_mu);
        return;
    }

    if (n3_rec_cmd_path[0]) {
        int fd = open(n3_rec_cmd_path, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
        if (fd >= 0) {
            char cmd[32] = {0};
            ssize_t n = read(fd, cmd, sizeof cmd - 1);
            close(fd);
            unlink(n3_rec_cmd_path);
            if (n > 0) {
                int want = n == 6 && !memcmp(cmd, "start\n", 6) ? 1 :
                           n == 5 && !memcmp(cmd, "stop\n", 5) ? 0 :
                           n == 7 && !memcmp(cmd, "toggle\n", 7) ? -1 : -2;
                pthread_mutex_lock(&n3_rec_mu);
                if (want != -2) (void)n3_record_apply_locked(want, 10);
                else n3_ui_log("invalid record command");
                pthread_mutex_unlock(&n3_rec_mu);
            }
        }
    }

    if (++poll_div >= 10u) {
        poll_div = 0;
        pthread_mutex_lock(&n3_rec_mu);
        n3_rec_resolve_locked();
        if (n3_rec.get && n3_rec.state) {
            void *r = n3_rec.get();
            if (r) {
                int s = n3_rec.state(r);
                int run = s == N3_REC_RECORDING;
                if (s == N3_REC_IDLE) n3_rec_owned = 0;
                n3_rec_publish_state(run, 0, 0);
            }
        }
        pthread_mutex_unlock(&n3_rec_mu);
    }
}

__attribute__((visibility("default")))
void _ZN11GlassCoolie27handleRecordCaptureKeyEventEbh(void *self, _Bool long_press, unsigned char trigger)
{
    static void (*real)(void *, _Bool, unsigned char);
    if (!real) real = (void (*)(void *, _Bool, unsigned char))
        dlsym(RTLD_NEXT, "_ZN11GlassCoolie27handleRecordCaptureKeyEventEbh");
    if (n3_record_toggle((int)trigger, (int)long_press)) return;
    if (real) real(self, long_press, trigger);
}

__attribute__((visibility("default")))
void DuQuickBarRecordCaptureItem_onTap(void *self, void *sender)
{
    static void (*real)(void *, void *);
    if (!real) real = (void (*)(void *, void *))
        dlsym(RTLD_NEXT, "DuQuickBarRecordCaptureItem_onTap");
    if (n3_record_toggle(0, 0)) return;
    if (real) real(self, sender);
}

#endif
