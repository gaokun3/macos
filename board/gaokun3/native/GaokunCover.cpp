// SPDX-License-Identifier: BSD-2-Clause-Patent
// Internal MP only. The Apple host retains its DMA allocator. Bind the
// two 12d1:10b8 HID interfaces before generic matching, without altering
// system vtables, USB-C roles or the firmware APPS SMMU route.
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
constexpr unsigned host=0xa400000;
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
       !hw.core.open(host,0xd000)||!hw.clocked(gkusb::mp,mask))return false;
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
            if (rc || (readback&6)!=0) {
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
    hc->setProperty("kUSBRemoteWakeOverride",false);
    hc->setProperty("kUSBHostDevicePropertyRemoteWakeOverride",false);
    stage(3);
    if(int rc=gkusb::prepareCoverHost()){stage(-3,rc);return false;}
    stage(4);
    // Recheck immediately before handing over. Keep the owner pinned
    // after starting the host even if the controller reports failure.
    return checkHost() && hc->start(nub);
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

extern "C" void gaokun_cover_sample(char *row,size_t length) {
    const int step=__atomic_load_n(&phase,__ATOMIC_ACQUIRE);
    snprintf(row,length,"COVER stage=%d rc=%d irq=%llu",step,__atomic_load_n(&reason,__ATOMIC_ACQUIRE),
            step>=4?(unsigned long long)armcpu_spi_count(irq):0ULL);
}
