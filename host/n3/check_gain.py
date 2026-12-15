"""Compile the daemon and menu logic with host fakes. Never open device files."""
from pathlib import Path
import subprocess
import sys
import tempfile

cc = ["cc"] if sys.platform == "darwin" else [sys.executable, "-m", "ziglang", "cc"]
root = Path(__file__).resolve().parents[2]
mod = root / 'tinkerglass/twotoz_analog'
daemon = (root / 'device/rk_analogd.c').read_text(encoding='utf8')
menu = (mod / 'raven_menu.h').read_text(encoding='utf8')
viewer = (mod / 'analog_view.c').read_text(encoding='utf8')


def part(text, start, stop):
    a = text.index(start)
    return text[a:text.index(stop, a)]


source = r'''
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "analog_conf.h"
#include "ui/raven_ui.h"
#include "rk_demod_mode.h"
#include "rk_n3_4chain.h"
#define RK_PROFILE_N3_0900 1
typedef uint32_t u32;
typedef uint8_t u8;
#define ldi(p) (*(p))
#define sti(p,v) (*(p)=(v))
#define ld_acq(p) (*(p))
''' + part(daemon, '#define SAMPLE_RATE ', 'static fm_cvbs_demod_t') + part(daemon, '#define GAIN_NONE ', 'static const u32 g_gain_addr') + r'''
static u32 g_gain_state = GAIN_STATE_N3, g_gain_fast;
static int g_gain_mode = 1, g_gain_fixed, g_gain_ok, g_gain_want;
''' + part(daemon, 'static struct {\n    u32 ms[GAIN_BINS]', 'static u32 g_gain_level_cdb') + part(daemon, 'static int gain_clamp(', '/* Main thread, idle (no stream)') + part(daemon, 'static int gain_initial(', 'static int cap_send_stream_request(') + r'''
static void check_gain(void) {
    assert(GAIN_CLIP_CODE == 169 && GAIN_FAST == SAMPLE_RATE/1000);
    for (int swing=4; swing<=7; ++swing) {
        gain_reset_loop();
        for (int i=0; i<120; ++i) {
            int level=56 + ((i&1) ? swing : -swing);
            assert(gain_frame((level*1000+188)/376, GAIN_LOOK, 0)==0);
        }
    }
    /* Seed the stored peak to exercise the exact downward threshold without clipping. */
    gain_reset_loop();
    G.ms[64-GAIN_BIN0]=4800;
    assert(gain_frame(145, GAIN_LOOK, 0)==-8);
    gain_reset_loop();
    assert(gain_frame(90, GAIN_LOOK, 11)==11); /* capped at +20, only 9 dB up */
    gain_reset_loop();
    assert(gain_frame(90, GAIN_LOOK, 10)==20);
    gain_reset_loop();
    assert(gain_frame(117, GAIN_LOOK, 0)==0);  /* 44 dB */
    gain_reset_loop();
    assert(gain_frame(114, GAIN_LOOK, -15)==-2); /* 43 dB */
    assert(G.slow_settle == SAMPLE_RATE*5/2);
    for (int i=0; i<100; ++i) assert(gain_frame(80, GAIN_LOOK, -2)==-2);
    assert(!G.slow_settle && G.seen==0);
    assert(gain_frame(80, GAIN_FAST, -2)==-2 && G.seen==GAIN_FAST);
    /* Wait for the old peak to decay, then a weak signal can raise gain again. */
    int next=-2;
    for (int i=0; i<100 && next==-2; ++i) next=gain_frame(80, GAIN_LOOK, -2);
    assert(next==20);
    gain_reset_loop();
    assert(gain_frame(114, GAIN_LOOK, 0)==13);
    assert(gain_frame(169, GAIN_FAST-1, 13)==13);
    assert(gain_frame(169, 1, 13)==4);  /* clip overrides slow cooldown */
    assert(G.settle == SAMPLE_RATE/2 && !G.slow_settle && g_gain_fast==1);
    for (int i=0; i<20; ++i) assert(gain_frame(171, GAIN_LOOK, 4)==4);
    assert(gain_frame(171, GAIN_FAST, 4)==-5 && g_gain_fast==2);
    gain_reset_loop();
    assert(gain_frame(168, GAIN_LOOK, 0)==0);
    assert(gain_frame(169, GAIN_FAST, 0)==-9);
    gain_reset_loop();
    assert(gain_frame(171, GAIN_FAST, -35)==-40);
    g_gain_state=1;
    gain_reset_loop();
    assert(gain_frame(160, GAIN_LOOK, 0)==-4 && G.settle==SAMPLE_RATE/8);
    gain_reset_loop();
    assert(gain_frame(169, GAIN_FAST, 0)==-9 && G.settle==SAMPLE_RATE/64);
    g_gain_state=0;
    puts("PASS N3 hysteresis, 2.5 s cooldown, clip override, 0.5 s fast settle and G3 timing");
}
''' + part(daemon, '#define CMD_R32 ', '#define RK_CFG_BYTES') + r'''
#define MODE_ANALOG 1
static struct { u32 freq_mhz, nf, lock_ms, mode; } S;
static int g_search_held, g_search_hold_cap, g_search_hold_cfg=1, g_dc_slow_cfg=1;
static u32 g_gateb_cfg=1, g_bw_cur, g_stream_reject, g_quad_retries, g_band4_expanded=1;
static int gain, reason, stale_bw;
static char events[128];
static void event(char c) { size_t i=strlen(events); assert(i+1<sizeof events); events[i]=c; events[i+1]=0; }
static int pause_video(void) { events[0]=0; return 0; }
static int s2_ensure(void) { return 0; }
static int gain_check(void) { return 1; }
static u32 hook_caps(void) { return RK_FM_CAP_SEARCH_HOLD; }
static void cap_log(const char *msg, int why) { assert(strstr(msg,"retry")); reason=why; }
static void out_str(const char *msg) { fprintf(stderr,"%s",msg); assert(0); }
static void reset_video(void) { event('V'); }
static int gain_write_idle(int db) { gain=db; event('G'); return 0; }
static int s2_cmd(u32 cmd, u32 arg, u32 a1, u32 a2, u32 a3, const void *data, u32 len,
                  struct odji_rsp *rsp, void *rb, u32 size, u32 timeout) {
    rsp->status=0; rsp->len=size;
    switch(cmd) {
    case CMD_R32:
        assert(!g_gain_state);
        if (arg==N3_RX_BASE) {
            assert(a1==14 && size==56);
            u32 *words=rb;
            words[1]=N3_RX_GROUPS;
            for (int i=0;i<5;i++) words[n3_rx_index[i]]=n3_rx_quad[i];
        } else {
            assert(a1==1 && size==4 && g_search_held);
            *(u32 *)rb=1;
        }
        break;
    case CMD_SET_BW:
        assert(arg==4 && size==4);
        *(u32 *)rb=(stale_bw && strchr(events,'T') ? 5u : arg)<<16 | 0x402;
        event('B'); break;
    case CMD_TUNE_5G: event('T'); break;
    case CMD_GATEB: assert(arg==1); event('A'); break;
    case CMD_SEARCH_HOLD: event(arg?'H':'R'); break;
    case CMD_DC_CAL: event('D'); break;
    default: assert(0);
    }
    return 0;
}
''' + part(daemon, 'static u32 mhz_to_nf(', 'static s32 rms_to_dbm(') + part(daemon, '/* N3 0900 receive tables.', 'static void render_canvas(void);') + r'''
static void check_tune(void) {
    assert(tune_to(5917)==0 && !strcmp(events,"BHTBADGRHV"));
    assert(gain==20 && g_gain_want==20 && g_search_held);
    g_gain_mode=2; g_gain_fixed=-10;
    g_stream_reject=0xe0540b12u; g_quad_retries=2;
    assert(quad_retry_tune()==0 && !strcmp(events,"BHTBADGRHV"));
    assert(reason==11 && gain==-10 && g_quad_retries==2);
    events[0]=0; g_stream_reject=0xe0520b12u;
    assert(quad_retry_tune()==0 && !events[0]);
    g_quad_retries=3;
    assert(quad_retry_tune()==0 && !strcmp(events,"BHTBADGRHV"));
    stale_bw=1; g_stream_reject=0xe0440b12u;
    assert(quad_retry_tune()!=0 && !strcmp(events,"BHTB"));
    assert(S.freq_mhz==5917 && g_quad_retries==3);
    assert(tune_to(5806)!=0 && S.freq_mhz==5917);
    stale_bw=0; events[0]=0; g_stream_reject=1;
    assert(!quad_retry_tune() && !events[0]);
    g_stream_reject=0xe0540b12u; S.freq_mhz=0;
    assert(!quad_retry_tune() && !events[0]);
    g_gain_state=1;
    assert(!tune_to(5806) && !strcmp(events,"BTADHGV"));
    events[0]=0;
    assert(!quad_retry_tune() && !events[0]);
    puts("PASS cold tune, fixed gain, layout retry parity, bad readback, frequency retention and G3 order");
}
''' + part(menu, 'enum vm_key {', 'struct raven_ovl;') + part(menu, 'enum { VM_SCR_MENU', '\n') + r'''
struct view_menu { rk_conf_t conf; raven_model m; raven_diag diag; int rx_sel, screen, dirty, last_diag_ms, scan_seq; };
static char sent[64];
static void vm_rx_send(const char *cmd) { strcpy(sent,cmd); }
''' + part(menu, 'static void vm_load_diag(', 'static void vm_rx_send(') + r'''
static int vm_ms(void) { return 0; }
static void vm_log(const char *msg) { fprintf(stderr,"%s\n",msg); assert(0); }
''' + part(menu, 'static void vm_sync_conf(', '/* --- actions') + part(menu, 'static void vm_rx_change(', 'static void vm_close(') + r'''
static void check_startup(rk_conf_t cfg, const char *expected) {
    int freq=cfg.freq;
''' + part(viewer, '            char tune_cmd[', '            int queued = request_receiver(tune_cmd);') + r'''
    const char *p=strstr(tune_cmd,expected);
    assert(p && p<strstr(tune_cmd,"set-mode analog"));
}
static void check_menu(void) {
    struct view_menu vm={.rx_sel=RAVEN_RX_GAIN, .screen=VM_SCR_RX};
    vm_sync_conf(&vm);
    assert(!strcmp(vm.m.gain_label,"Auto") && vm.conf.freq==5917);
    const char *values[]={"auto","20","15","10","5","0","-5","-10","-15","-20"};
    const char *labels[]={"Auto","+20 dB","+15 dB","+10 dB","+5 dB","0 dB","-5 dB","-10 dB","-15 dB","-20 dB"};
    for(int step=1;step<=20;step++) {
        int i=step<=10 ? step%10 : 20-step;
        vm_rx_key(&vm,step>10?VM_LEFT:(step&1)?VM_RIGHT:VM_OK);
        char expected[64], saved[64], buf[512];
        snprintf(expected,sizeof expected,"set-gain %s\n",values[i]);
        snprintf(saved,sizeof saved,"gain=%s\n",values[i]);
        assert(vm.dirty && !strcmp(sent,expected) && !strcmp(vm.m.gain_label,labels[i]));
        assert(rk_read_text("analog.conf",buf,sizeof buf)>0 && strstr(buf,saved));
        vm_sync_conf(&vm);
        assert(vm.conf.gain_mode==i && vm.conf.std==1);
        check_startup(vm.conf,expected);
    }
    rk_conf_parse(&vm.conf,"gain=-10\r\nstd=pal\n");
    assert(vm.conf.gain_mode==7 && vm.conf.std==2);
    rk_conf_parse(&vm.conf,"gain=+15"); assert(vm.conf.gain_mode==2);
    const char *invalid[]={NULL,"gain=","gain=21","gain=-25","gain=6","gain=-10junk","gain=\nstd=pal","gain=99999999999999999999"};
    for (unsigned i=0;i<sizeof invalid/sizeof *invalid;++i) {
        rk_conf_parse(&vm.conf,invalid[i]); assert(!vm.conf.gain_mode);
    }
    puts("PASS Auto and nine fixed gains, LEFT/RIGHT/OK, save/reload, startup commands and invalid fallback");
    vm_sync_conf(&vm);
    assert(vm.conf.quad4 && vm.m.quad4);
    vm_rx_key(&vm,VM_DOWN);
    assert(vm.rx_sel==RAVEN_RX_QUAD4);
    const enum vm_key keys[]={VM_LEFT,VM_RIGHT,VM_OK,VM_OK};
    for (int i=0;i<4;i++) {
        vm.dirty=0;
        vm_rx_key(&vm,keys[i]);
        assert(vm.dirty && vm.m.quad4==(i&1) && vm.conf.quad4==(i&1));
        assert(!strcmp(sent,(i&1)?"set-4chain 1\n":"set-4chain 0\n"));
        vm_sync_conf(&vm);
        assert(vm.m.quad4==(i&1) && vm.conf.quad4==(i&1));
        check_startup(vm.conf,sent);
    }
    vm.rx_sel=RAVEN_RX_DIAG;
    vm_rx_key(&vm,VM_OK);
    assert(vm.screen==VM_SCR_DIAG && vm.diag.valid && vm.diag.rx_chains==2);
    assert(!strcmp(vm.diag.demod,"QuadFusion"));
    puts("PASS 4-Chain LEFT/RIGHT/OK, saved choice before first tune and live diagnostics parsing");
}
int main(void) { check_gain(); check_tune(); check_menu(); return 0; }
'''

with tempfile.TemporaryDirectory() as directory:
    tmp = Path(directory)
    (tmp/'tg_contract.h').write_text('#define TG_PATH_RUN "."\n')
    (tmp/'raven-analog').mkdir()
    (tmp/'raven-analog/analog.status').write_text('demod=quadversity\nrx_chains=2\n')
    (tmp/'check.c').write_text(source, encoding='utf8')
    exe = tmp/'check.exe'
    subprocess.run([*cc, '-DRK_PROFILE_N3_0900=1', '-O2', '-UNDEBUG', '-Wall', '-Wextra',
                    '-Werror', '-Wno-unused-parameter', '-I', tmp, '-I', mod, '-I', root/'s2',
                    '-I', root/'device', '-I', root/'standalone/runtime/lib/ui', tmp/'check.c', '-o', exe], check=True)
    subprocess.run([exe], cwd=tmp, check=True)
