// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP internal USB MP only. Use the original AppleUSBXHCI and
// IOUSBHostHIDDevice report path. Do not touch the two Type-C controllers,
// QSCRATCH roles, the apps SMMU, HID report data or input service vtables.
#include <IOKit/IOLib.h>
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

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
IOReturn armcpu_spi_attach(uint32_t,bool,void (*)(void *),void *,uint32_t *,uint64_t *);
IOReturn armcpu_spi_mask(uint32_t,bool);
void gaokun_cover_classes(void) __asm__("__GLOBAL__sub_I_GaokunCover.cpp");
void gaokun_cover_start(void);
}
namespace {
constexpr unsigned irq=165;
constexpr unsigned host=0xa400000;
struct Regs {
    IOMemoryMap *map=nullptr;
    ~Regs(){OSSafeReleaseNULL(map);}
    bool open(unsigned pa, unsigned size) {
        auto *md=IODeviceMemory::withRange(pa,size);
        if (!md) return false;
        map=md->map(kIOMapAnywhere|kIOMapInhibitCache);
        md->release();
        return map && map->getVirtualAddress() && map->getLength()==size && map->getPhysicalAddress()==pa;
    }
    unsigned read(unsigned off) const {
        if (!map || (off&3) || off+4>map->getLength()) return UINT32_MAX;
        auto n=*reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress()+off);
        __asm__ volatile("dsb ld" ::: "memory");
        return n;
    }
};
bool checkHost() {
    Regs gcc,core;
    if (!gcc.open(0x1ab000,0x1000)) return false;
    const unsigned gdsc=gcc.read(4),master=gcc.read(16);
    IOLog("GK3Cover: internal gdsc=%x master=%x\n",gdsc,master);
    if (gdsc==UINT32_MAX || !(gdsc>>31) || (master>>31) || !(master&1)) return false;
    if (!core.open(host,0xd000)) return false;
    const unsigned ctl=core.read(0xc110),version=core.read(0xc120);
    const unsigned len=core.read(0)&255,params=core.read(4);
    if (ctl==UINT32_MAX || ((ctl>>12)&3)!=1 || version==UINT32_MAX || !version ||
        len<0x20 || len>0x80 || len%4 || params==UINT32_MAX || (params>>24)<3) return false;
    const unsigned cmd=core.read(len),sts=core.read(len+4),port=core.read(len+0x420);
    IOLog("GK3Cover: id=%x cap=%x ports=%u cmd=%x sts=%x port3=%x\n",
          version,len,params>>24,cmd,sts,port);
    // No controller takeover with an existing command ring or DCBAA.
    return !(cmd&7) && (sts&1) && !(sts&0x1c14) && port!=UINT32_MAX && (port&1) &&
        !(core.read(len+0x18)&~0x3fu) && !core.read(len+0x1c) &&
        !core.read(len+0x30) && !core.read(len+0x34);
}
}

