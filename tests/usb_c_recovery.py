"""Exercise the actual EC patch against a mock controller, no device writes."""
from pathlib import Path
import re, subprocess, tempfile
root = Path(__file__).resolve().parents[1] / 'board/gaokun3'
patch = (root/'patches/r35/battery.patch').read_text()
native = root/'native'
driver = (native/'GaokunCover.cpp').read_text()
phy = (native/'GaokunCoverPhy.cpp').read_text()
assert 'if(ok && ssReady) attachCoverNubPower(nub);' in driver
assert 'if(ssReady) {\n                hc->makeUsable();' in driver
assert 'value=gkusb::ssTimeoutsOff(value)' not in driver
assert all('gaokun::bootarg::externalSsMask()' in s for s in (driver, patch))
assert 'idleCompanion(core.read(portsc(1)))' in phy
table=phy.split('constexpr QmpWrite kPcs[]={')[1].split('};')[0]
offsets=re.findall(r'\{(0x[0-9a-f]+),',table)
assert len(offsets)==14 and all(int(x,16) for x in offsets)
usb_table=phy.split('constexpr QmpWrite kPcsUsb[]={')[1].split('};')[0]
usb_offsets=[int(x,16) for x in re.findall(r'\{(0x[0-9a-f]+),',usb_table)]
assert usb_offsets==[0x018,0x03c,0x000] and 'pcsUsb=0x1700' in phy
body='\n'.join(s[1:] for s in patch.splitlines() if s.startswith('+'))
refresh=body[body.index('static void refreshUsbOrientation'):].split('\n}',1)[0]+'\n}'
call=next(s for s in body.splitlines() if 'refreshUsbOrientation(mask)' in s)
test=r"""
#define GK3_BOOTARG_HOST 1
#include "GaokunBootArgs.h"
#include "GaokunUsbLink.h"
static int daily=0, overrideMask=-1, store=0;
extern "C" bool PE_parse_boot_argn(const char *key,void *out,int len) {
    if(len!=4)return false;
    int v=!strcmp(key,"gk3")?daily:!strcmp(key,"gk-ssmask")?overrideMask:
          !strcmp(key,"gaokun-usb-store")?store:-1;
    if(v<0)return false;
    *static_cast<uint32_t *>(out)=uint32_t(v);
    return true;
}
#include <cassert>
#include <cstdio>
volatile uint32_t g_usbOrientation[2]={UINT32_MAX,UINT32_MAX};
struct Mock {
    unsigned pending=0, dcc=4, reads=0, ack=0, fail=0;
    int ecRequest(uint8_t* q,unsigned, uint8_t* v,unsigned) {
        if(q[1]==0xd3) {
            reads++;
            v[2]=2;v[3]=pending;v[4]=dcc;v[6]=5;
            return fail;
        }
        assert(q[1]==0xd2 && q[3] && (pending&q[3]));
        ack=q[3];pending&=~ack;return 0;
    }
} g_ec;
""" + refresh + '\nvoid tick(unsigned mask,unsigned ss=1,unsigned external=1){'+call+'}\n'+r"""
int main() {
    using gaokun::bootarg::externalSsMask;
    assert(externalSsMask()==0);
    daily=1;
    assert(externalSsMask()==1 && gkusb::useExternalSs(true,externalSsMask(),0));
    assert(!gkusb::useExternalSs(true,externalSsMask(),1));
    for (int m=-1;m<=4;++m) {
        overrideMask=m;
        store=0;
        assert(externalSsMask()==unsigned(m<0?1:m>3?0:m));
        for(store=1;store<=2;++store)assert(externalSsMask()==0);
    }
    store=0;overrideMask=-1;
    g_ec.pending=2;
    tick(0);tick(4);tick(1,0);tick(1,1,0);
    assert(!g_ec.reads && !g_ec.ack);
    tick(1);
    assert(g_ec.pending==2 && !g_ec.ack && g_usbOrientation[0]==1 && g_usbOrientation[1]==UINT32_MAX);
    g_ec.pending|=1;g_ec.dcc=5;tick(1);
    assert(g_ec.ack==1 && g_ec.pending==2 && g_usbOrientation[0]==3);
    g_ec.ack=0;tick(1);assert(!g_ec.ack);
    tick(3);assert(g_ec.ack==2 && !g_ec.pending && g_usbOrientation[1]==3);
    for(unsigned m=0;m<8;++m)for(unsigned p=0;p<4;++p){
        g_ec.pending=p;g_ec.ack=0;tick(m);
        unsigned want=m<4?(m&p):0;
        assert(g_ec.ack==((want&1)?1:want));
        assert(g_ec.pending==(p&~g_ec.ack));
    }
    for(unsigned d=0;d<16;++d){
        g_ec.pending=1;g_ec.dcc=d;tick(1);
        assert(g_usbOrientation[0]==(d==4?1u:d==5?3u:UINT32_MAX));
    }
    g_ec.pending=1;g_ec.fail=1;g_ec.ack=0;tick(1);
    assert(!g_ec.ack && g_usbOrientation[0]==UINT32_MAX);
    for(unsigned ps=0;ps<=65535;++ps) {
        const unsigned speed=(ps>>10)&15;
        const bool active=(speed==4||speed==5) && (ps&3)==3 && !(ps&(8|16)) && (ps&512) && !(ps&480);
        assert(gkusb::ssControlActive(ps)==active);
        assert(!gkusb::ssControlActive(ps|0x80000000u));
        assert(gkusb::idleCompanion(ps)==!(ps&(1|2|8|16)));
    }
    puts("PASS PCS, EC masks, ACK, MUX, USB2, SS control");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)/'test.cpp'
    path.write_text(test)
    exe=path.with_suffix('.exe')
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-I',str(native),str(path),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
