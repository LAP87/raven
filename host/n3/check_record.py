"""Run the actual N3 recorder IPC loop against a fake manager on macOS or Linux."""
from pathlib import Path
import subprocess, tempfile
src = (Path(__file__).resolve().parents[2]/'standalone/runtime/core/display/display_n3_ui.h').read_text()
bridge = src[src.index('enum { N3_REC_IDLE'):src.index('__attribute__((visibility')]
code = r'''
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
static int g_hidden_now=1, state=1, starts, stops, rc;
static void *get(void){return &state;}
static int status(void *r){assert(r==&state);return state;}
static int start(void *r){assert(r==&state);starts++;if(!rc) state=2;return rc;}
static int stop(void *r){assert(r==&state);stops++;if(!rc) state=1;return rc;}
static void *n3_ui_sym(const char *s){(void)s;return NULL;}
static void n3_ui_log(const char *fmt, ...){(void)fmt;}
''' + bridge + r'''
static void command(const char *s){
    FILE *f=fopen("record.cmd","w");assert(f);fputs(s,f);fclose(f);
    n3_record_tick(); assert(access("record.cmd",F_OK));
}
static void check(int want,int err){
    int rec,code; FILE *f=fopen("record.state","r");assert(f);
    assert(fscanf(f,"rec=%d\nrc=%d",&rec,&code)==2);fclose(f);
    assert(rec==want && code==err);
}
int main(void){
    n3_record_set_root(".");
    n3_rec_resolve();
    assert(n3_record_toggle(1,0));check(0,-ENOSYS);
    n3_rec.get=get;n3_rec.state=status;n3_rec.start=start;n3_rec.stop=stop;
    command("junk\n");command("startXYZ\n");assert(!starts);
    rc=-5;command("toggle\n");check(0,-5);assert(!n3_rec_owned);
    rc=0;command("toggle\n");check(0,0);
    command("toggle\n");check(0,-EBUSY);assert(!stops);
    state=3;for(int i=0;i<10;i++) n3_record_tick();check(1,0);
    command("toggle\n");check(0,0);assert(stops==1);
    command("start\n");state=3;g_hidden_now=0;command("toggle\n");
    check(0,0);assert(stops==2 && starts==3 && !n3_rec_owned);
    assert(!n3_record_toggle(1,0));
    state=3;n3_record_tick();assert(stops==2);
    puts("PASS N3 record IPC, errors, asynchronous REC, stop, ownership and hidden keys");
}
'''
with tempfile.TemporaryDirectory() as d:
    Path(d,'test.c').write_text(code)
    subprocess.run(['cc','-std=gnu11','-Wall','-Wextra','-Werror','test.c','-pthread','-o','test'],cwd=d,check=True)
    subprocess.run(['./test'],cwd=d,check=True)
