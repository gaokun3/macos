// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal MP only. The Apple host retains its DMA allocator. Bind the
// two 12d1:10b8 HID interfaces before generic matching, without altering
// system vtables, USB-C roles or the firmware APPS SMMU route.
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <machine/machine_routines.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include "OriginalUsbXhciABI.h"
#include "GaokunUsb.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
IOReturn armcpu_spi_attach(uint32_t,bool,void (*)(void *),void *,uint32_t *,uint64_t *);
IOReturn armcpu_spi_mask(uint32_t,bool);
void gaokun_cover_classes(void) __asm__("__GLOBAL__sub_I_GaokunCover.cpp");
bool gaokun_cover_bind(void);
uint64_t armcpu_spi_count(uint32_t);
void gaokun_usb_checkpoint(void);
}
namespace {
constexpr unsigned irq=165;
constexpr unsigned mpBase=0xa400000;
// The only registered source may be the shared primary. A real SPI
// then justifies a call even if IMAN.IP cleared before the read.
constexpr unsigned irqTargets(unsigned registered,unsigned enabled,unsigned pending,bool poll) {
    const unsigned observed=pending&(poll?6u:7u);
    if(registered==1u && (!poll || observed))return enabled&1u;
    return registered&enabled&observed;
}
static_assert(irqTargets(1,1,0,false)==1 && irqTargets(1,1,0,true)==0);
static_assert(irqTargets(1,1,2,true)==1 && irqTargets(1,1,1,true)==0);
static_assert(irqTargets(1,0,0,false)==0 && irqTargets(7,7,0,false)==0);
static_assert(irqTargets(7,5,7,false)==5 && irqTargets(7,7,7,true)==6);
static_assert(irqTargets(2,2,0,false)==0 && irqTargets(2,2,2,false)==2);
int phase,reason;
void stage(int p,int rc=0) {
    __atomic_store_n(&reason,rc,__ATOMIC_RELEASE);
    __atomic_store_n(&phase,p,__ATOMIC_RELEASE);
    gaokun_usb_log("cover stage=%d rc=%d",p,rc);
    gaokun_usb_checkpoint();
}
bool checkHost() {
    gkusb::Controller hw;
    unsigned mask=0;
    if(!hw.gcc.open(0x100000,0xac000)||!hw.clocked(gkusb::mp,mask)||
       !hw.core.open(mpBase,0xd000)||!hw.clocked(gkusb::mp,mask))return false;
    auto &c=hw.core;
    if(c.read(0xc120)!=0x33313130 || (c.read(0xc110)&0x3800)!=0x1000 ||
       c.read(0)!=0x01100020 || c.read(4)!=0x06000340 || c.read(16)!=gkusb::mp.hcc ||
       (c.read((gkusb::mp.hcc>>16)*4)&0x010100ff)!=0x01000001 ||
       (c.read(gkusb::cmd)&15) || (c.read(gkusb::sts)&(1|gkusb::fatal))!=1 ||
       (c.readPair(gkusb::crcr)&~1ull) || c.readPair(gkusb::dcbaa))return false;
    for(unsigned i=0;i<3;i++) {
        const unsigned off=i*32;
        if((c.read(gkusb::iman+off)&3)||(c.read(gkusb::erstsz+off)&65535)||
           c.readPair(gkusb::erstba+off)||(c.readPair(gkusb::erdp+off)&~15ull))return false;
    }
    return true;
}
}

