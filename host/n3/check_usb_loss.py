"""Test the N3 daemon's USB identity check independently of RF reception."""
from pathlib import Path
import subprocess, tempfile
s = (Path(__file__).resolve().parents[2]/'device/rk_analogd.c').read_text()
code = r'''
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
typedef unsigned u32;
static unsigned address;
static int read_sys_str(const char *path, char *dst, size_t len){
    assert(path); if (!address) return -1;
    snprintf(dst,len,"%u\n",address);return 0;
}
#define parse_u32(s,end) strtoul(s,end,10)
''' + s[s.index('static char n3_devnum_path'):s.index('#endif',s.index('static char n3_devnum_path'))] + '''
int main(void){
    for (int i=0;i<6;i++) assert(!n3_usb_lost());
    n3_devnum=address=4;
    for (int i=0;i<120;i++) assert(!n3_usb_lost());
    address=0;assert(!n3_usb_lost());assert(!n3_usb_lost());
    address=4;assert(!n3_usb_lost());
    address=0;assert(!n3_usb_lost());assert(!n3_usb_lost());assert(n3_usb_lost());
    address=4;assert(!n3_usb_lost());
    address=5;assert(n3_usb_lost());
    puts("PASS USB before claim, stable, transient, missing, changed address");
}
'''
with tempfile.TemporaryDirectory() as d:
    Path(d,'test.c').write_text(code)
    subprocess.run(['cc','-Wall','-Wextra','-Werror','test.c','-o','test'],cwd=d,check=True)
    subprocess.run(['./test'],cwd=d,check=True)
