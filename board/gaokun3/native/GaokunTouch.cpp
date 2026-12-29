// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gaokun3 HX83121A. Transport comes from the pinned GaokunR3Support driver.
// One kernel thread owns the I2C transfers, contact accumulator and HID sink.
#include "GaokunBootArgs.h"
#include "OriginalHidDeviceABI.h"
#include "GaokunTouchPointer.h"
#include "GaokunTouchReset.h"
#include "GaokunTouchStats.h"
#include "GaokunLidStandby.h"
#include "../display/GaokunPanelMode.h"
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
#include "Himax/GaokunSpiRetry.h"
#include "Himax/GaokunHimaxFilter.h"
#endif

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
kern_return_t kernel_thread_start_priority(thread_continue_t, void *, integer_t, thread_t *);
void gaokun_touch_init_class(void) __asm__("__GLOBAL__sub_I_GaokunTouch.cpp");
void gaokun_touch_start(void);
void gaokun_input_activity(void);
#if GK3_MAIN
uint32_t gaokun_ec_is_lid_closed(void);
#endif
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
    IOBufferMemoryDescriptor *reportBuf=nullptr;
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
            unsigned verboseTouch=0;
            if (PE_parse_boot_argn("gaokun-verbose",&verboseTouch,sizeof(verboseTouch)) && verboseTouch==1)
                IOLog("GK3Touch: event service attached\n");
            break;
        }
        return true;
    }
    bool send(const uint8_t *bytes,unsigned n) {
        IOReturn rc=kIOReturnNoMemory;
        if (reportBuf && n<=reportBuf->getCapacity()) {
            memcpy(reportBuf->getBytesNoCopy(),bytes,n);
            reportBuf->setLength(n);
            rc=handleReport(reportBuf,kIOHIDReportTypeInput,0);
        } else {
            auto *buf=IOBufferMemoryDescriptor::withBytes(bytes,n,kIODirectionNone);
            rc=buf?handleReport(buf,kIOHIDReportTypeInput,0):kIOReturnNoMemory;
            OSSafeReleaseNULL(buf);
        }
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
#if GK3_SPI && GK3_MAIN
    // One worker owns the bus. Expose counters for live SSH checks, never coordinates.
    void reportSpi() {
        const auto get=GaokunTouchStats::get;
        const unsigned bus=get(gTouch.bus);
        setProperty("GaokunTouchTransport",bus==3?"GENI-SPI":bus==2?"GPIO-SPI":bus==1?"I2C":"offline");
        setProperty("GaokunTouchChunked",gaokun::geniTrunks());
        setProperty("GaokunTouchReadUs",get(gTouch.rawUs),32);
        setProperty("GaokunTouchScans",get(gTouch.rawOk),32);
        setProperty("GaokunTouchBad",get(gTouch.checksum),32);
        setProperty("GaokunTouchNoHeader",get(gTouch.missingHeader),32);
        setProperty("GaokunTouchNoHdrZero",get(gTouch.noHdrZero),32);
        setProperty("GaokunTouchNoHdrOnes",get(gTouch.noHdrOnes),32);
        setProperty("GaokunTouchNoHdrShift",get(gTouch.noHdrShifted),32);
        setProperty("GaokunTouchNoHdrOther",get(gTouch.noHdrOther),32);
        setProperty("GaokunTouchLastBadHdr",get(gTouch.lastBadHdr),32);
        setProperty("GaokunTouchLastShiftOff",get(gTouch.lastShiftOff),32);
        setProperty("GaokunTouchTorn",get(gTouch.torn),32);
        setProperty("GaokunTouchAligned",get(gTouch.realigned),32);
        setProperty("GaokunTouchLow",get(gTouch.low),32);
        setProperty("GaokunTouchGuardReads",get(gTouch.guardReads),32);
        setProperty("GaokunTouchDupes",get(gTouch.dupes),32);
        setProperty("GaokunTouchPalms",get(gTouch.palms),32);
        setProperty("GaokunTouchIrqLatch",get(gTouch.irqLatch),32);
        if(get(gTouch.timedScans)) {
            setProperty("GaokunTouchFilterHz",get(gTouch.filterHz),32);
            setProperty("GaokunTouchTimedScans",get(gTouch.timedScans),32);
        }
        setProperty("GaokunTouchRecoveries",get(gTouch.recoveries),32);
        setProperty("GaokunTouchIOErrors",get(gTouch.ioErrors),32);
        setProperty("GaokunTouchHIDErrors",get(gTouch.hidErrors),32);
        setProperty("GaokunTouchPeak",get(gTouch.peak),32);
        setProperty("GaokunTouchDown",get(gTouch.down),32);
        setProperty("GaokunTouchUp",get(gTouch.up),32);
        setProperty("GaokunTouchCancel",get(gTouch.cancel),32);
    }
#endif
    OSString *newTransportString() const override {
#if GK3_NATIVE_TOUCH
        if(native)return OSString::withCString(gTouch.bus>=2?"SPI":"I2C");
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
        GK_BOOT_ARG("gaokun-digitizer",&enabled,sizeof(enabled));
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
        reportBuf=IOBufferMemoryDescriptor::withCapacity(64,kIODirectionNone);
        if (!IOHIDDevice::start(provider)) {
            OSSafeReleaseNULL(reportBuf);
            if (notification) {notification->remove(); notification=nullptr;}
            return false;
        }
        GaokunTouchStats::set(gTouch.ready,1);
        return true;
    }
    void stop(IOService *provider) override {
        GaokunTouchStats::set(gTouch.ready,0);
        if (notification) {notification->remove(); notification=nullptr;}
        OSSafeReleaseNULL(reportBuf);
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
    const bool resetFailed = !reset.ack || reset.power || reset.reset || reset.read || reset.wake;
    unsigned verboseTouch=0;
    const bool logTouch = resetFailed || (PE_parse_boot_argn("gaokun-verbose",&verboseTouch,sizeof(verboseTouch)) && verboseTouch==1);
    if (logTouch)
        IOLog("GK3Touch: HX83121A power=%d reset=%d ack=%d read=%d wake=%d\n",
              reset.power,reset.reset,reset.ack,reset.read,reset.wake);
    if (resetFailed) return false;
    uint8_t descriptor[712];
    reg[0]=uint8_t(h.wReportDescRegister);
    reg[1]=uint8_t(h.wReportDescRegister>>8);
    if (g_i2c.writeRead(kTouchAddr,reg,2,descriptor,sizeof(descriptor)) ||
        !parseTouchReportDescriptor(descriptor,sizeof(descriptor),g_layout)) return false;
    const auto &t=g_layout;
    if (logTouch) IOLog("GK3Touch: rid=%u bytes=%u slots=%u\n",t.reportId,t.reportBytes,t.slotCount);
    return t.reportId==1 && t.reportBytes==42 && t.slotCount==5 &&
           t.slots[0].x.maxVal==4096 && t.slots[0].y.maxVal==4096 && !t.contactCount.valid;
}

void poll(GaokunTouch *touch) {
    uint8_t data[44];
    bool active=false;
#if GK3_MAIN
    gaokun_standby::TouchLidGate lidGate{};
#endif
    while (GaokunTouchStats::get(gTouch.ready)) {
        GaokunTouchStats::bump(gTouch.polls);
#if GK3_MAIN
        const auto lidAction=lidGate.step(gaokun_ec_is_lid_closed()!=0u);
        if (lidAction!=gaokun_standby::TouchAction::Pass) {
            if (lidAction==gaokun_standby::TouchAction::Release && active)
                touch->frame(0,nullptr,nullptr,nullptr,true);
            active=false;
            IOSleep(16);
            continue;
        }
#endif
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
    GkContact track[10]{};
    uint16_t hdr[2]{};
    bool panelTrial=false;
    bool retryFirst=false;
#if GK3_MAIN
    unsigned geni=0, hz=0;
    GK_BOOT_ARG("gaokun-touch-geni",&geni,sizeof(geni));
    unsigned pairMode=0;
    const bool liveRate=geni==1 && GK_BOOT_ARG("gk-pair",&pairMode,sizeof(pairMode)) &&
                        GaokunPanelMode::runtime(pairMode);
    panelTrial=geni==1 && PE_parse_boot_argn("gaokun-dpu-hz",&hz,sizeof(hz)) && hz==120;
    // #94420 warm reset returned a bad first scan, then I2C never bound.
    // Reuse the same Linux reinit policy for the runtime-rate GENI owner.
    // A failed open (including missing clocks) is never retried.
    retryFirst=panelTrial || liveRate;
#endif
    int count=gaokun::startCheckedSpi(retryFirst,gaokun::openSpi,
        [&]{return gaokun::sampleSpiFirst(track,hdr);},gaokun::closeSpi,
        [](unsigned ms){IOSleep(ms);});
    if(count<0) {
        IOLog("GK3Touch: rejected SPI first frame rc=%d hdr=%04x/%04x, reverting to I2C\n",
              count,hdr[0],hdr[1]);
        return false;
    }
    auto *touch=publishHid();
    if(!touch) {gaokun::closeSpi();return true;}
    bool active=false;
    gaokun::himax::TrackFilter filters[10]{};
    unsigned filterOn=0;
#if GK3_MAIN
    if(geni==1)touch->reportSpi();
    gaokun::SpiResyncPolicy resyncPolicy{};
    if(geni==1)resyncPolicy.useLinuxFrameLimit();
    gaokun::SpiReportPace cadence{};
    gaokun::ScanRecovery recovery{};
    gaokun_standby::TouchLidGate lidGate{};
    uint32_t lastReportPolls=0;
    auto sample=[&] {
        const bool dedupe=active || gaokun::geniStartingContact();
        if(!liveRate || gRuntimeRate.hz()!=120)return gaokun::sampleSpi(track, dedupe);
        const auto zeros=GaokunTouchStats::get(gTouch.rateZero);
        const int rc=gaokun::sampleScan120(track, dedupe);
        if(rc!=gaokun::kSpiDuplicate)
            recovery.observe(rc==-1 && GaokunTouchStats::get(gTouch.rateZero)!=zeros);
        return rc;
    };
    auto pace=[&] {
        if(GaokunTouchStats::get(gTouch.bus)==3) {
            const bool busy=active || gaokun::geniStartingContact();
            const unsigned fails=resyncPolicy.consecutiveFailures;
            const bool idle=cadence.isIdle(busy,fails);
            const unsigned wait=cadence.waitMs(busy,fails);
            bool low=false;
            if(fails>=2U) {
                // Back off unconditionally on repeated failures so a stuck-low
                // IRQ line cannot exhaust resync limits in a tight loop.
                IOSleep(wait);
                low=gaokun::geniPending();
            } else if(idle) {
                const unsigned panelHz=gRuntimeRate.hz();
                const unsigned skip=cadence.idleSkipMs(panelHz);
                if(skip) {
                    // 120 Hz idle: skip one scan to pace at ~60 Hz while keeping
                    // >6 ms headroom before the next fresh GPIO175 edge.
                    IOSleep(skip);
                    gaokun::geniAckPending();
                }
                // Wait in 1 ms steps so the first tap edge never pays coarse 2 ms jitter.
                low=gaokun::waitForReport(cadence.idleWaitMs(panelHz),gaokun::geniPending,
                                          [](unsigned ms){IOSleep(ms);},true);
            } else {
                // Active / warm / single-glitch recovery: wait in 1 ms steps for
                // the hardware-latched GPIO175 edge across the full scan period.
                if(fails==1U) IOSleep(1U);
                low=gaokun::waitForReport(wait,gaokun::geniPending,
                                          [](unsigned ms){IOSleep(ms);},true);
            }
            GaokunTouchStats::bump(low?gTouch.low:gTouch.guardReads);
        } else IOSleep(active?1:24);
    };
    PE_parse_boot_argn("gaokun-touch-filter",&filterOn,sizeof(filterOn));
#endif
    while(GaokunTouchStats::get(gTouch.ready)) {
        GaokunTouchStats::bump(gTouch.polls);
#if GK3_MAIN
        if(count==gaokun::kSpiDuplicate) {
            // Duplicate raw ADC frame (IC has not refreshed event stack yet):
            // do not feed zero-displacement frame into hx-algo or bump failures.
            // Do not clear irqLatch here: if a new edge arrived during the read,
            // wake immediately to fetch the fresh frame.
            const bool low=gaokun::waitForReport(10U,gaokun::geniPending,
                                                 [](unsigned ms){IOSleep(ms);},true);
            GaokunTouchStats::bump(low?gTouch.low:gTouch.guardReads);
            if(!GaokunTouchStats::get(gTouch.ready))break;
            count=sample();
            continue;
        }
#endif
        if(count<0) {
#if GK3_MAIN
            const auto action=resyncPolicy.onSample(count);
            if(geni==1 && action==gaokun::kSpiContinue) {
                // Do not send CANCEL + DOWN for a finger that never lifted.
                pace();
                if(!GaokunTouchStats::get(gTouch.ready))break;
                count=sample();
                continue;
            }
            if(liveRate && action==gaokun::kSpiResync && recovery.armed) {
                unsigned stage=0;
                bool zeroOnly=true;
                const int rc=recovery.recover([&] {
                    return zeroOnly && !active && gRuntimeRate.load()==120 &&
                        GaokunTouchStats::get(gTouch.ready) && !gaokun::geniStartingContact();
                },[&] {
                    const auto zeros=GaokunTouchStats::get(gTouch.rateZero);
                    GaokunTouchStats::set(gTouch.ratePending,unsigned(gaokun::geniPending()));
                    const int ret=gaokun::sampleScan120(track);
                    zeroOnly=GaokunTouchStats::get(gTouch.rateZero)!=zeros;
                    return ret;
                },gaokun::reprobeScan120,[](unsigned ms){IOSleep(ms);},stage);
                GaokunTouchStats::set(gTouch.rateRecovery,stage);
                if(rc>=0) {count=rc;continue;}
            }
#endif
            if(active)touch->frame(0,nullptr,nullptr,nullptr,true);
            active=false;
            if(filterOn==1) for(auto &f:filters) f.reset();
#if GK3_MAIN
            // A reset, transport loss or persistent corrupt frame must
            // leave a working input path without registering a second HID.
            // Count consecutive recovery failures, not lifetime failures.
            if(action==gaokun::kSpiResync) {
                GaokunTouchStats::bump(gTouch.recoveries);
                IOLog("GK3Touch: SPI resync #%u after rc=%d\n",resyncPolicy.resyncs,count);
                // #49028: a valid frame at latch+50 ms preceded complete scan
                // loss. Restore our own VFP change before resetting the TDDI.
                if((panelTrial || (liveRate && gRuntimeRate.hz()==120)) && gaokun_refresh_lost_touch()) {
                    gaokun::SpiRetryOutcome outcome{};
                    if(!liveRate || gaokun::restoreRawScan60()) {
                        count=gaokun::sampleSpiWithRetry(8,10,
                            [&]{return gaokun::sampleSpi(track);},
                            [](unsigned ms){IOSleep(ms);},outcome);
                    }
                    if(count>=0) {touch->reportSpi();continue;}
                }
                gaokun::closeSpi();
                IOSleep(100);
                if(resyncPolicy.onResyncOpenResult(gaokun::openSpi())==gaokun::kSpiContinue) {
                    count=geni==1?gaokun::sampleSpiFirst(track,hdr):gaokun::sampleSpi(track);
                    if(geni==1)touch->reportSpi();
                    continue;
                }
                break;
            }
            if(action==gaokun::kSpiFallbackI2c) break;
#else
            if(count==-3)break;
#endif
        } else {
#if GK3_MAIN
            resyncPolicy.onSample(count);
#endif
            GaokunTouchStats::bump(gTouch.packets);
#if GK3_MAIN
            const auto lidAction=lidGate.step(gaokun_ec_is_lid_closed()!=0u);
            if(lidAction!=gaokun_standby::TouchAction::Pass) {
                if(lidAction==gaokun_standby::TouchAction::Release && active) {
                    if(touch->isNative()) {
                        pianotouch::NativeContact empty[1]{};
                        touch->direct(empty,0,true);
                    } else touch->frame(0,nullptr,nullptr,nullptr,true);
                }
                active=false;
                if(filterOn==1) for(auto &f:filters) f.reset();
            } else
#endif
            {
            if(count)GaokunTouchStats::bump(gTouch.contacts);
            if(count || active) {
                pianotouch::NativeContact native[10]{};
                int ids[10],xs[10],ys[10];
                bool seen[10]{};
                unsigned n=0;
                for(int i=0;i<count;++i) {
                    const auto &t=track[i];
                    int fx=t.x, fy=t.y;
                    if(filterOn==1 && !t.palm && t.id>=1 && t.id<=10) {
                        const unsigned slot=unsigned(t.id-1);
                        seen[slot]=true;
                        const auto pt=filters[slot].update(t.x,t.y,0,gaokun::himax::kGaokun3Defaults);
                        fx=gaokun::himax::clampI32(pt.x,0,gaokun::himax::kPanelSizeX-1);
                        fy=gaokun::himax::clampI32(pt.y,0,gaokun::himax::kPanelSizeY-1);
                    }
                    native[i]={uint8_t(t.id),t.palm,fx,fy,fx,fy};
                    if(!t.palm) {
                        ids[n]=t.id-1;
                        xs[n]=gaokun::project(unsigned(fx),2559,30480);
                        ys[n++]=gaokun::project(unsigned(fy),1599,20320);
                    }
                }
                if(filterOn==1) {
                    for(unsigned s=0;s<10;++s) if(!seen[s]) filters[s].reset();
                }
                if(touch->isNative()) {
                    gaokun_input_activity();
                    touch->direct(native,unsigned(count),false);
                } else touch->frame(n,ids,xs,ys,false);
            }
            active=count!=0;
            }
        }
#if GK3_MAIN
        if(geni==1 && !active && count==0) {
            const uint32_t polls=GaokunTouchStats::get(gTouch.polls);
            if(polls-lastReportPolls>=128U) {
                lastReportPolls=polls;
                touch->reportSpi();
            }
        }
        if(count==0 && GaokunTouchStats::get(gTouch.bus)==3 &&
           ((panelTrial && gPanelHandoff.claim(count,gaokun::geniStartingContact())) ||
            (liveRate && gRuntimeRate.pending() && !gaokun::geniStartingContact()))) {
            // No SPI command is active here. Deliver the first post-switch
            // sample through the normal HID loop, including a fresh DOWN.
            struct Scan { GkContact *track; int rc; bool read, runtime; } next{track,0,false,liveRate};
            gaokun_refresh_idle([](void *arg) {
                auto &n=*static_cast<Scan *>(arg);
                if(n.runtime) {
                    // Independent of display ownership. Sample only checked
                    // event stacks, preserving a contact that starts mid-test.
                    GaokunTouchStats::set(gTouch.ratePending,0);
                    GaokunTouchStats::set(gTouch.rateAttempts,0);
                    GaokunTouchStats::set(gTouch.rateProbe,0);
                    GaokunTouchStats::set(gTouch.rateArm,0);
                    n.read=true;
                    n.rc=gaokun::resumeScan120([&]{
                        if(gaokun::geniPending())GaokunTouchStats::set(gTouch.ratePending,1);
                        return gaokun::sampleScan120(n.track);
                    },gaokun::geniStartingContact,[](unsigned ms){IOSleep(ms);},
                    gaokun::reprobeScan120,gaokun::armRawScan120,
                    []{return GaokunTouchStats::get(gTouch.rateBlank);},
                    [](unsigned stage){GaokunTouchStats::set(gTouch.rateRecovery,stage);});
                    return n.rc>=0;
                }
                gaokun::SpiRetryOutcome outcome{};
                n.read=true;
                n.rc=gaokun::sampleSpiWithRetry(8,10,
                    [&]{return gaokun::sampleSpi(n.track);},
                    [](unsigned ms){IOSleep(ms);},outcome);
                return outcome==gaokun::kSpiOk;
            },&next);
            if(next.runtime && gRuntimeRate.load()==60 && !gaokun::restoreRawScan60()) {
                next.read=true;
                next.rc=-3; // route through normal resync, no stale event delivery
            }
            recovery.arm(next.runtime && next.read && next.rc==0 &&
                         gRuntimeRate.load()==120 && !gaokun::geniStartingContact());
            if(next.read) {count=next.rc;continue;}
        }
        if(geni==1)pace(); else
#endif
        IOSleep(active?1:24);
        if(!GaokunTouchStats::get(gTouch.ready))break;
#if GK3_MAIN
        count=sample();
#else
        count=gaokun::sampleSpi(track);
#endif
    }
    gaokun::closeSpi();
#if GK3_MAIN
    if(GaokunTouchStats::get(gTouch.ready)) {
        if(geni==1) {
            GaokunTouchStats::set(gTouch.bus,0);
            touch->reportSpi();
        }
        const bool restored=configurePanelWithRetry(3);
        if(restored || geni!=1)GaokunTouchStats::set(gTouch.bus,1);
        if(geni==1)touch->reportSpi();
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
    GK_BOOT_ARG("gaokun-touch-spi",&spi,sizeof(spi));
    PE_parse_boot_argn("gaokun-se6-probe",&survey,sizeof(survey));
    GK_BOOT_ARG("gaokun-digitizer",&digitizer,sizeof(digitizer));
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
#if GK3_SPI && GK3_MAIN
            unsigned geni=0;
            if(spi==1 && GK_BOOT_ARG("gaokun-touch-geni",&geni,sizeof(geni)) && geni==1)
                device->reportSpi();
#endif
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
    // GENI SPI PIO at 9.6 MHz is wire-time bound (~4.3 ms/scan) rather than CPU-IPC bound.
    // Running gaokun-touch at BASEPRI_UTILITY (20 -> TH_BUCKET_SHARE_UT) places it on the
    // A78C E-cluster instead of burning ~54% of an X1C P-core at idle, while remaining
    // 16 priority levels above BASEPRI_BACKGROUND (4). Override with gaokun-touch-prio=81.
    unsigned prio=20;
    PE_parse_boot_argn("gaokun-touch-prio",&prio,sizeof(prio));
    if (prio < 4 || prio > 95) prio = 20;
    thread_t thread=nullptr;
    if (kernel_thread_start_priority(start,nullptr,static_cast<integer_t>(prio),&thread)==KERN_SUCCESS)
        thread_deallocate(thread);
}
