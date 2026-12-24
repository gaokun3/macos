// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP apps RSC DRV2 and the dedicated Adreno MMU-500. The service
// lives for this boot only. No mapping, route or context from p12 is reused.
#include "GaokunBootArgs.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include <kern/thread.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include "GaokunResources.h"
#include "Profile.inc"

extern "C" int armcpu_gaokun_gpu_reserve(void);
extern "C" void armcpu_gaokun_gpu_seal(void);
extern "C" void gaokun_gpu_log(const char *,...) __attribute__((format(printf,1,2)));
extern "C" void gaokun_gpu_launch(void);

namespace gaokun {
namespace {
struct OwnerState {
    IOService *provider;
    unsigned tried, held;
    bool cold;
};
OwnerState state{};
IOLock *startupLock;
bool startupDone;
constexpr uint32_t on=1u<<31;
int alive(IOService *s) {
    return !s || s!=state.provider || !__atomic_load_n(&state.held,__ATOMIC_ACQUIRE) ||
        s->isInactive();
}

struct WindowMap {
    IOMemoryMap *m=nullptr;
    ~WindowMap() { OSSafeReleaseNULL(m); }
    bool open(IOService *s,unsigned index) {
        auto *md=s->getDeviceMemoryWithIndex(index);
        if (!md || md->getLength()!=windows[index].size) return false;
        m=md->createMappingInTask(kernel_task,0,kIOMapAnywhere|kIOMapInhibitCache,0,windows[index].visible);
        return m && m->getVirtualAddress() && m->getPhysicalAddress()==windows[index].pa &&
            m->getLength()==windows[index].visible &&
            (m->getMapOptions()&kIOMapCacheMask)==kIOMapInhibitCache;
    }
    uint32_t read(unsigned off) {
        if (!m || (off&3) || off+4>m->getLength()) return UINT32_MAX;
        uint32_t result=*reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress()+off);
        __asm__ volatile("dsb sy" ::: "memory");
        return result;
    }
    bool enable(unsigned off) {
        uint32_t value=read(off);
        if (value==UINT32_MAX) return false;
        if (!(value&1)) {
            *reinterpret_cast<volatile uint32_t *>(m->getVirtualAddress()+off)=value|1;
            __asm__ volatile("dsb sy" ::: "memory");
            value=read(off);
        }
        return value!=UINT32_MAX && (value&1);
    }
};

// This physical kernel is the sole HLOS owner after ExitBootServices.
// The boot vote is an upper envelope of the still-unsynchronized AP clients,
// never a claim to have reconstructed active votes from stale AMC payloads.
int acquire(IOService *s,RscLease &lease) {
    if (!s || s!=state.provider || s->isInactive() || s->isOpen() || state.held) return -1;
    const int irq=armcpu_gaokun_gpu_reserve();
    gaokun_gpu_log("irq claim=%d",irq);
    if (irq) return irq;
    WindowMap drv;
    if (!drv.open(s,6)) return -2;
    uint32_t id=drv.read(0),cfg=drv.read(0xc);
    gaokun_gpu_log("RSC id=%x cfg=%x",id,cfg);
    if (!supportsAppsRsc(id,cfg)) return -3;
    auto l=qcom_rsc_layout(id);
    if (id==0x20400 && (l.tcs_stride!=672 || l.cmd_stride!=20 || l.control!=0x14 ||
        l.status!=0x18 || l.cmd_enable!=0x1c || l.cmd_data!=0x38)) return -11;
    unsigned tcs=2;
    uint32_t irqEnable=drv.read(0xd00),pending=drv.read(0xd00+l.irq_status);
    gaokun_gpu_log("RSC v%u.%u active=2 total=%u commands=%u en=%x pending=%x",
        (id>>16)&255,(id>>8)&255,(cfg>>12)&63,cfg>>27,irqEnable,pending);
    if (irqEnable==UINT32_MAX || pending==UINT32_MAX || (pending&3)) return -4;
    for (unsigned i=0;i<2;++i) {
        unsigned base=0xd00+i*l.tcs_stride;
        auto idle=drv.read(base+l.status),cmd=drv.read(base+l.cmd_enable);
        auto ctl=drv.read(base+l.control),wait=drv.read(base+l.wait_for_cmpl);
        gaokun_gpu_log("TCS%u idle=%x cmd=%x ctl=%x wait=%x irq=%x/%x",i,idle,cmd,ctl,wait,irqEnable,pending);
        if (idle==UINT32_MAX || !(idle&1) || cmd || ctl==UINT32_MAX || (ctl&(1u<<24))) return -5;
        if (tcs==2 && !ctl && !wait) tcs=i;
    }
    if (tcs>1) return -6;
    // The cfg AHB branch is an always-on clock in gcc-sc8280xp.c. Only
    // GPUCC's always-on registers are safe before enabling the CX domain.
    WindowMap gcc,cc;
    if (!gcc.open(s,0) || !gcc.enable(0x71004) || !cc.open(s,1)) return -7;
    const uint32_t gx=cc.read(0x100c),cxPwr=cc.read(0x1540);
    gaokun_gpu_log("handoff CX=%x GX=%x",cxPwr,gx);
    if (gx==UINT32_MAX || cxPwr==UINT32_MAX || (gx&on)) return -8;
    // Never take over a live GMU. When CX is already powered, require
    // accessible clocks and a confirmed reset, not just an idle graphics core.
    if (cxPwr&on) {
        WindowMap gmu;
        const unsigned clockOffsets[]={0x1078u,0x1098u,0x109cu};
        for (unsigned off:clockOffsets) {
            const uint32_t v=cc.read(off);
            if (v==UINT32_MAX || !(v&1)) return -9;
        }
        if (!gmu.open(s,2) || gmu.read(0x5000*4)!=1 || (gmu.read(0x5180*4)&1)) return -10;
    }
    // Linux rpmhpd_aggregate_corner before sync_state: shared MX/CX use
    // their last cmd-db entry, while GFX alone follows the requested OPP.
    // Linux ICC initial max average and peak saturate MC0/SH0's 14-bit
    // fields. ACV is a one-hot enable, not a bandwidth count.
    lease={};
    lease.cx=cxCount-1;
    lease.mx=mxCount-1;
    for (unsigned i=0;i<2;++i) lease.average[i]=lease.peak[i]=0x3fff;
    lease.peak[2]=8;
    lease.tcs=tcs;
    lease.drvId=id;
    lease.known=true;
    lease.exclusive=true;
    state.cold=true;
    __atomic_store_n(&state.held,1u,__ATOMIC_RELEASE);
    return 0;
}

int quiet(IOService *s) {
    return alive(s) || !state.cold;
}

// Called only after both rail and interconnect acknowledgements, GPUCC
// clocks, and the fault handlers. Refuse any in-use context or live route.
int resolve(Device &d) {
    auto &l=d.lease;
    auto &io=l.io;
    if (d.step!=Step::Translation || !d.claimed || !d.retain || quiet(state.provider)) return -120;
    auto ok=[&](){return !d.poisoned && !d.owner.healthy(d.owner.cookie);};
    auto rd=[&](size_t off,uint32_t &x){
        return ok() && !io.read32(io.cookie,off,&x) && !io.barrier(io.cookie) && x!=UINT32_MAX;
    };
    auto set=[&](size_t off,uint32_t x){
        uint32_t actual=0;
        return ok() && !io.write32(io.cookie,off,x) && !io.barrier(io.cookie) &&
               rd(off,actual) && x==actual;
    };
    uint32_t reset=0,hfi=0,busy=0,gx=0;
    auto &o=d.owner;
    if (!ok() || o.read32(o.cookie,Window::Gpucc,0x100c,&gx) || (gx&on) ||
        o.read32(o.cookie,Window::Gmu,0x5000*4,&reset) ||
        o.read32(o.cookie,Window::Gmu,0x5180*4,&hfi) ||
        o.read32(o.cookie,Window::Rscc,0x101*4,&busy)) return -121;
    gaokun_gpu_log("pre-MMU CM3=%x HFI=%x busy=%x GX=%x",reset,hfi,busy,gx);
    if (reset!=1 || hfi==UINT32_MAX || (hfi&1) || busy) return -122;
    uint32_t id=0,id1=0,id2=0,ctl=0,fsr=0;
    if (!rd(0x20,id)||!rd(0x24,id1)||!rd(0x28,id2)||!rd(0,ctl)||!rd(0x48,fsr)) return -123;
    gaokun_gpu_log("MMU ID=%x/%x/%x CR0=%x FSR=%x",id,id1,id2,ctl,fsr);
    const bool exids=id&(1u<<8);
    const unsigned pages=1u<<(((id1>>28)&7)+1);
    if ((id&255)!=10 || !(id&(1u<<27)) || !(id&(1u<<30)) ||
        (!exids && ((id>>9)&15)<12) || (id1&255)!=10 || pages!=16 ||
        (id1&0x80ff0000u) || !(id2&(1u<<12)) || ((id2>>4)&15)!=1 || fsr) return -124;
    unsigned used[8]={};
    for (unsigned i=0;i<10;++i) {
        const unsigned base=(pages+i)*4096;
        uint32_t control=0,fault=0;
        uint64_t ttbr=0;
        if (!rd(base,control) || !rd(base+0x58,fault) ||
            io.read64(io.cookie,base+0x20,&ttbr) || io.barrier(io.cookie)) return -125;
        if ((control&1) || (fault&0xc00001feu)) {
            gaokun_gpu_log("CB%u in use ctl=%x fault=%x",i,control,fault);
            return -126;
        }
        unsigned asid=unsigned(ttbr>>48)&255;
        used[asid/32]|=1u<<(asid%32);
    }
    unsigned allocated=0;
    for (unsigned n=1;n<256 && allocated<2;++n)
        if (!(used[n/32]&(1u<<(n%32)))) l.asids[allocated++]=n;
    constexpr unsigned fault=2u<<16;
    uint32_t route[10]={},match[10]={};
    unsigned found=0, preserved=0;
    if (bool(ctl&8)!=exids) return -130;
    const uint32_t sidMask=exids?0xffffu:((1u<<((id>>9)&15))-1u);
    for (unsigned i=0;i<10;++i) {
        if (!rd(0x800+4*i,match[i]) || !rd(0xc00+4*i,route[i])) return -127;
        const bool valid=exids?(route[i]&(1u<<10)):(match[i]>>31);
        if (valid) {
            // D32.1, boot 2590: SMR9 0x8c000003 maps SID 3 to CB7.
            // Match two masked patterns by intersecting the fixed bits.
            const unsigned mask=(match[i]>>16)&(exids?0xffffu:0x7fffu);
            const unsigned type=(route[i]>>16)&3,cb=route[i]&255;
            bool conflict=(type==3) || (type==0 && (cb<2 || cb>=10));
            for (auto &bank:d.bank) for(unsigned j=0;j<bank.count;++j)
                if (!((match[i]^bank.routes[j].sid)&sidMask&~(mask|0xc00u))) conflict=true;
            gaokun_gpu_log("SMR%u %s smr=%x s2cr=%x",i,conflict?"conflict":"preserve",match[i],route[i]);
            if (conflict) return -128;
            preserved|=1u<<i;
            continue;
        }
        if (route[i]!=0 && route[i]!=fault && route[i]!=(1u<<16)) continue;
        if (found<3 && !match[i]) l.slots[found++]=i;
    }
    if (found!=3 || allocated!=2 || !validLease(l.slots,l.asids)) return -129;
    // A cold invalid entry may have reset type TRANSLATE or BYPASS.
    // Transition ONLY our three invalid entries to FAULT before any valid
    // SMR. Never issue a bypass write, global reset or fault clear.
    const uint32_t want=(ctl&~9u)|0x406u|(exids?8u:0u);
    if (preserved && ctl!=want) return -130;
    for (auto slot:l.slots) {
        uint32_t old=0,smr=0;
        if (!rd(0x800+4*slot,smr) || smr || !rd(0xc00+4*slot,old) ||
            old!=route[slot] || (old!=fault && !set(0xc00+4*slot,fault))) return -131;
    }
    if ((ctl!=want && !set(0,want)) || !rd(0x48,fsr) || fsr) return -132;
    for (unsigned i=0;i<10;++i) {
        uint32_t a=0,b=0;
        if ((preserved&(1u<<i)) && (!rd(0x800+4*i,a) || !rd(0xc00+4*i,b) ||
                                   a!=match[i] || b!=route[i])) return -133;
    }
    gaokun_gpu_log("MMU slots=%u,%u,%u mask=c00 CB=0,1 asid=%u,%u PA=36 CR0=%x",
                   l.slots[0],l.slots[1],l.slots[2],l.asids[0],l.asids[1],want);
    return 0;
}

void worker(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-a690");
    IOService *platform=IOService::getPlatform();
    auto *service=new IOService;
    auto *list=OSArray::withCapacity(10);
    bool ready=platform && service && list && service->init();
    for (unsigned i=0;ready && i<10;++i) {
        const auto &w=i<8?windows[i]:i==8?commandDb:zapRegion;
        auto *md=IODeviceMemory::withRange(w.pa,w.size);
        ready=md && list->setObject(md);
        OSSafeReleaseNULL(md);
    }
    if (ready) {
        service->setName("GaokunSC8280XPGpu");
        service->setDeviceMemory(list);
        ready=service->getDeviceMemoryCount()==10 && service->attach(platform);
    }
    OSSafeReleaseNULL(list);
    if (!ready) {
        OSSafeReleaseNULL(service);
        gaokun_gpu_log("provider failed before ownership");
    } else {
        state.provider=service;
        const ColdHandoff handoff{acquire,resolve,alive,quiet};
        gaokun_gpu_log("provider attached, starting DRV2 claim");
        const auto rc=startColdProvider(*service,handoff);
        armcpu_gaokun_gpu_seal();
        gaokun_gpu_log("provider result=%u",unsigned(rc));
    }
    IOLockLock(startupLock);
    startupDone=true;
    IOLockWakeup(startupLock,&startupDone,true);
    IOLockUnlock(startupLock);
    thread_terminate(current_thread());
}
}
void launchNativeGpu() {
    unsigned enabled=0;
    if (!GK_BOOT_ARG("gaokun-a690-cold",&enabled,sizeof(enabled)) || enabled!=1 ||
        __atomic_exchange_n(&state.tried,1u,__ATOMIC_ACQ_REL)) return;
    startupLock=IOLockAlloc();
    if(!startupLock)return;
    thread_t task=nullptr;
    if(kernel_thread_start(worker,nullptr,&task)!=KERN_SUCCESS) {
        gaokun_gpu_log("worker unavailable");
        return;
    }
    thread_deallocate(task);
    // The PID 1 exec hook must not race IOKit discovery. Run on a kernel
    // stack, and wait without holding any provider or storage lock.
    uint64_t deadline=0;
    clock_interval_to_deadline(30,NSEC_PER_SEC,&deadline);
    IOLockLock(startupLock);
    while(!startupDone && IOLockSleepDeadline(startupLock,&startupDone,deadline,THREAD_UNINT)==THREAD_AWAKENED) {}
    bool finished=startupDone;
    IOLockUnlock(startupLock);
    if(!finished)gaokun_gpu_log("startup deadline expired");

}
}
extern "C" void gaokun_gpu_launch(void) { gaokun::launchNativeGpu(); }
