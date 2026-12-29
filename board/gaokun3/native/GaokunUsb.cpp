// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read-only DWC3 survey. The survey build has no register stores, DMA,
// controller resets, GIC hooks or Type-C role switching.
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "GaokunUsb.h"
#include "GaokunThreadPrio.h"
#if GK3_USB_REPORT
extern "C" void gaokun_usb_checkpoint(void);
#endif

namespace gkusb {
namespace {
unsigned attempted,finished,readyMask;
constexpr unsigned common[]={0x5d000,0x5d01c,0x5d020,0x5d024};
bool enabled(uint32_t branch){return !(branch&(1u<<31)) && (branch&1);}
}
bool Controller::clocked(const Port &port,unsigned &mask)const {
    // gcc-sc8280xp.c: GDSC, master, sleep, mock UTMI, aggre/config
    // AXI and the four shared USB NoC paths. Never vote a missing clock.
    unsigned b=port.clocks;
    unsigned agg=b+(port.base==mp.base?0x84:0x80);
    const unsigned branches[]={b+0x10,b+0x18,b+0x1c,agg,agg+4};
    uint32_t power=gcc.read(b+4);
    mask=power!=UINT32_MAX && (power>>31) ? 1:0;
    for(unsigned i=0;i<5;++i)if(enabled(gcc.read(branches[i])))mask|=2u<<i;
    for(unsigned i=0;i<4;++i)if(enabled(gcc.read(common[i])))mask|=64u<<i;
    return mask==0x3ff;
}
bool Controller::snapshot(const Port &port,Snapshot &s) {
    unsigned clocks=0;
    if(!gcc.open(0x100000,0xac000))return false;
    bool on=clocked(port,clocks);
    gaokun_usb_log("%s clocks=%x irq=%u sid=%x",port.name,clocks,port.irq,port.sid);
    if(!on || !core.open(port.base,0xcd00) || !clocked(port,clocks))return false;
    uint32_t snps=core.read(0xc120),gctl=core.read(0xc110);
    gaokun_usb_log("%s dwc=%x ctl=%x role=%u",port.name,snps,gctl,(gctl>>12)&3);
    if(snps!=0x33313130 || ((gctl>>12)&3)!=1 || (gctl&(1u<<11)))return false;
    uint32_t cap=core.read(0),p1=core.read(4),p2=core.read(8),hcc=core.read(16);
    uint32_t dbo=core.read(20),rto=core.read(24);
    gaokun_usb_log("%s cap=%x hcs=%x/%x hcc=%x db=%x rt=%x",port.name,cap,p1,p2,hcc,dbo,rto);
    if(cap!=0x01100020 || p1!=((port.ports<<24)|0x340u) || p2!=0x140000f1 ||
       hcc!=port.hcc || dbo!=db || rto!=0x1000 || core.read(0x28)!=1)return false;
    s={core.read(cmd),core.read(sts),core.read(portsc(port.base==mp.base?3:1)),
       core.read(iman),core.read(erstsz),core.readPair(crcr),core.readPair(dcbaa),
       core.readPair(erstba),core.readPair(erdp)};
    const uint32_t legacy=core.read((hcc>>16)*4);
    const bool owned=(legacy&255)==1 && (legacy&(1u<<16));
    // Report ownership bits only. Never log DMA addresses or HID payloads.
    unsigned used=(s.commandRing>1?1u:0u)|(s.contexts?2u:0u)|
                  (s.eventTable?4u:0u)|(s.eventDequeue?8u:0u);
    gaokun_usb_log("%s cmd=%x sts=%x iman=%x erst=%x used=%x legacy=%x",port.name,
                   s.command,s.status,s.interrupt,s.ringSize,used,legacy);
#if GK3_USB_HOST
    if(port.base==mp.base && checkRequested()) {
        // Summarize the inherited registers before the MP BCR clears them.
        // Never read firmware buffers, and never treat CRCR read-as-zero
        // as evidence that the command ring was below 4 GiB.
        const unsigned high=(s.commandRing>>32?1u:0u)|(s.contexts>>32?2u:0u)|
            (s.eventTable>>32?4u:0u)|(s.eventDequeue>>32?8u:0u);
        gaokun_usb_log("MPFW used=%x high=%x aw=%u ac64=%u gsts=%x",used,high,
                       core.read(0xc140)>>24,hcc&1u,core.read(0xc118));
    }
#endif
    for(unsigned i=1;i<=port.ports;++i){
        const uint32_t ps=core.read(portsc(i));
        gaokun_usb_log("%s port=%u portsc=%x pp=%u ccs=%u ped=%u pls=%u",port.name,i,
                       ps,(ps>>9)&1,ps&1,(ps>>1)&1,(ps>>5)&15);
    }
    if(legacy==UINT32_MAX || (legacy&255)!=1 || owned || s.port==UINT32_MAX ||
       !clocked(port,clocks) || !s.free())return false;
    // No stale event ring on a secondary interrupter either.
    for(unsigned i=1;i<3;++i) {
        const unsigned off=32*i;
        if((core.read(iman+off)&3) || (core.read(erstsz+off)&65535) ||
           core.readPair(erstba+off) || core.readPair(erdp+off))return false;
    }
    return true;
}
namespace {
void inspect(const Port &port,unsigned flag) {
    Controller hw;
    Snapshot s{};
    gaokun_usb_log("%s survey begin",port.name);
#if GK3_USB_REPORT
    gaokun_usb_checkpoint();
#endif
    const bool released=hw.snapshot(port,s);
    if(released)__atomic_fetch_or(&readyMask,flag,__ATOMIC_RELEASE);
    gaokun_usb_log("%s released=%u",port.name,unsigned(released));
}
void worker(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-usb");
    // Login brings up only the internal keyboard controller. The passive
    // survey without a cover request retains the three-controller trace.
    unsigned cover=0;
#if GK3_USB_HOST
    cover=gaokun_cover_mode();
#endif
    if(cover)gaokun_usb_log("scope=mp");
    inspect(mp,1);
    if(!cover) {
        inspect(c0,2);
        inspect(c1,4);
    }
#if GK3_USB_REPORT
    gaokun_usb_log("survey end released=%u",__atomic_load_n(&readyMask,__ATOMIC_ACQUIRE));
    gaokun_usb_checkpoint();
#endif
    __atomic_store_n(&finished,1u,__ATOMIC_RELEASE);
#if GK3_USB_HOST
    gaokun_cover_start();
#endif
    thread_terminate(current_thread());
}
}
}
extern "C" void gaokun_usb_start(void) {
    unsigned requested=0;
    bool want=PE_parse_boot_argn("gaokun-usb-survey",&requested,sizeof(requested)) && requested==1;
#if GK3_USB_HOST
    if(gaokun_cover_mode()!=0)want=true;
#endif
    if(!want || __atomic_exchange_n(&gkusb::attempted,1u,__ATOMIC_ACQ_REL))return;
    // USB survey/housekeeping worker: BASEPRI_UTILITY (20 -> TH_BUCKET_SHARE_UT -> E-core).
    thread_t task=nullptr;
    if(kernel_thread_start_priority(gkusb::worker,nullptr,kGaokunPriUtility,&task)==KERN_SUCCESS)thread_deallocate(task);
    else {
        gaokun_usb_log("worker unavailable");
#if GK3_USB_REPORT
        gaokun_usb_checkpoint();
#endif
    }
}
extern "C" void gaokun_usb_sample(char *row,size_t size) {
    snprintf(row,size,"USB done=%u released=%u",__atomic_load_n(&gkusb::finished,__ATOMIC_ACQUIRE),
             __atomic_load_n(&gkusb::readyMask,__ATOMIC_ACQUIRE));
}
