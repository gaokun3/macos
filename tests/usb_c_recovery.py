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
svc = phy.split('void serviceExternalUsbC(', 1)[1]
assert 'idleCompanion(' not in svc
assert 'class GaokunHubDevice final : public IOUSBHostDevice' in driver
assert 'XHCI_CREATE_USB_DEVICE' in driver
assert 'speed<=4u && hasRootHub()' in driver
assert 'HubWakeResult::Gone' in driver and 'kIOReturnNoDevice' in driver
assert 'HubWakeResult::NotReady' in driver and 'kIOReturnNotReady' in driver
assert 'u2phySettled(wantedU2phy)' in phy and 'u2phySettled(u2phy0)' in phy
abi = (Path(__file__).resolve().parents[1] / 'tools/_lib/cover_abi.py').read_text()
assert 'DEVICE_SLOT = 299' in abi and '0x327' in abi
hub_helpers = driver[driver.index('constexpr bool hubPortSuspended'):driver.index('uint32_t hubWakeReports')]
table=phy.split('constexpr QmpWrite kPcs[]={')[1].split('};')[0]
offsets=re.findall(r'\{(0x[0-9a-f]+),',table)
assert len(offsets)==14 and all(int(x,16) for x in offsets)
usb_table=phy.split('constexpr QmpWrite kPcsUsb[]={')[1].split('};')[0]
usb_offsets=[int(x,16) for x in re.findall(r'\{(0x[0-9a-f]+),',usb_table)]
assert usb_offsets==[0x018,0x03c,0x000] and 'pcsUsb=0x1700' in phy
body='\n'.join(s[1:] for s in patch.splitlines() if s.startswith('+'))
refresh=(body[body.index('struct GkDpMonitor'):body.index('static void refreshUsbOrientation')]+body[body.index('static void refreshUsbOrientation'):].split('\n}',1)[0]+'\n}').replace('if (gaokun_dp_ec_update) ', '')
call=next(s for s in body.splitlines() if 'refreshUsbOrientation(mask)' in s)
prestart=body[body.index('void gaokun_ec_dp_prestart('):].split('\n}',1)[0]+'\n}\n'
test=r"""
#define GK3_BOOTARG_HOST 1
#include "GaokunBootArgs.h"
#include "GaokunUsbLink.h"
static int daily=0, overrideMask=-1, store=0, ssArg=-1, hostArg=-1;
extern "C" bool PE_parse_boot_argn(const char *key,void *out,int len) {
    if(len!=4)return false;
    int v=!strcmp(key,"gk3")?daily:!strcmp(key,"gk-ssmask")?overrideMask:
          !strcmp(key,"gaokun-usbc-ss")?ssArg:!strcmp(key,"gaokun-usbc")?hostArg:
          !strcmp(key,"gaokun-usb-store")?store:-1;
    if(v<0)return false;
    *static_cast<uint32_t *>(out)=uint32_t(v);
    return true;
}
#include <cassert>
#include <cstdio>
volatile uint32_t g_usbOrientation[2]={UINT32_MAX,UINT32_MAX};
static unsigned g_dpCalls=0, g_dpPort=99, g_dpCc=99, g_dpMux=99, g_dpPin=99, g_dpHpd=99;
extern "C" void gaokun_dp_ec_update(unsigned port, unsigned cc, unsigned mux, unsigned pin, unsigned hpd, unsigned) {
    ++g_dpCalls; g_dpPort=port; g_dpCc=cc; g_dpMux=mux; g_dpPin=pin; g_dpHpd=hpd;
}
struct Mock {
    unsigned pending=0, dcc=4, ddi=0, reads=0, ack=0, fail=0;
    bool queuedAfterC1=false;
    unsigned queuedPending=0, queuedDcc=0, queuedDdi=0;
    int ecRequest(uint8_t* q,unsigned, uint8_t* v,unsigned) {
        if(q[1]==0xd3) {
            reads++;
            v[2]=2;v[3]=pending;v[4]=dcc;v[5]=ddi;v[6]=5;
            return fail;
        }
        assert(q[1]==0xd2 && q[3] && (pending&q[3]));
        ack=q[3];pending&=~ack;
        if (queuedAfterC1 && ack==2) {
            queuedAfterC1=false;
            pending=queuedPending; dcc=queuedDcc; ddi=queuedDdi;
        }
        return 0;
    }
} g_ec;
static unsigned gEarlyDpMask=0, g_ecStage=0, starts=0;
static void startEcWorker(){++starts;}
""" + prestart + hub_helpers + refresh + '\nvoid tick(unsigned mask,unsigned ss=1,unsigned external=1){'+call+'}\n'+r"""
int main() {
    using gaokun::bootarg::externalSsMask;
    assert(externalSsMask()==0);
    daily=1;
    assert(externalSsMask()==1 && gkusb::useExternalSs(true,externalSsMask(),0));
    assert(!gkusb::useExternalSs(true,externalSsMask(),1));
    // C1-only must start the EC before WindowServer, without enabling C0.
    // The old C0 profile and both USB boot paths must retain their exclusions.
    for (int m=-1; m<=4; ++m) for (unsigned profile=0; profile<=5; ++profile)
        for (store=0; store<=2; ++store) {
            overrideMask=m;
            gEarlyDpMask=starts=0;
            gaokun_ec_dp_prestart(profile);
            const unsigned allowed = store || m>3 ? 0U : unsigned(m<0 ? 1 : m);
            const unsigned expected = profile==3 ? allowed : profile==4 ? allowed&1U : 0U;
            assert(gEarlyDpMask==expected && starts==unsigned(expected!=0));
        }
    overrideMask=3; store=0; starts=gEarlyDpMask=0;
    ssArg=0; gaokun_ec_dp_prestart(3);
    ssArg=-1; hostArg=0; gaokun_ec_dp_prestart(3);
    hostArg=-1; g_ecStage=1; gaokun_ec_dp_prestart(3);
    assert(!starts && !gEarlyDpMask);
    g_ecStage=0;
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
    assert(g_ec.ack==2 && g_ec.pending==0 && g_usbOrientation[0]==1 && g_usbOrientation[1]==UINT32_MAX);
    g_ec.pending=3;g_ec.dcc=5;g_ec.ack=0;tick(1);
    assert(g_ec.ack==1 && g_ec.pending==2 && g_usbOrientation[0]==3 && g_usbOrientation[1]==UINT32_MAX);
    g_ec.ack=0;tick(1);assert(g_ec.ack==2 && !g_ec.pending && g_usbOrientation[1]==UINT32_MAX);
    g_ec.pending=2;g_ec.ack=0;tick(3);assert(g_ec.ack==2 && !g_ec.pending && g_usbOrientation[1]==3);
    for(unsigned m=0;m<8;++m)for(unsigned p=0;p<4;++p){
        g_ec.pending=p;g_ec.ack=0;tick(m);
        unsigned want=(m>=1 && m<=3)?p:0;
        assert(g_ec.ack==((want&1)?1:want));
        assert(g_ec.pending==(p&~g_ec.ack));
    }
    for(unsigned d=0;d<16;++d){
        g_ec.pending=1;g_ec.dcc=d;tick(1);
        assert(g_usbOrientation[0]==(d==4?1u:d==5?3u:UINT32_MAX));
    }
    g_ec.pending=1;g_ec.fail=1;g_ec.ack=0;tick(1);
    assert(!g_ec.ack && g_usbOrientation[0]==UINT32_MAX);
    // Simulate real EC D3 queue: C0 snapshot is stale (0x02/0x00) behind unowned C1 (pending=2)
    // and only advances to C0's fresh event (pending=1, 0x0c/0x14) after C1 is ACKed.
    g_ec.fail=0; g_ec.pending=2; g_ec.dcc=0x02; g_ec.ddi=0x00; g_ec.ack=0; g_dpCalls=0;
    g_ec.queuedAfterC1=true; g_ec.queuedPending=1; g_ec.queuedDcc=0x0c; g_ec.queuedDdi=0x14;
    tick(1);
    assert(g_ec.ack==2 && g_ec.pending==1 && g_usbOrientation[1]==UINT32_MAX);
    g_ec.ack=0; g_dpCalls=0;
    tick(1);
    assert(g_ec.ack==1 && g_ec.pending==0 && g_dpCalls==1 && g_dpPort==0 &&
           g_dpCc==0 && g_dpMux==3 && g_dpPin==4 && g_dpHpd==1 && g_usbOrientation[1]==UINT32_MAX);
    for(unsigned ps=0;ps<=65535;++ps) {
        const unsigned speed=(ps>>10)&15;
        const bool active=(speed==4||speed==5) && (ps&3)==3 && !(ps&(8|16)) && (ps&512) && !(ps&480);
        assert(gkusb::ssControlActive(ps)==active);
        assert(!gkusb::ssControlActive(ps|0x80000000u));
        assert(gkusb::idleCompanion(ps)==!(ps&(1|2|8|16)));
    }
    // Hub downstream port state & hierarchy predicates (USB 2.1 LS/FS/HS + USB 3.1).
    assert(hubPortSuspended(false, 0x0107, 0));
    assert(hubPortSuspended(false, 0x0307, 0)); // USB 2.0 Low-Speed suspended
    assert(hubPortSuspended(false, 0x0507, 0)); // USB 2.0 High-Speed suspended
    assert(!hubPortSuspended(false, 0x0107, 4));
    assert(!hubPortSuspended(false, 0x0103, 0));
    assert(hubPortActive(false, 0x0103) && hubPortActive(false, 0x0303) && hubPortActive(false, 0x0503));
    assert(!hubPortActive(false, 0x0107));
    assert(!hubPortGone(false, 0x0107) && !hubPortGone(false, 0x0307) && !hubPortGone(false, 0x0103));
    assert(hubPortGone(false, 0x0100)); // disconnected
    assert(hubPortGone(false, 0x0101)); // disabled during sleep (PED=0)
    assert(hubPortGone(false, 0x010b)); // over-current
    assert(hubPortGone(false, 0x0003)); // port unpowered
    assert(hubPortSuspended(true, 0x0263, 0));
    assert(!hubPortSuspended(true, 0x0263, 1));
    assert(!hubPortSuspended(true, 0x0203, 0));
    assert(hubPortActive(true, 0x0203) && !hubPortActive(true, 0x0263));
    assert(!hubPortGone(true, 0x0263) && !hubPortGone(true, 0x0203) && !hubPortGone(true, 0x0303));
    assert(hubPortGone(true, 0x02a0));  // disconnected / RxDetect
    assert(hubPortGone(true, 0x0201));  // disabled during sleep (PED=0)
    assert(hubPortGone(true, 0x02c3));  // SS.Inactive
    assert(hubPortIsChild(0x01100000u, 0x01110000u, 1, false));
    assert(hubPortIsChild(0x02200000u, 0x02240000u, 4, true));
    assert(!hubPortIsChild(0x03300000u, 0x03310000u, 1, false));
    assert(!hubPortIsChild(0x01100000u, 0x01210000u, 1, true));
    assert(!hubPortIsChild(0x01100000u, 0x01100000u, 0, false));
    puts("PASS PCS, EC masks, ACK, MUX, USB2, SS control, Hub resume");
}
"""
with tempfile.TemporaryDirectory() as tmp:
    path=Path(tmp)/'test.cpp'
    path.write_text(test)
    exe=path.with_suffix('.exe')
    subprocess.run(['c++','-std=c++17','-Wall','-Wextra','-Werror','-I',str(native),str(path),'-o',str(exe)],check=True)
    subprocess.run([str(exe)],check=True)