// SC8280XP MP: three xHCI interrupters (#6129 HCS1=0x06000340),
// one level SPI. Never broadcast or invoke an action under the lock.
class GaokunCoverNub final:public IOService {
    OSDeclareDefaultStructors(GaokunCoverNub)
    static constexpr unsigned vectors=3;
    struct Slot {
        IOInterruptAction action;
        OSObject *target;
        void *ref;
        unsigned inside;
        bool enabled;
    };
    Slot slots[vectors]{};
    IOSimpleLock *lock=nullptr;
    gkusb::Controller view;
    unsigned enabled=0,registered=0,unhandled=0,dispatched=0,secondary=0;
    unsigned spurious=0,fallback=0;
    uint8_t running=0,dispatching=0;
    static bool valid(int src){return src>=0 && unsigned(src)<vectors;}
    void fire(bool poll) {
        if(!__atomic_load_n(&running,__ATOMIC_ACQUIRE))return;
        // Do not lose a hardware interrupt that preempts an IM1/2 poll.
        // The poller hands off to one coalesced real pass, without spinning.
        constexpr uint8_t idle=0,hardware=1,polling=2;
        if(poll) {
            uint8_t expected=idle;
            if(!__atomic_compare_exchange_n(&dispatching,&expected,polling,false,
                                            __ATOMIC_ACQUIRE,__ATOMIC_RELAXED))return;
            dispatchPass(true);
            expected=polling;
            if(__atomic_compare_exchange_n(&dispatching,&expected,idle,false,
                                            __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE))return;
        } else if(__atomic_exchange_n(&dispatching,hardware,__ATOMIC_ACQ_REL)!=idle)return;
        if(__atomic_load_n(&running,__ATOMIC_ACQUIRE))dispatchPass(false);
        __atomic_store_n(&dispatching,idle,__ATOMIC_RELEASE);
    }
    void dispatchPass(bool poll) {
        unsigned pending=0;
        for(unsigned i=poll?1:0;i<vectors;++i) {
            const auto v=view.core.read(gkusb::iman+32*i);
            if(v!=UINT32_MAX && (v&3)==3)pending|=1u<<i;
        }
        if(poll && !pending)return;
        auto prev=IOSimpleLockLockDisableInterrupt(lock);
        const unsigned targets=irqTargets(registered,enabled,pending,poll);
        if(!poll && !pending)++spurious;
        if(!poll && !targets) {
            ++unhandled;
            // An empty IMAN sample is not grounds to disable a live SPI.
            if(!(registered&enabled))(void)armcpu_spi_mask(irq,true);
        }
        for(unsigned i=0;i<vectors;i++) {
            if(!(targets&(1u<<i)))continue;
            Slot &slot=slots[i];
            if(!slot.enabled || !slot.action)continue;
            if(!poll && !pending)++fallback;
            ++slot.inside;
            const Slot cb=slot;
            IOSimpleLockUnlockEnableInterrupt(lock,prev);
            cb.action(cb.target,cb.ref,this,int(i));
            prev=IOSimpleLockLockDisableInterrupt(lock);
            --slot.inside;
            if(poll)++secondary;
            ++dispatched;
        }
        IOSimpleLockUnlockEnableInterrupt(lock,prev);
    }
    static void handle(void *p){static_cast<GaokunCoverNub *>(p)->fire(false);}
    static void scanSecondaries(void *p,wait_result_t) {
        // R35 imWatcherThread: only IM0 is routed to the SPI on this MP.
        // IM1/2 are checked for enabled pending events, never cleared here.
        auto *self=static_cast<GaokunCoverNub *>(p);
        thread_set_thread_name(current_thread(),"gaokun-mp-events");
        while(__atomic_load_n(&self->running,__ATOMIC_ACQUIRE)) {
            IOSleep(2);
            if(!__atomic_load_n(&self->running,__ATOMIC_ACQUIRE))break;
            unsigned clocks=0;
            if(!self->view.clocked(gkusb::mp,clocks))break;
            auto intr=ml_set_interrupts_enabled(false);
            self->fire(true);
            ml_set_interrupts_enabled(intr);
        }
        thread_terminate(current_thread());
    }
    IOReturn update(int src,bool on,bool remove) {
        if(!valid(src)||!lock)return kIOReturnNoInterrupt;
        auto prev=IOSimpleLockLockDisableInterrupt(lock);
        Slot &s=slots[src];
        IOReturn rc=kIOReturnSuccess;
        if(!s.action)rc=kIOReturnNoInterrupt;
        else {
            s.enabled=on;
            if(on)enabled|=1u<<src;
            else enabled&=~(1u<<src);
            if(src==0)rc=armcpu_spi_mask(irq,!on);
            if(remove) {
                if(s.inside)rc=kIOReturnBusy;
                else {s={};registered&=~(1u<<src);}
            }
        }
        IOSimpleLockUnlockEnableInterrupt(lock,prev);
        return rc;
    }
public:
    bool prepare() {
        lock=IOSimpleLockAlloc();
        if(!lock || !view.gcc.open(0x100000,0xac000) || !view.core.open(mpBase,0xd000))return false;
        // ArmCpu stores the context for the platform lifetime.
        retain();
        uint32_t bits=0;uint64_t route=0;
        if(armcpu_spi_attach(irq,false,handle,this,&bits,&route) || (bits&6))return false;
        __atomic_store_n(&running,1u,__ATOMIC_RELEASE);
        thread_t thread=nullptr;
        if(kernel_thread_start(scanSecondaries,this,&thread)!=KERN_SUCCESS){quiesce();return false;}
        thread_deallocate(thread);
        return true;
    }
    void quiesce() {
        __atomic_store_n(&running,0u,__ATOMIC_RELEASE);
        (void)armcpu_spi_mask(irq,true);
    }
    IOReturn getInterruptType(int src,int *type) override {
        if(!valid(src)||!type)return kIOReturnNoInterrupt;
        *type=kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int src,OSObject *owner,IOInterruptAction action,void *ref) override {
        if(!lock || !valid(src) || !owner || !action)return kIOReturnNoInterrupt;
        auto prev=IOSimpleLockLockDisableInterrupt(lock);
        const bool used=slots[src].action!=nullptr;
        if(!used){slots[src]={action,owner,ref,0,false};registered|=1u<<src;}
        IOSimpleLockUnlockEnableInterrupt(lock,prev);
        return used?kIOReturnExclusiveAccess:kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int src) override {return update(src,true,false);}
    IOReturn disableInterrupt(int src) override {return update(src,false,false);}
    IOReturn unregisterInterrupt(int src) override {return update(src,false,true);}
    void sample(char (*rows)[96],int step) {
        unsigned clocks=0;
        const bool live=__atomic_load_n(&running,__ATOMIC_ACQUIRE) && view.clocked(gkusb::mp,clocks);
        unsigned ps=live?view.core.read(gkusb::portsc(3)):UINT32_MAX;
        auto prev=IOSimpleLockLockDisableInterrupt(lock);
        unsigned mask=registered,active=enabled,hits=dispatched,extra=secondary;
        unsigned empty=spurious,forced=fallback,miss=unhandled;
        IOSimpleLockUnlockEnableInterrupt(lock,prev);
        snprintf(rows[0],96,"COVER stage=%d rc=0 irq=%llu reg=%u en=%u hits=%u port=%x",step,
                 (unsigned long long)armcpu_spi_count(irq),mask,active,hits,ps);
        snprintf(rows[1],96,"COVER sec=%u spurious=%u fallback=%u unhandled=%u",extra,empty,forced,miss);
    }
};
OSDefineMetaClassAndStructors(GaokunCoverNub,IOService)
static GaokunCoverNub *liveNub;

