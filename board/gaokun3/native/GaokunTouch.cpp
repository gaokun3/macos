// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gaokun3 HX83121A. Transport comes from the pinned GaokunR3Support driver.
// One kernel thread owns the I2C transfers, contact accumulator and HID sink.
#include "OriginalHidDeviceABI.h"
#include "GaokunTouchPointer.h"
#include "GaokunTouchReset.h"
#include "GaokunTouchStats.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/c++/OSKext.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#include "GaokunGeni.inc"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void gaokun_touch_init_class(void) __asm__("__GLOBAL__sub_I_GaokunTouch.cpp");
void gaokun_touch_start(void);
void gaokun_input_activity(void);
}
GaokunTouchStats gTouch{};
class GaokunTouch : public IOHIDDevice {
    OSDeclareDefaultStructors(GaokunTouch)
    gaokun::TouchPointer pointer;
    IONotifier *notification=nullptr;
    uint8_t last=0;
    static bool published(void *target,void *,IOService *event,IONotifier *) {
        auto *self=static_cast<GaokunTouch *>(target);
        for (auto *p=event->getProvider();p;p=p->getProvider()) {
            if (p!=self) continue;
            GaokunTouchStats::set(gTouch.matched,1);
            IOLog("GK3Touch: event service attached\n");
            break;
        }
        return true;
    }
    bool send(const uint8_t *bytes,unsigned n) {
        auto *buf=IOBufferMemoryDescriptor::withBytes(bytes,n,kIODirectionNone);
        IOReturn rc=buf?handleReport(buf,kIOHIDReportTypeInput,0):kIOReturnNoMemory;
        OSSafeReleaseNULL(buf);
        if (rc!=kIOReturnSuccess) {
            GaokunTouchStats::set(gTouch.lastError,uint32_t(rc));
            GaokunTouchStats::bump(gTouch.hidErrors);
            return false;
        }
        if ((bytes[0]&1) && !(last&1)) GaokunTouchStats::bump(gTouch.down);
        if (!(bytes[0]&1) && (last&1)) GaokunTouchStats::bump(gTouch.up);
        last=bytes[0];
        GaokunTouchStats::bump(gTouch.reports);
        return true;
    }
public:
    OSString *newTransportString() const override { return OSString::withCString("Virtual"); }
    OSString *newProductString() const override { return OSString::withCString("Gaokun3 Touch Pointer"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x4858,32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0x121a,32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x4004f,32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(1,32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(2,32); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        const auto &mouse=pianotouch::kTouchDescriptorDefault;
        *out=IOBufferMemoryDescriptor::withBytes(mouse.bytes,mouse.length,kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        pointer.configure(true);
        setProperty("Built-In",true);
        setProperty("HIDDefaultBehavior",true);
        if (auto *match=IOService::serviceMatching("IOHIDEventService")) {
            notification=IOService::addMatchingNotification(gIOFirstPublishNotification,match,published,this,nullptr);
            match->release();
        }
        if (!IOHIDDevice::start(provider)) {
            if (notification) {notification->remove(); notification=nullptr;}
            return false;
        }
        GaokunTouchStats::set(gTouch.ready,1);
        return true;
    }
    void stop(IOService *provider) override {
        GaokunTouchStats::set(gTouch.ready,0);
        if (notification) {notification->remove(); notification=nullptr;}
        IOHIDDevice::stop(provider);
    }
    void frame(unsigned count,const int *ids,const int *xs,const int *ys,bool cancel) {
        uint64_t ns=0;
        absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
        if (!cancel) gaokun_input_activity();
        pointer.frame(count,ids,xs,ys,ns/1000000,cancel,
            [this](const uint8_t *b,unsigned len) {return send(b,len);});
    }
};
OSDefineMetaClassAndStructors(GaokunTouch,IOHIDDevice)

namespace {
GaokunTouch *publishHid() {
    int load=OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    auto *sym=OSSymbol::withCString("IOHIDDevice");
    auto *meta=sym?OSMetaClass::getMetaClassWithName(sym):nullptr;
    OSSafeReleaseNULL(sym);
    if (!meta || meta->getClassSize()!=sizeof(IOHIDDevice)) {
        IOLog("GK3Touch: IOHIDDevice unavailable load=%x\n",load);
        return nullptr;
    }
    (void)OSKext::loadKextWithIdentifier("com.apple.iokit.IOHIDEventDriver",true,false,
                                         kOSKextExcludeNone,kOSKextExcludeNone,nullptr);
    auto *query=IOService::serviceMatching("IOHIDResource");
    auto *provider=query?IOService::waitForMatchingService(query,5000000000ULL):nullptr;
    OSSafeReleaseNULL(query);
    if (!provider) return nullptr;
    auto *h=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    GaokunTouch *touch=nullptr;
    if (h) {
        gaokun_touch_init_class();
        if (!OSMetaClass::postModLoad(h)) touch=OSTypeAlloc(GaokunTouch);
    }
    bool attached=touch && touch->init() && touch->attach(provider);
    if (!attached || !touch->start(provider)) {
        if (attached) touch->detach(provider);
        OSSafeReleaseNULL(touch);
    }
    provider->release();
    return touch;
}

bool configurePanel() {
    if (!g_i2c.init(g_touch_diag,sizeof(g_touch_diag))) return false;
    uint8_t reg[2]={uint8_t(kHidDescReg),uint8_t(kHidDescReg>>8)};
    auto &h=g_hidDesc;
    int rc=g_i2c.writeRead(kTouchAddr,reg,2,reinterpret_cast<uint8_t *>(&h),sizeof(h));
    if (rc || h.wHIDDescLength!=30 || h.wVendorID!=0x4858 || h.wProductID!=0x121a ||
        h.wMaxInputLength!=44 || h.wReportDescLength!=712 || h.wCommandRegister!=5) {
        IOLog("GK3Touch: unexpected panel rc=%d vid=%x pid=%x max=%u descriptor=%u\n",
              rc,h.wVendorID,h.wProductID,h.wMaxInputLength,h.wReportDescLength);
        return false;
    }
    const auto reset=gaokun::resetHid(g_i2c,kTouchAddr,h.wCommandRegister,h.wMaxInputLength,
                                     [](unsigned ms){ IOSleep(ms); });
    IOLog("GK3Touch: HX83121A power=%d reset=%d ack=%d read=%d wake=%d\n",
          reset.power,reset.reset,reset.ack,reset.read,reset.wake);
    if (!reset.ack || reset.power || reset.reset || reset.read || reset.wake) return false;
    uint8_t descriptor[712];
    reg[0]=uint8_t(h.wReportDescRegister);
    reg[1]=uint8_t(h.wReportDescRegister>>8);
    if (g_i2c.writeRead(kTouchAddr,reg,2,descriptor,sizeof(descriptor)) ||
        !parseTouchReportDescriptor(descriptor,sizeof(descriptor),g_layout)) return false;
    const auto &t=g_layout;
    IOLog("GK3Touch: rid=%u bytes=%u slots=%u\n",t.reportId,t.reportBytes,t.slotCount);
    return t.reportId==1 && t.reportBytes==42 && t.slotCount==5 &&
           t.slots[0].x.maxVal==4096 && t.slots[0].y.maxVal==4096 && !t.contactCount.valid;
}

void poll(GaokunTouch *touch) {
    uint8_t data[44];
    bool active=false;
    while (GaokunTouchStats::get(gTouch.ready)) {
        GaokunTouchStats::bump(gTouch.polls);
        if (!g_i2c.intLow()) { IOSleep(4); continue; }
        GaokunTouchStats::bump(gTouch.low);
        const int rc=g_i2c.xferRead(kTouchAddr,data,sizeof(data));
        if (rc || (data[0] | (unsigned(data[1])<<8))!=sizeof(data)) {
            GaokunTouchStats::bump(rc?gTouch.ioErrors:gTouch.badLength);
            if (active) touch->frame(0,nullptr,nullptr,nullptr,true);
            active=false;
            if (rc) IOSleep(4);
            continue;
        }
        if (data[2]!=g_layout.reportId) {GaokunTouchStats::bump(gTouch.otherId);continue;}
        GaokunTouchStats::bump(gTouch.packets);
        const uint8_t *body=data+3;
        int ids[5],xs[5],ys[5];
        unsigned n=0;
        for (unsigned i=0;i<5;++i) {
            const auto &f=g_layout.slots[i];
            auto get=[&](const BitField &field){return extractBits(body,41,field);};
            if (!get(f.tip) || (f.conf.valid && !get(f.conf))) continue;
            ids[n]=f.id.valid?int(get(f.id)):int(i);
            gaokun::orient(3,get(f.x),get(f.y),f.x.maxVal,f.y.maxVal,xs[n],ys[n]);
            ++n;
        }
        if (n) GaokunTouchStats::bump(gTouch.contacts);
        if (n || active) touch->frame(n,ids,xs,ys,false);
        active=n!=0;
    }
}
void start(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-touch");
    if (configurePanel()) {
        auto *device=publishHid();
        if (device) {
            IOLog("GK3Touch: absolute HID ready display=2560x1600\n");
            poll(device);
            device->release();
        } else IOLog("GK3Touch: HID registration failed\n");
    } else IOLog("GK3Touch: controller unavailable\n");
    thread_terminate(current_thread());
}
}
extern "C" void gaokun_touch_start(void) {
    unsigned enabled=0;
    if (!PE_parse_boot_argn("gaokun-touch",&enabled,sizeof(enabled)) || enabled!=1) return;
    thread_t thread=nullptr;
    if (kernel_thread_start(start,nullptr,&thread)==KERN_SUCCESS) thread_deallocate(thread);
}
