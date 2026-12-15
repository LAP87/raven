"""Run the N3 lease, key filter and FIFO selection against host fakes with zig cc."""
from pathlib import Path
import subprocess, sys, tempfile
cc = ["cc"] if sys.platform == "darwin" else [sys.executable, "-m", "ziglang", "cc"]
root = Path(__file__).resolve().parents[2]
display = root/'standalone/runtime/core/display'
viewer = root/'tinkerglass/twotoz_analog'

def part(file, start, stop):
    text = file.read_text(encoding='utf8')
    a = text.index(start)
    return text[a:text.index(stop, a)]

source = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include "tg_contract_n3.h"
#include "keyfilter.h"
#define PROP_VALUE_MAX 92
#define F_OK 0
#define LOCK_EX 1
#define LOCK_SH 2
#define LOCK_NB 4
#define O_CLOEXEC 0
#define O_NOFOLLOW 0
#define O_RDONLY 0
#define O_RDWR 2
#define O_CREAT 4
#define unlink mock_unlink
#define getpid() 123
#define getenv(k) (!strcmp(k,"RK_GUI_ALPHA") ? "0" : TG_PATH_RUN)
#define __system_property_get(k,v) (strcpy(v,"0"), 1)
static struct {int active,lease,lease_fd; char lease_keys[40];} V0={1,-1,-1,""};
static int v0_fail(const char *s,int rc){(void)s;return -rc;}
static const char *g_hide=TG_PATH_RUN "/" TG_FILE_GUI_HIDE, *g_hidden=TG_PATH_RUN "/" TG_FILE_GUI_HIDDEN;
static int ready, locked, g_hidden_now, alpha=255, fail, wrong_ack;
static char line[64], ack[16];
static int access(const char *p,int unused){
    (void)unused;
    if (!strcmp(p,g_hidden) && *ack) return 0;
    if (!strcmp(p,TG_PATH_RUN "/" TG_FILE_N3_READY) && ready) return 0;
    errno=ENOENT; return -1;
}
static int open(const char *p,int flags,...){
    if (!strcmp(p,g_hide)) return flags & O_RDWR ? 3 : 4;
    assert(!strcmp(p,g_hidden));return *ack ? 5 : -1;
}
static int close(int fd){if(fd==3)locked=0;return 0;}
static int flock(int fd,int mode){
    if(fd==3 && mode==(LOCK_EX|LOCK_NB)){locked=1;return 0;}
    assert(fd==4 && mode==(LOCK_SH|LOCK_NB)); errno=EWOULDBLOCK;return locked?-1:0;
}
static int ftruncate(int fd,int n){assert(fd==3 && !n);memset(line,0,64);return 0;}
static int unlink(const char *p){assert(!strcmp(p,g_hidden));*ack=0;return 0;}
static int publish(const char *p,const char *s){assert(!strcmp(p,g_hidden) && !alpha && g_hidden_now);strcpy(ack,wrong_ack?"alpha=1\n":s);return 1;}
static int read(int fd,char *p,size_t n){assert(fd==5 && n>strlen(ack));strcpy(p,ack);return (int)strlen(ack);}
static int pwrite(int fd,char *p,size_t n,int off){assert(fd==3 && locked && n==64 && !off);memcpy(line,p,n);return 64;}
static int pread(int fd,char *p,size_t n,int off){assert(fd==4 && n==64 && !off);memcpy(p,line,n);return 64;}
''' + part(display/'display.c','typedef struct __attribute__((packed)) {','\n#ifdef RAVEN_N3_DISPLAY\n#include "display_n3_ui.h"') + part(display/'display_n3.h','static int lease_pid(', 'static void *n3_worker(') + r'''
static int blend(void *handle,signed char plane,void *cfg){
    gui_blend_t *b=cfg;
    assert(!handle && plane==5 && b->order==2 && b->enable);
    if(fail) return -1;
    alpha=b->glb_alpha_val;
    assert(b->glb_alpha_en==!alpha);return 0;
}
static void usleep(unsigned n){assert(n==20000);n3_update(NULL,5,blend);}
''' + part(viewer/'video0_plane.h','#ifdef RK_PROFILE_N3_0900\n/* One fixed-size write', 'static int v0_load_hal(') + part(display/'display.c','static const unsigned g_kf_codes[]','static int is_evdev(') + r'''
typedef uint64_t u64;
static int called, priority, denied;
static int sc6(int nr, int tid, int policy, u64 sp, int a,int b,int c){
    assert(nr==119 && !tid && policy==1 && !a && !b && !c);called++;priority=*(int *)sp;return denied;
}
''' + part(root/'device/rk_analogd.c','#define SYS_sched_setscheduler','\n#endif\nstatic void nap_us(') + r'''
int main(void){
    assert(v0_lease_take()==0 && V0.lease_fd<0 && !locked); v0_lease_give();
    ready=1; strcpy(ack,"alpha=0\n"); fail=1;
    assert(v0_lease_take()==-ETIMEDOUT && !locked && !*ack && !g_hidden_now);
    fail=0;wrong_ack=1;assert(v0_lease_take()==-ETIMEDOUT && !locked);usleep(20000);
    wrong_ack=0;assert(v0_lease_keys("28")==0);assert(v0_lease_take()==0);
    assert(!memcmp(line,"123 alpha=0 keys=28 ",20) && !alpha && locked && g_hidden_now);
    assert(!v0_lease_keys("28,158,108,103,105,106") && lease_pid()==123);
    kf_state k={0}; const unsigned *keys=g_kf_codes;
    for(int i=0;i<6;i++){
        struct input_event ev[]={{EV_KEY,keys[i],1},{EV_KEY,keys[i],2},{EV_KEY,keys[i],0},{EV_KEY,99,1},{0,0,0}};
        assert(kf_filter(&k,ev,5,keys,6,keys,6)==2 && ev[0].code==99 && !ev[1].type);
    }
    struct input_event press={EV_KEY,TG_KEY_OK_CODE,1};
    assert(kf_filter(&k,&press,1,keys,0,keys,6)==1);press.value=0;
    assert(kf_filter(&k,&press,1,keys,6,keys,6)==1);
    v0_lease_give();fail=1;usleep(20000);assert(g_hidden_now);
    fail=0;usleep(20000);assert(!locked && !g_hidden_now && alpha==255 && !*ack && !lease_pid());
    rt_self(1);assert(priority==2);rt_self(0);assert(priority==1 && g_rt_ok==2);
    g_rt_prio=10;denied=1;rt_self(1);assert(priority==10 && g_rt_ok==2);
    g_rt_prio=0;rt_self(1);assert(called==3);
    puts("PASS direct mode, stale/wrong ack, failed blend, lock, key filtering, restore retry and FIFO priorities");
}
'''
with tempfile.TemporaryDirectory() as tmp:
    tmp = Path(tmp)
    (tmp/'linux').mkdir()
    (tmp/'linux/input.h').write_text('#define KEY_MAX 767\n#define EV_KEY 1\nstruct input_event {unsigned type, code; int value;};\n')
    (tmp/'check.c').write_text(source,encoding='utf8')
    exe = tmp/'check.exe'
    subprocess.run([*cc,'-DRK_PROFILE_N3_0900=1','-O2','-UNDEBUG','-Wall','-Wextra','-Werror',
                    '-I',tmp,'-I',display,'-I',root/'standalone/runtime/sdk',tmp/'check.c','-o',exe],check=True)
    subprocess.run([exe],check=True)

    # Exercise the production CPU renderer with the actual font atlases, without ui.c or a HAL.
    ui = root/'standalone/runtime/lib/ui'
    (tmp/'render.c').write_text(r'''