class GaokunCoverHost final : public AppleUSBXHCI {
    OSDeclareDefaultStructors(GaokunCoverHost)
public:
    uint32_t XHCI_DESIRED_POWER() override {return 3;}
    uint64_t XHCI_READ64(void *base,uint32_t offset) override {
        auto *p=reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base)+offset);
        const uint32_t low=p[0],high=p[1];
        __asm__ volatile("dsb ld" ::: "memory");
        return (uint64_t(high)<<32)|low;
    }
    void XHCI_WRITE64(void *base,uint32_t offset,uint64_t value) override {
        auto *p=reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(base)+offset);
        p[1]=uint32_t(value>>32);
        __asm__ volatile("dsb sy" ::: "memory");
        p[0]=uint32_t(value);
        __asm__ volatile("dsb sy" ::: "memory");
    }
};
OSDefineMetaClassAndStructors(GaokunCoverHost,AppleUSBXHCI)

namespace {
bool publish() {
    stage(1);
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBHostFamily");

    auto *query=IOService::serviceMatching("AppleUSBHostResources");
    auto *resources=query?IOService::waitForMatchingService(query,5000000000ULL):nullptr;
    OSSafeReleaseNULL(query);
    if (!resources) {stage(-1,-201);return false;}
    resources->release();
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    auto *sym=OSSymbol::withCString("AppleUSBXHCI");
    auto *parent=sym?OSMetaClass::getMetaClassWithName(sym):nullptr;
    OSSafeReleaseNULL(sym);
    if (!parent || parent->getClassSize()!=sizeof(AppleUSBXHCI)) {stage(-1,-202);return false;}
    auto *h=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!h) return false;
    gaokun_cover_classes();
    if (OSMetaClass::postModLoad(h)) return false;
    stage(2);
    if(!gaokun_cover_bind())return false;
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBHub");
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBHostCompositeDevice");
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.IOUSBHostHIDDevice");
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.AppleHIDKeyboard");
    auto *nub=OSTypeAlloc(GaokunCoverNub);
    auto *ranges=OSArray::withCapacity(1);
    auto *window=IODeviceMemory::withRange(mpBase,0x8000);
    const unsigned bus=3;
    auto *number=OSData::withBytes(&bus,sizeof(bus));
    bool ready=nub && ranges && window && number && nub->init() &&
        ranges->setObject(window) && nub->setProperty("bus-number",number);
    if (ready) {
        nub->setName("usb2-mp");
        nub->setDeviceMemory(ranges);
        ready=nub->attach(IOService::getPlatform());
    }
    OSSafeReleaseNULL(window); OSSafeReleaseNULL(ranges); OSSafeReleaseNULL(number);
    if (!ready) {OSSafeReleaseNULL(nub);return false;}
    auto *hc=OSTypeAlloc(GaokunCoverHost);
    if (!hc || !hc->init() || !hc->attach(nub)) {OSSafeReleaseNULL(hc);return false;}
    hc->setProperty("kUSBRemoteWakeOverride",false);
    hc->setProperty("kUSBHostDevicePropertyRemoteWakeOverride",false);
    stage(3);
    if(int rc=gkusb::prepareCoverHost()){stage(-3,rc);return false;}
    stage(4);
    // Recheck immediately before handing over. Keep the owner pinned
    // after starting the host even if the controller reports failure.
    if(!checkHost()) {stage(-4,-204);return false;}
    if(!nub->prepare()) {stage(-4,-205);return false;}
    __atomic_store_n(&liveNub,nub,__ATOMIC_RELEASE);
    if(!hc->start(nub)) {nub->quiesce();stage(-4,-206);return false;}
    return true;
}
void worker(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-cover");
    if(publish())stage(5);
    else {
        int last=__atomic_load_n(&phase,__ATOMIC_ACQUIRE);
        if(last>=0)stage(-last,-1);
    }
    thread_terminate(current_thread());
}
}
extern "C" void gaokun_cover_start(void) {
    static unsigned once;
    unsigned enabled=0;
    if (!PE_parse_boot_argn("gaokun-cover",&enabled,sizeof(enabled)) || enabled!=1 ||
        __atomic_exchange_n(&once,1u,__ATOMIC_ACQ_REL)) return;
    thread_t thread=nullptr;
    if (kernel_thread_start(worker,nullptr,&thread)==KERN_SUCCESS) thread_deallocate(thread);
    else stage(-1,-203);
}

extern "C" void gaokun_cover_sample(char (*rows)[96]) {
    const int step=__atomic_load_n(&phase,__ATOMIC_ACQUIRE);
    auto *n=__atomic_load_n(&liveNub,__ATOMIC_ACQUIRE);
    if(n && step>=4){n->sample(rows,step);return;}
    rows[1][0]=0;
    snprintf(rows[0],96,"COVER stage=%d rc=%d irq=%llu",step,__atomic_load_n(&reason,__ATOMIC_ACQUIRE),
            step>=4?(unsigned long long)armcpu_spi_count(irq):0ULL);
}