class GaokunCoverNub final : public IOService {
    OSDeclareDefaultStructors(GaokunCoverNub)
    enum : unsigned { Empty,Installing,Masked,Live,Stopping };
    unsigned state=Empty,inside=0;
    bool installed=false;
    OSObject *target=nullptr;
    IOInterruptAction action=nullptr;
    void *ref=nullptr;
    bool change(unsigned from,unsigned to) {
        return __atomic_compare_exchange_n(&state,&from,to,false,__ATOMIC_SEQ_CST,__ATOMIC_SEQ_CST);
    }
    static void handle(void *context) {
        auto *self=static_cast<GaokunCoverNub *>(context);
        __atomic_add_fetch(&self->inside,1u,__ATOMIC_SEQ_CST);
        if (__atomic_load_n(&self->state,__ATOMIC_SEQ_CST)==Live)
            self->action(self->target,self->ref,self,0);
        else (void)armcpu_spi_mask(irq,true);
        __atomic_sub_fetch(&self->inside,1u,__ATOMIC_SEQ_CST);
    }
public:
    IOReturn getInterruptType(int source,int *type) override {
        if (source || !type) return kIOReturnNoInterrupt;
        *type=kIOInterruptTypeLevel;
        return kIOReturnSuccess;
    }
    IOReturn registerInterrupt(int source,OSObject *owner,IOInterruptAction handler,void *arg) override {
        if (source || !owner || !handler) return kIOReturnNoInterrupt;
        if (!change(Empty,Installing)) return kIOReturnExclusiveAccess;
        if (!installed) {
            // ArmCpu keeps its handler until shutdown, so pin this nub first.
            retain();
            uint32_t readback=0;
            uint64_t router=0;
            IOReturn rc=armcpu_spi_attach(irq,false,handle,this,&readback,&router);
            if (rc || (readback&6)!=2 || armcpu_spi_mask(irq,true)) {
                __atomic_store_n(&state,Stopping,__ATOMIC_RELEASE);
                return kIOReturnNoResources;
            }
            installed=true;
        }
        target=owner; action=handler; ref=arg;
        __atomic_store_n(&state,Masked,__ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
    IOReturn enableInterrupt(int source) override {
        if (source) return kIOReturnNoInterrupt;
        if (!change(Masked,Live) && __atomic_load_n(&state,__ATOMIC_ACQUIRE)!=Live) return kIOReturnNotReady;
        return armcpu_spi_mask(irq,false);
    }
    IOReturn disableInterrupt(int source) override {
        if (source) return kIOReturnNoInterrupt;
        if (!change(Live,Masked) && __atomic_load_n(&state,__ATOMIC_ACQUIRE)!=Masked) return kIOReturnNotReady;
        return armcpu_spi_mask(irq,true);
    }
    IOReturn unregisterInterrupt(int source) override {
        if (source) return kIOReturnNoInterrupt;
        if (!change(Masked,Stopping) && !change(Live,Stopping)) return kIOReturnNotReady;
        if (armcpu_spi_mask(irq,true)) return kIOReturnNotReady;
        // An outstanding callback must finish before the owner can be freed.
        if (__atomic_load_n(&inside,__ATOMIC_SEQ_CST)) {
            __atomic_store_n(&state,Masked,__ATOMIC_RELEASE);
            return kIOReturnBusy;
        }
        target=nullptr; action=nullptr; ref=nullptr;
        __atomic_store_n(&state,Empty,__ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
};
OSDefineMetaClassAndStructors(GaokunCoverNub,IOService)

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
    if (!checkHost()) return false;
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOUSBHostFamily");
    IOService::publishResource("GaokunUSBReady");
    auto *query=IOService::serviceMatching("AppleUSBHostResources");
    auto *resources=query?IOService::waitForMatchingService(query,5000000000ULL):nullptr;
    OSSafeReleaseNULL(query);
    if (!resources) return false;
    resources->release();
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.AppleUSBXHCI");
    auto *sym=OSSymbol::withCString("AppleUSBXHCI");
    auto *parent=sym?OSMetaClass::getMetaClassWithName(sym):nullptr;
    OSSafeReleaseNULL(sym);
    if (!parent || parent->getClassSize()!=sizeof(AppleUSBXHCI)) return false;
    auto *h=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!h) return false;
    gaokun_cover_classes();
    if (OSMetaClass::postModLoad(h)) return false;
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.usb.IOUSBHostHIDDevice");
    (void)OSKextLoadKextWithIdentifier("com.apple.driver.AppleHIDKeyboard");
    auto *nub=OSTypeAlloc(GaokunCoverNub);
    auto *ranges=OSArray::withCapacity(1);
    auto *window=IODeviceMemory::withRange(host,0x8000);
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
    // Recheck immediately before handing over. Keep the owner pinned
    // after starting the host even if the controller reports failure.
    return checkHost() && hc->start(nub);
}
void worker(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-cover");
    IOLog("GK3Cover: host start=%d\n",publish());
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
}