#include <assert.h>
#include <stdio.h>
#include "ui_internal.h"
#include "raven_ui.h"
static uint32_t pixels[TG_UI_W * TG_UI_H];
uint32_t *tg_ui_pixels(tg_ui *ui) { return ui->px; }
void ui_log(tg_ui *ui, char level, const char *fmt, ...) {
    (void)ui; (void)level; (void)fmt; assert(0);
}
static int top, bottom, labels, values, decoders, label_y, label_end;
static const char *expected;
static int checked_text(tg_ui *ui, int font, int x, int y, const char *s, uint32_t colour) {
    int w=tg_ui_text_width(ui,font,s), h=tg_ui_line_height(ui,font);
    assert(x>=0 && x+w<=TG_UI_W && y>=top && y+h<=bottom);
    if (!strcmp(s,"4-Chain") || !strcmp(s,"Decoder")) {
        label_y=y+h/2; label_end=x+w; labels++;
    } else if (!strcmp(s,expected) && y+h/2==label_y) {
        assert(x>label_end && w>0);
        if (strstr(s,"QuadFusion")) decoders++; else values++;
    }
    return tg_ui_text(ui,font,x,y,s,colour);
}
#define tg_ui_text checked_text
#include "raven_ui.c"
int main(int argc, char **argv) {
    tg_ui ui={.px=pixels}; raven_model model={0};
    assert(argc==3 && !ui_fonts_load(&ui,argv[1]) && !raven_logo_load(argv[2]));
    raven_menu_rows(&top,&bottom);
    assert(top>=0 && bottom<=TG_UI_H && bottom>=MENU_Y+MENU_H);
    assert(RAVEN_ROW_RECORD==RAVEN_ROW_TOPBAR+1 && RAVEN_ROW_COUNT==8);
    for (int on=0;on<=1;on++) {
        model.rec=on; expected=on?"REC":"Off";
        raven_clear(&ui);
        raven_draw_menu(&ui,&model,RAVEN_ROW_RECORD);
        int ry=MENU_Y+132+RAVEN_ROW_RECORD*ROW_H+ROW_H/2;
        assert(pixels[ry*TG_UI_W+MENU_X+18]==RV_RED);
    }
    raven_receiver_rows(&top,&bottom);
    assert(top>=0 && bottom<=TG_UI_H && bottom>=MENU_Y+RX_H && bottom>=MENU_Y+DIAG_H);
    assert(RAVEN_RX_QUAD4==RAVEN_RX_GAIN+1 && RAVEN_RX_COUNT==8);
    for (int on=0;on<=1;on++) {
        model.quad4=on; expected=on?"On":"Off";
        raven_clear(&ui);
        raven_draw_receiver(&ui,&model,RAVEN_RX_QUAD4);
        assert(label_y==MENU_Y+132+RAVEN_RX_QUAD4*ROW_H+ROW_H/2);
        assert(values==on+1 && labels==values);
        assert(pixels[label_y*TG_UI_W+MENU_X+18]==RV_RED);
    }
    for (int n=0;n<=4;n+=2) {
        raven_diag diag={.valid=1,.demod="QuadFusion",.rx_chains=n};
        expected=n==4?"QuadFusion (4ch)":n?"QuadFusion (2ch)":"QuadFusion";
        raven_clear(&ui); raven_draw_diag(&ui,&model,&diag);
        assert(decoders==n/2+1 && labels==values+decoders);
    }
    ui_fonts_free(&ui);
    printf("PASS main menu Record (Off/REC) + receiver card [%d,%d) on %dx%d, selected 4-Chain On/Off and decoder 2ch/4ch/unknown\n",
           top,bottom,TG_UI_W,TG_UI_H);
}
''',encoding='utf8')
    exe=tmp/'render.exe'
    subprocess.run([*cc,'-DRK_PROFILE_N3_0900=1','-O2','-UNDEBUG','-Wall','-Wextra','-Werror',
                    '-I',ui,'-I',viewer/'ui','-I',root/'standalone/runtime/sdk',tmp/'render.c',ui/'draw.c',
                    '-o',exe],check=True)
    subprocess.run([exe,ui/'font',viewer/'assets/raven_logo.rgba'],check=True)
