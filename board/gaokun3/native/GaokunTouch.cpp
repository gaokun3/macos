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
#if GK3_NATIVE_TOUCH
#include "GaokunDigitizer.h"
#endif
#if GK3_SPI
#include "Himax/GaokunSpi.h"
#endif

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
#if GK3_NATIVE_TOUCH
    gaokun::Digitizer digitizer{};
    bool native=false;
#endif
    gaokun::TouchPointer pointer;
    IONotifier *notification=nullptr;
    uint8_t last=0;
    static bool published(void *target,void *,IOService *event,IONotifier *) {
        auto *self=static_cast<GaokunTouch *>(target);
        for (auto *p=event->getProvider();p;p=p->getProvider()) {
            if (p!=self) continue;
#if GK3_NATIVE_TOUCH
            if(self->native) {
                if(auto *uuid=OSDynamicCast(OSString,self->getProperty("displayUUID"))) {
                    event->setProperty("Built-In",true);
                    event->setProperty("DisplayIntegrated",true);
                    GaokunTouchStats::set(gTouch.bound,event->setProperty("displayUUID",uuid)?1u:0u);
                }
            }
#endif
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
#if GK3_NATIVE_TOUCH
        if(native) { GaokunTouchStats::bump(gTouch.reports); return true; }
#endif
        if ((bytes[0]&1) && !(last&1)) GaokunTouchStats::bump(gTouch.down);
        if (!(bytes[0]&1) && (last&1)) GaokunTouchStats::bump(gTouch.up);
        last=bytes[0];
        GaokunTouchStats::bump(gTouch.reports);
        return true;
    }
public:
    OSString *newTransportString() const override {
#if GK3_NATIVE_TOUCH
        if(native)return OSString::withCString(gTouch.bus==2?"SPI":"I2C");
#endif
        return OSString::withCString("Virtual");
    }
    OSString *newProductString() const override {
#if GK3_NATIVE_TOUCH
        if(native)return OSString::withCString("Gaokun3 HX83121A Touch Screen");
#endif
        return OSString::withCString("Gaokun3 Touch Pointer"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x4858,32); }
    OSNumber *newProductIDNumber() const override {
#if GK3_NATIVE_TOUCH
        if(native)return OSNumber::withNumber(0x121b,32);
#endif
        return OSNumber::withNumber(0x121a,32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x4004f,32); }
    OSNumber *newPrimaryUsagePageNumber() const override {
#if GK3_NATIVE_TOUCH
        if(native)return OSNumber::withNumber(pianotouch::kPageDigitizer,32);
#endif
        return OSNumber::withNumber(1,32); }
    OSNumber *newPrimaryUsageNumber() const override {
#if GK3_NATIVE_TOUCH
        if(native)return OSNumber::withNumber(pianotouch::kUsageTouchScreen,32);
#endif
        return OSNumber::withNumber(2,32); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
#if GK3_NATIVE_TOUCH
        if(native) {
            const auto &hid=pianotouch::kScreenDescriptor;
            *out=IOBufferMemoryDescriptor::withBytes(hid.bytes,hid.length,kIODirectionNone);
            return *out?kIOReturnSuccess:kIOReturnNoMemory;
        }
#endif
        const auto &mouse=pianotouch::kTouchDescriptorDefault;
        *out=IOBufferMemoryDescriptor::withBytes(mouse.bytes,mouse.length,kIODirectionNone);
        return *out?kIOReturnSuccess:kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
        pointer.configure(true);
#if GK3_NATIVE_TOUCH
        unsigned enabled=1;
#if GK3_MAIN
        enabled=0;
        PE_parse_boot_argn("gaokun-digitizer",&enabled,sizeof(enabled));
#endif
        native=enabled==1 && gaokun::bindPanel(this);
        if(native) {
            setProperty("DisplayIntegrated",true);
            setProperty("DigitizerCollectionDispatch",true);
        }
        IOLog("GK3Touch: bus=%u native=%u display-bound=%u\n",gTouch.bus,unsigned(native),unsigned(native));
#endif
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
#if GK3_NATIVE_TOUCH
    void direct(const pianotouch::NativeContact *c,unsigned count,bool cancel) {
        digitizer.update(c,count,cancel,[this](const uint8_t *b,unsigned len){return send(b,len);});
    }
    bool isNative()const {return native;}
#endif
    void frame(unsigned count,const int *ids,const int *xs,const int *ys,bool cancel) {
        uint64_t ns=0;
        absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
        if (!cancel) gaokun_input_activity();
#if GK3_NATIVE_TOUCH
        if(native) {
            pianotouch::NativeContact c[pianotouch::kScreenSlots]{};
            if(count>pianotouch::kScreenSlots)cancel=true;
            for(unsigned i=0;i<count && !cancel;++i) {
                if(ids[i]<0 || ids[i]>=255){cancel=true;break;}
                const int x=gaokun::project(unsigned(xs[i]),30479,2560);
                const int y=gaokun::project(unsigned(ys[i]),20319,1600);
                c[i]={uint8_t(ids[i]+1),false,x,y,x,y};
            }
            direct(c,count,cancel);
            return;
        }
#endif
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
bool configurePanelWithRetry(unsigned attempts) {
    for (unsigned i = 0; i < attempts; ++i) {
        if (configurePanel()) return true;
        if (i + 1 < attempts) IOSleep(100);
    }
    return false;
}
#if GK3_SPI
// Do not publish an SPI input device merely because the ID register worked.
// First require an intact raw scan. A failed handoff restores the I2C pins.
bool runSpi() {
    if(!gaokun::openSpi())return false;
    GkContact track[10]{};
    uint16_t hdr[2]{};
    int count=gaokun::sampleSpiFirst(track,hdr);
    if(count<0) {
        IOLog("GK3Touch: rejected SPI first frame rc=%d hdr=%04x/%04x, reverting to I2C\n",
              count,hdr[0],hdr[1]);
        gaokun::closeSpi();return false;
    }
    auto *touch=publishHid();
    if(!touch) {gaokun::closeSpi();return true;}
    bool active=false;
#if GK3_MAIN
    unsigned consecutiveFailures=0;
#endif
    while(GaokunTouchStats::get(gTouch.ready)) {
        GaokunTouchStats::bump(gTouch.polls);
        if(count<0) {
            if(active)touch->frame(0,nullptr,nullptr,nullptr,true);
            active=false;
#if GK3_MAIN
            // A reset, transport loss or persistent corrupt frame must
            // leave a working input path without registering a second HID.
            if(count==-3 || ++consecutiveFailures>=3)break;
#else
            if(count==-3)break;
#endif
        } else {
#if GK3_MAIN
            consecutiveFailures=0;
#endif
            GaokunTouchStats::bump(gTouch.packets);
            if(count)GaokunTouchStats::bump(gTouch.contacts);
            if(count || active) {
                pianotouch::NativeContact native[10]{};
                int ids[10],xs[10],ys[10];
                unsigned n=0;
                for(int i=0;i<count;++i) {
                    const auto &t=track[i];
                    native[i]={uint8_t(t.id),t.palm,t.x,t.y,t.x,t.y};
                    if(!t.palm) {
                        ids[n]=t.id-1;
                        xs[n]=gaokun::project(unsigned(t.x),2559,30480);
                        ys[n++]=gaokun::project(unsigned(t.y),1599,20320);
                    }
                }
                if(touch->isNative()) {
                    gaokun_input_activity();
                    touch->direct(native,unsigned(count),false);
                } else touch->frame(n,ids,xs,ys,false);
            }
            active=count!=0;
        }
        // This software master shares the CPU with composition. Idle reads
        // are bounded; the dedicated GPI engine is a separate transport.
        IOSleep(active?1:24);
        if(!GaokunTouchStats::get(gTouch.ready))break;
        count=gaokun::sampleSpi(track);
    }
    gaokun::closeSpi();
#if GK3_MAIN
    if(GaokunTouchStats::get(gTouch.ready)) {
        GaokunTouchStats::set(gTouch.bus,1);
        const bool restored=configurePanelWithRetry(3);
        IOLog("GK3Touch: SPI fallback to I2C ready=%u\n",unsigned(restored));
        if(restored)poll(touch);
    }
#endif
    touch->release();
    return true;
}
#endif
void start(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-touch");
    unsigned i2cAttempts=1;
#if GK3_SPI
#if GK3_MAIN
    unsigned spi=0, digitizer=0, survey=0;
    PE_parse_boot_argn("gaokun-touch-spi",&spi,sizeof(spi));
    PE_parse_boot_argn("gaokun-se6-probe",&survey,sizeof(survey));
    PE_parse_boot_argn("gaokun-digitizer",&digitizer,sizeof(digitizer));
    if(spi==1 && survey==0 && digitizer==1) {
        if(runSpi()) {thread_terminate(current_thread());return;}
        i2cAttempts=3;
    }
#else
    if(runSpi()) { thread_terminate(current_thread()); return; }
    i2cAttempts=3;
#endif
#endif
#if GK3_NATIVE_TOUCH
    GaokunTouchStats::set(gTouch.bus,1);
#endif
    if (configurePanelWithRetry(i2cAttempts)) {
        auto *device=publishHid();
        if (device) {
            IOLog("GK3Touch: HID ready display=2560x1600\n");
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
