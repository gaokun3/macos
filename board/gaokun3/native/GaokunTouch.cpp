// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gaokun3 HX83121A. Transport comes from the pinned GaokunR3Support driver.
// One kernel thread owns the I2C transfers, contact accumulator and HID sink.
#include "GaokunBootArgs.h"
#include "GaokunThreadPrio.h"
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
#if GK3_SPI || GK3_MAIN
#include "Himax/GaokunTouchPitchPalm.h"
#endif
#if GK3_SPI
#include "Himax/GaokunGeniFrame.h"
#include "Himax/GaokunSpi.h"
#include "Himax/GaokunSpiRetry.h"
#include "Himax/GaokunHimaxFilter.h"
#endif

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void gaokun_touch_init_class(void) __asm__("__GLOBAL__sub_I_GaokunTouch.cpp");
void gaokun_touch_start(void);
void gaokun_input_activity(void);
#if GK3_MAIN
uint32_t gaokun_ec_is_lid_closed(void);
#endif
}
GaokunTouchStats gTouch{};
#if GK3_MAIN
#include "GaokunPen.inc"
#endif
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
        setProperty("GaokunTouchSpiHz",get(gTouch.spiHz),32);
        setProperty("GaokunTouchSpiClkMode",get(gTouch.spiClkMode),32);
        setProperty("GaokunTouchSpiSclkHz",get(gTouch.spiSclkHz),32);
        setProperty("GaokunTouchSpiClkCfg",get(gTouch.spiClkCfg),32);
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
        const unsigned irqMode=get(gTouch.irqMode);
        setProperty("GaokunTouchIrqMode",irqMode,32);
        setProperty("GaokunTouchIrqFired",get(gTouch.irqFired),32);
        setProperty("GaokunTouchIrqSpurious",get(gTouch.irqSpurious),32);
        setProperty("GaokunTouchIrqStorm",get(gTouch.irqStorm),32);
        if(irqMode==2U)
            setProperty("GaokunTouchIrqForeignPin",get(gTouch.irqForeignPin),32);
        if(get(gTouch.timedScans)) {
            setProperty("GaokunTouchFilterHz",get(gTouch.filterHz),32);
            setProperty("GaokunTouchTimedScans",get(gTouch.timedScans),32);
        }
        setProperty("GaokunTouchRecoveries",get(gTouch.recoveries),32);
        setProperty("GaokunTouchOfflineRecoveries",get(gTouch.offlineRecoveries),32);
        setProperty("GaokunTouchPrio",get(gTouch.prio),32);
        setProperty("GaokunTouchIdleEnabled",get(gTouch.idleEnabled),32);
        setProperty("GaokunTouchIdleMisses",get(gTouch.idleMisses),32);
        setProperty("GaokunTouchIdleFallbacks",get(gTouch.idleFallbacks),32);
        setProperty("GaokunTouchIdleState",get(gTouch.idleState),32);
        setProperty("GaokunTouchIdleCmds",get(gTouch.idleCmds),32);
        setProperty("GaokunTouchIdleFrames",get(gTouch.idleFrames),32);
        setProperty("GaokunTouchIdleCmdErrors",get(gTouch.idleCmdErrors),32);
        setProperty("GaokunTouchIdleExitCmds",get(gTouch.idleExitCmds),32);
        setProperty("GaokunTouchResetDrained",get(gTouch.resetDrained),32);
        setProperty("GaokunTouchStylusNoiseHits",get(gTouch.stylusNoiseHits),32);
        setProperty("GaokunTouchStylusNoisePeak",get(gTouch.stylusNoisePeak),32);
        setProperty("GaokunTouchScanFreq",get(gTouch.scanFreq),32);
        setProperty("GaokunTouchChargerNoise",get(gTouch.chargerNoiseFrames),32);
        setProperty("GaokunTouchNoisePeak",get(gTouch.noisePeak),32);
        setProperty("GaokunTouchFhopEnabled",get(gTouch.fhopEnabled),32);
        setProperty("GaokunTouchFhopCmds",get(gTouch.fhopCmds),32);
        setProperty("GaokunTouchFhopAcks",get(gTouch.fhopAcks),32);
        setProperty("GaokunTouchFhopErrors",get(gTouch.fhopErrors),32);
        setProperty("GaokunTouchIOErrors",get(gTouch.ioErrors),32);
        setProperty("GaokunTouchHIDErrors",get(gTouch.hidErrors),32);
        setProperty("GaokunTouchPeak",get(gTouch.peak),32);
        setProperty("GaokunTouchDown",get(gTouch.down),32);
        setProperty("GaokunTouchUp",get(gTouch.up),32);
        setProperty("GaokunTouchCancel",get(gTouch.cancel),32);
        setProperty("GaokunTouchPanelPitch",
            gaokun::touch_opt::panelPitchName(
                static_cast<gaokun::touch_opt::PanelPitchKind>(get(gTouch.panelPitch))));
        setProperty("GaokunTouchPalmFullRej",get(gTouch.palmFullRej),32);
        setProperty("GaokunTouchPalmFanRej",get(gTouch.palmFanRej),32);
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
#if GK3_SPI && GK3_MAIN
        gaokun::wakeSpiWaiter();
#endif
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
#if GK3_MAIN
    gaokun::touch_opt::StylusPalmFilter palmFilter{};
#endif
    bool active=false;
    gaokun::himax::TrackFilter filters[10]{};
    unsigned filterOn=0;
#if GK3_MAIN
    if(geni==1)touch->reportSpi();
    gaokun::SpiResyncPolicy resyncPolicy{};
    if(geni==1)resyncPolicy.useLinuxFrameLimit();
    gaokun::SpiReportPace cadence{};
    gaokun::ScanRecovery recovery{};
    gaokun::HxIdleController hxIdle{};
    gaokun::HxFreqHopController hxFhop{};
    gaokun_standby::TouchLidGate lidGate{};
    uint32_t lastReportPolls=0;
    uint32_t lastIdleState=0U;
    uint32_t lastScanFreq=0U;
    uint32_t lastFhopCmds=0U;
    uint32_t lastFhopAcks=0U;
    uint32_t lastIrqMode=GaokunTouchStats::get(gTouch.irqMode);
    unsigned idleArg=1U;
    PE_parse_boot_argn("gk-touch-idle",&idleArg,sizeof(idleArg));
    bool idleEnabled=(geni==1 && idleArg!=0U);
    GaokunTouchStats::set(gTouch.idleEnabled,unsigned(idleEnabled));
    unsigned fhopArg=1U;
    PE_parse_boot_argn("gk-touch-fhop",&fhopArg,sizeof(fhopArg));
    const bool fhopEnabled=(geni==1 && fhopArg!=0U);
    GaokunTouchStats::set(gTouch.fhopEnabled,unsigned(fhopEnabled));
    auto setStylusNoise=[&](bool high) {
#ifdef EGO_PEN_HAS_STYLUS_NOISE_GATE
        ego_pen::setStylusNoiseHigh(high);
#else
        (void)high;
#endif
    };
    auto syncIdleStats=[&] {
        GaokunTouchStats::set(gTouch.idleState,unsigned(hxIdle.state));
        GaokunTouchStats::set(gTouch.idleCmds,hxIdle.idleCmds);
        GaokunTouchStats::set(gTouch.idleFrames,hxIdle.idleFrames);
        GaokunTouchStats::set(gTouch.idleCmdErrors,hxIdle.idleCmdErrors);
        GaokunTouchStats::set(gTouch.idleMisses,hxIdle.idleMisses);
        GaokunTouchStats::set(gTouch.idleFallbacks,hxIdle.idleFallbacks);
        ego_pen::setCascadeIdle(hxIdle.cascadeIdle());
    };
    auto syncFhopStats=[&] {
        GaokunTouchStats::set(gTouch.scanFreq,hxFhop.scanFreq);
        GaokunTouchStats::set(gTouch.chargerNoiseFrames,hxFhop.chargerNoiseFrames);
        GaokunTouchStats::set(gTouch.noisePeak,hxFhop.noisePeak);
        GaokunTouchStats::set(gTouch.fhopCmds,hxFhop.fhopCmds);
        GaokunTouchStats::set(gTouch.fhopAcks,hxFhop.fhopAcks);
        GaokunTouchStats::set(gTouch.fhopErrors,hxFhop.fhopErrors);
    };
    syncIdleStats();
    syncFhopStats();
    auto rateSwitchPending=[&] {
        return (liveRate && gRuntimeRate.pending()) ||
            (panelTrial && __atomic_load_n(&gPanelHandoff.phase,__ATOMIC_ACQUIRE)==GaokunPanelHandoff::Requested);
    };
    struct WaitWakeCtx { bool liveRate, panelTrial; } wakeCtx{liveRate, panelTrial};
    auto checkStopOnly=[](void *) -> bool {
        return !GaokunTouchStats::get(gTouch.ready);
    };
    auto checkExternalWake=[](void *arg) -> bool {
        if(!GaokunTouchStats::get(gTouch.ready))return true;
        const auto &w=*static_cast<const WaitWakeCtx *>(arg);
        return (w.liveRate && gRuntimeRate.pending()) ||
            (w.panelTrial && __atomic_load_n(&gPanelHandoff.phase,__ATOMIC_ACQUIRE)==GaokunPanelHandoff::Requested);
    };
    auto waitGeniIrq=[&](unsigned limitMs, bool &rateWake, bool &extWoke, bool allowRateWake) -> bool {
        rateWake=false;
        extWoke=false;
        const bool edge=gaokun::waitForGeniIrq(
            limitMs,
            allowRateWake ? checkExternalWake : checkStopOnly,
            allowRateWake ? static_cast<void *>(&wakeCtx) : nullptr,
            extWoke);
        if(!edge && extWoke && allowRateWake && GaokunTouchStats::get(gTouch.ready) && rateSwitchPending())
            rateWake=true;
        return edge;
    };
    auto waitIcIdle=[&](bool &rateWake) -> bool {
        if(gaokun::geniIrqArmed()) {
            bool extWoke=false;
            const bool edge=waitGeniIrq(gaokun::HxIdleController::kIcIdleGuardMs,rateWake,extWoke,true);
            if(edge || extWoke || !GaokunTouchStats::get(gTouch.ready) || gaokun::geniIrqArmed())
                return edge;
            // Storm breaker tripped mid-wait: seamlessly finish via polled fallback!
        }
        bool edge=false;
        rateWake=false;
        (void)gaokun::waitForIdleReport(
            gaokun::HxIdleController::kIcIdleGuardMs,
            gaokun::HxIdleController::kIcIdleStepMs,
            [&]() {
                if(gaokun::geniPending()) { edge=true; return true; }
                if(!GaokunTouchStats::get(gTouch.ready)) return true;
                if(rateSwitchPending()) { rateWake=true; return true; }
                return false;
            },
            [](unsigned ms){IOSleep(ms);});
        return edge;
    };
    auto sample=[&] {
        const bool dedupe=active || gaokun::geniStartingContact();
        if(!liveRate || gRuntimeRate.hz()!=120)return gaokun::sampleSpi(track, dedupe);
        const auto zeros=GaokunTouchStats::get(gTouch.rateZero);
        const int rc=gaokun::sampleScan120(track, dedupe);
        if(rc!=gaokun::kSpiDuplicate)
            recovery.observe(rc==-1 && GaokunTouchStats::get(gTouch.rateZero)!=zeros);
        return rc;
    };
    auto pace=[&]() -> bool {
        bool rateWake=false;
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
            } else if(hxIdle.useExtendedWait(idleEnabled,busy,fails)) {
                // HX83121A entering (Asked) or in hardware IDLE (On, ~0.33 Hz):
                // sleep cleanly on GPIO175 summary IRQ (or 4 ms polled fallback)
                // up to 7500 ms (above 6 s entry gap), waking immediately on touch,
                // shutdown, or a pending refresh-rate switch.
                low=waitIcIdle(rateWake);
            } else if(idle) {
                const unsigned panelHz=gRuntimeRate.hz();
                const unsigned skip=cadence.idleSkipMs(panelHz);
                if(skip) {
                    // 120 Hz idle: skip one scan to pace at ~60 Hz while keeping
                    // >6 ms headroom before the next fresh GPIO175 edge.
                    IOSleep(skip);
                    gaokun::geniAckPending();
                }
                const unsigned idleWait=cadence.idleWaitMs(panelHz);
                if(gaokun::geniIrqArmed()) {
                    bool extWoke=false;
                    const bool allowRate=(count==0 && !busy);
                    low=waitGeniIrq(idleWait,rateWake,extWoke,allowRate);
                    if(!low && !extWoke && GaokunTouchStats::get(gTouch.ready) && !gaokun::geniIrqArmed())
                        low=gaokun::waitForReport(idleWait,gaokun::geniPending,
                                                  [](unsigned ms){IOSleep(ms);},true);
                } else {
                    // Wait in 1 ms steps so the first tap edge never pays coarse 2 ms jitter.
                    low=gaokun::waitForReport(idleWait,gaokun::geniPending,
                                              [](unsigned ms){IOSleep(ms);},true);
                }
            } else {
                // Active / warm / single-glitch recovery: wait on GPIO175 summary IRQ
                // (or 1 ms polled latch fallback) across the full scan period.
                // Never wake early on rateSwitchPending while active/warm/faulted so a
                // pending rate request cannot spin until tryRateHandoff() can claim it.
                if(fails==1U) IOSleep(1U);
                if(gaokun::geniIrqArmed()) {
                    bool extWoke=false;
                    low=waitGeniIrq(wait,rateWake,extWoke,false);
                    if(!low && !extWoke && GaokunTouchStats::get(gTouch.ready) && !gaokun::geniIrqArmed())
                        low=gaokun::waitForReport(wait,gaokun::geniPending,
                                                  [](unsigned ms){IOSleep(ms);},true);
                } else {
                    low=gaokun::waitForReport(wait,gaokun::geniPending,
                                              [](unsigned ms){IOSleep(ms);},true);
                }
            }
            GaokunTouchStats::bump(low?gTouch.low:gTouch.guardReads);
        } else IOSleep(active?1:24);
        return rateWake;
    };
    PE_parse_boot_argn("gaokun-touch-filter",&filterOn,sizeof(filterOn));
    unsigned recoverOn=1U;
    PE_parse_boot_argn("gaokun-touch-recover",&recoverOn,sizeof(recoverOn));
    const bool recoverEnabled=(recoverOn!=0U);
    bool i2cFallbackTried=false;
    gaokun::SpiOfflineRecovery offlineRecovery{};
    auto tryRateHandoff=[&]() -> bool {
        if(!(count==0 && GaokunTouchStats::get(gTouch.bus)==3 &&
             ((panelTrial && gPanelHandoff.claim(count,gaokun::geniStartingContact())) ||
              (liveRate && gRuntimeRate.pending() && !gaokun::geniStartingContact()))))
            return false;
        // Changing the panel does not wake the HX83121A. In particular the
        // 120 -> 60 path can complete without any call to postScan, and
        // restoreRawScan60() is a no-op if no raw override was armed.
        // Always keep wasSlow armed even after sending 0x0b ForceExitIdle:
        // if 0x0b wakes the IC, GPIO175 fires immediately and satisfies the
        // post-switch wait; if 0x0b fails, is transportLocked, or the IC stays
        // silent, wasSlow preserves the bounded slow-handoff guard intact.
        const bool wasSlow=idleEnabled && hxIdle.cascadeIdle();
        if(hxIdle.cascadeIdle() && !hxIdle.transportLocked) {
            const int woke=gaokun::requestExitIdle();
            if(woke>0) {
                GaokunTouchStats::bump(gTouch.idleExitCmds);
                IOSleep(12);
            } else if(woke<0) {
                hxIdle.onSendResult(gaokun::HxIdleController::SendLocked);
                hxFhop.onTransportLocked();
            }
        }
        // Clear IDLE, stylus-noise gate & in-flight freq-hop BEFORE touching the
        // master IC so gaokun-pen never assumes IDLE while resumeScan120() runs.
        hxIdle.reset();
        hxFhop.reset();
        setStylusNoise(false);
        syncIdleStats();
        syncFhopStats();
        if(uint32_t(hxIdle.state)!=lastIdleState && GaokunTouchStats::get(gTouch.ready)) {
            lastIdleState=uint32_t(hxIdle.state);
            touch->reportSpi();
        }
        // No SPI command is active here. Deliver the first post-switch
        // sample through the normal HID loop, including a fresh DOWN.
        struct Scan { GkContact *track; int rc; bool read, runtime, restarted, slow; } next{track,0,false,liveRate,false,wasSlow};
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
                // Keep the existing two checked post-latch scans. A sleeping
                // controller reports every ~3 s, not every 10 ms. Bound the
                // entire extra wait and allow a contact to return at once.
                unsigned left=gaokun::HxIdleController::kIcIdleGuardMs;
                n.rc=gaokun::resumeScan120([&]{
                    if(n.slow && !n.restarted) {
                        if(left && !gaokun::geniPending() && GaokunTouchStats::get(gTouch.ready) &&
                           gaokun::geniIrqArmed()) {
                            uint64_t t0=0, t1=0;
                            absolutetime_to_nanoseconds(mach_absolute_time(),&t0);
                            bool extWoke=false;
                            const bool edge=gaokun::waitForGeniIrq(
                                left,
                                [](void *) -> bool { return !GaokunTouchStats::get(gTouch.ready); },
                                nullptr, extWoke);
                            absolutetime_to_nanoseconds(mach_absolute_time(),&t1);
                            const uint64_t elapsedMs=(t1>t0) ? ((t1-t0)/1000000ULL) : 0ULL;
                            left=(elapsedMs>=left) ? 0U : (left-unsigned(elapsedMs));
                            if(!edge && !extWoke && GaokunTouchStats::get(gTouch.ready) &&
                               gaokun::geniIrqArmed())
                                left=0U;
                        }
                        while(left && !gaokun::geniPending() && GaokunTouchStats::get(gTouch.ready)) {
                            constexpr unsigned step=gaokun::HxIdleController::kIcIdleStepMs;
                            const unsigned ms=left<step ? left : step;
                            IOSleep(ms);
                            left-=ms;
                        }
                        if(!GaokunTouchStats::get(gTouch.ready)) return -10;
                        // A missing edge is silence, not a failed SPI transfer.
                        // Keep the shared wait bound, then permit checked resume.
                        if(!gaokun::geniPending()) return -1;
                    }
                    if(gaokun::geniPending())GaokunTouchStats::set(gTouch.ratePending,1);
                    const int rc=gaokun::sampleScan120(n.track);
                    if(n.slow && rc>=0) n.slow=gaokun::geniFrameIdle();
                    return rc;
                },gaokun::geniStartingContact,[](unsigned ms){IOSleep(ms);},
                [&]{n.restarted=true;return gaokun::reprobeScan120();},gaokun::armRawScan120,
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
        if(next.runtime && gRuntimeRate.load()==60) {
            next.restarted=true;
            if(!gaokun::restoreRawScan60()) {
                next.read=true;
                next.rc=-3; // route through normal resync, no stale event delivery
            }
        }
        if(next.restarted) {
            hxIdle.reset(true);
            hxFhop.reset(true);
            syncIdleStats();
            syncFhopStats();
            ego_pen::forgetSlaveFrames();
        }
        // Restore the IRQ wait if the mode change did not consume a scan.
        // The next checksum-valid frame, not the old panel mode, decides
        // whether the IC is awake. Never treat a timing change as an edge.
        if(wasSlow && !next.read) {
            hxIdle.state=gaokun::HxIdleController::Asked;
            syncIdleStats();
        }
        recovery.arm(next.runtime && next.read && next.rc==0 &&
                     gRuntimeRate.load()==120 && !gaokun::geniStartingContact());
        if(next.read) {count=next.rc;return true;}
        return false;
    };
#endif
    // Invariant: SPI is open on every entry to this outer loop and closed
    // unconditionally before breaking out, even if gTouch.ready clears right
    // after publishHid() or right after recoverSpiOffline() returns >= 0.
    for (;;) {
    while(GaokunTouchStats::get(gTouch.ready)) {
        GaokunTouchStats::bump(gTouch.polls);
#if GK3_MAIN
        if(count==gaokun::kSpiDuplicate) {
            // Duplicate raw ADC frame (IC has not refreshed event stack yet):
            // do not feed zero-displacement frame into hx-algo or bump failures.
            // Do not clear irqLatch here: if a new edge arrived during the read,
            // wake immediately to fetch the fresh frame.
            bool dupRateWake=false;
            bool low=false;
            if(gaokun::geniIrqArmed()) {
                bool extWoke=false;
                low=waitGeniIrq(10U,dupRateWake,extWoke,false);
                if(!low && !extWoke && GaokunTouchStats::get(gTouch.ready) && !gaokun::geniIrqArmed())
                    low=gaokun::waitForReport(10U,gaokun::geniPending,
                                              [](unsigned ms){IOSleep(ms);},true);
            } else {
                low=gaokun::waitForReport(10U,gaokun::geniPending,
                                          [](unsigned ms){IOSleep(ms);},true);
            }
            GaokunTouchStats::bump(low?gTouch.low:gTouch.guardReads);
            if(!GaokunTouchStats::get(gTouch.ready))break;
            count=sample();
            continue;
        }
#endif
        if(count<0) {
#if GK3_MAIN
            const auto gap=hxIdle.onGap(count,idleEnabled,active || gaokun::geniStartingContact(),
                                        rateSwitchPending());
            if(gap==gaokun::HxIdleController::WaitForEdge) {
                setStylusNoise(false);
                syncIdleStats();
                bool rateWake=false;
                (void)waitIcIdle(rateWake);
                if(!GaokunTouchStats::get(gTouch.ready)) break;
                // count is invalid. A new checked scan is mandatory before
                // changing rate, including a request made during this wait.
                count=sample();
                continue;
            }
            if(gap==gaokun::HxIdleController::FallBack) {
                idleEnabled=false;
                GaokunTouchStats::set(gTouch.idleEnabled,0);
                hxIdle.reset();
                hxFhop.reset();
                setStylusNoise(false);
                syncIdleStats();
                syncFhopStats();
                ego_pen::forgetSlaveFrames();
                // Reuse the board's checked Linux resume on the SPI owner
                // before escalation could roll back the panel or close SPI.
                if(!gaokun::geniPending() && gaokun::reprobeScan120()) {
                    hxIdle.reset(true);
                    hxFhop.reset(true);
                    syncIdleStats();
                    syncFhopStats();
                    count=sample();
                    if(count>=0) continue;
                }
            }
            hxIdle.reset();
            hxFhop.reset();
            setStylusNoise(false);
            syncIdleStats();
            syncFhopStats();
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
                },[&]{
                    hxIdle.reset(true);
                    hxFhop.reset(true);
                    syncIdleStats();
                    syncFhopStats();
                    ego_pen::forgetSlaveFrames();
                    return gaokun::reprobeScan120();
                },[](unsigned ms){IOSleep(ms);},stage);
                GaokunTouchStats::set(gTouch.rateRecovery,stage);
                if(rc>=0) {count=rc;continue;}
            }
#endif
            if(active && GaokunTouchStats::get(gTouch.ready))
                touch->frame(0,nullptr,nullptr,nullptr,true);
            active=false;
#if GK3_MAIN
            palmFilter.reset();
#endif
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
                        if(liveRate) {
                            hxIdle.reset(true);
                            hxFhop.reset(true);
                            syncIdleStats();
                            syncFhopStats();
                            ego_pen::forgetSlaveFrames();
                        }
                        count=gaokun::sampleSpiWithRetry(8,10,
                            [&]{return gaokun::sampleSpi(track);},
                            [](unsigned ms){IOSleep(ms);},outcome);
                    }
                    if(count>=0) {
                        if(GaokunTouchStats::get(gTouch.ready))touch->reportSpi();
                        continue;
                    }
                }
                gaokun::closeSpi();
                setStylusNoise(false);
                ego_pen::setCascadeIdle(false);
                ego_pen::forgetSlaveFrames();
                IOSleep(100);
                if(!GaokunTouchStats::get(gTouch.ready))break;
                if(resyncPolicy.onResyncOpenResult(gaokun::openSpi())==gaokun::kSpiContinue) {
                    hxIdle.reset(true);
                    hxFhop.reset(true);
                    syncIdleStats();
                    syncFhopStats();
                    count=geni==1?gaokun::sampleSpiFirst(track,hdr):gaokun::sampleSpi(track);
                    if(geni==1 && GaokunTouchStats::get(gTouch.ready))touch->reportSpi();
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
                palmFilter.reset();
                if(filterOn==1) for(auto &f:filters) f.reset();
            } else
#endif
            {
            if(count)GaokunTouchStats::bump(gTouch.contacts);
#if GK3_MAIN
            if(count==0 && !active) palmFilter.reset();
#endif
            if(count || active) {
                pianotouch::NativeContact native[10]{};
                int ids[10],xs[10],ys[10];
                bool seen[10]{};
                unsigned n=0;
#if GK3_MAIN
                const auto pitchKind=static_cast<gaokun::touch_opt::PanelPitchKind>(
                    GaokunTouchStats::get(gTouch.panelPitch));
                int32_t rawIds[10]{}, rawXs[10]{}, rawYs[10]{};
                bool rawPalms[10]{};
                for(int i=0;i<count;++i) {
                    const auto &t=track[i];
                    int fx=gaokun::touch_opt::remapFingerPitchX(t.x,pitchKind);
                    int fy=t.y;
                    if(filterOn==1 && !t.palm && t.id>=1 && t.id<=10) {
                        const unsigned slot=unsigned(t.id-1);
                        seen[slot]=true;
                        const auto pt=filters[slot].update(fx,fy,0,gaokun::himax::kGaokun3Defaults);
                        fx=gaokun::himax::clampI32(pt.x,0,gaokun::himax::kPanelSizeX-1);
                        fy=gaokun::himax::clampI32(pt.y,0,gaokun::himax::kPanelSizeY-1);
                    }
                    rawIds[i]=t.id;
                    rawXs[i]=fx;
                    rawYs[i]=fy;
                    rawPalms[i]=t.palm;
                }
                if(filterOn==1) {
                    for(unsigned s=0;s<10;++s) if(!seen[s]) filters[s].reset();
                }
                gaokun::touch_opt::StylusPalmState palmSt{};
#ifdef EGO_PEN_HAS_PALM_SNAPSHOT
                ego_pen::palmSnapshot(palmSt);
#else
                palmSt.enabled=true;
                palmSt.sinceRangeMs=ego_pen::palmActive()?0ULL:UINT64_MAX;
#endif
                bool rejected[gaokun::touch_opt::kMaxTouchSlots]{};
                const auto palmRes=palmFilter.evaluate(
                    palmSt,rawIds,rawXs,rawYs,rawPalms,unsigned(count),rejected);
                GaokunTouchStats::set(gTouch.palmFullRej,palmFilter.fullRejects);
                GaokunTouchStats::set(gTouch.palmFanRej,palmFilter.fanRejects);
                if(palmRes.fullWithdraw) {
#ifdef EGO_PEN_HAS_PALM_SNAPSHOT
                    if(count>0) ego_pen::notePalmBlocked();
#endif
                    if(active) {
                        if(touch->isNative()) touch->direct(native,0,true);
                        else touch->frame(0,ids,xs,ys,true);
                    }
                    count=0;
                } else {
                    unsigned outNative=0;
                    for(int i=0;i<count;++i) {
                        if(rejected[i]) continue;
                        native[outNative++]={uint8_t(rawIds[i]),rawPalms[i],
                                             rawXs[i],rawYs[i],rawXs[i],rawYs[i]};
                        if(!rawPalms[i]) {
                            ids[n]=rawIds[i]-1;
                            xs[n]=gaokun::project(unsigned(rawXs[i]),2559,30480);
                            ys[n++]=gaokun::project(unsigned(rawYs[i]),1599,20320);
                        }
                    }
                    if(palmRes.anyFanRejected) {
#ifdef EGO_PEN_HAS_PALM_SNAPSHOT
                        ego_pen::notePalmBlocked();
#endif
                    }
                    if(outNative==0 && palmRes.anyFanRejected && active) {
                        if(touch->isNative()) touch->direct(native,0,true);
                        else touch->frame(0,ids,xs,ys,true);
                    } else if(outNative>0 || active) {
                        if(touch->isNative()) {
                            if(outNative>0) gaokun_input_activity();
                            touch->direct(native,outNative,false);
                        } else touch->frame(n,ids,xs,ys,false);
                    }
                    count=int(outNative);
                }
#else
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
#endif
            }
            active=count!=0;
            }
        }
#if GK3_MAIN
        if(geni==1 && count>=0 && GaokunTouchStats::get(gTouch.bus)==3) {
            uint64_t nowNs=0;
            absolutetime_to_nanoseconds(mach_absolute_time(),&nowNs);
            const uint64_t nowMs=nowNs/1000000ULL;
            const bool ratePending=rateSwitchPending();
            const bool frameIdle=gaokun::geniFrameIdle();
            // Do not put the controller to sleep during panel discovery.
            // gRuntimeRate is zero until the session publishes its timing gate.
            const bool stableRate=!liveRate || (gRuntimeRate.hz()==60 || gRuntimeRate.hz()==120);
            const bool frameQuiet=stableRate && (count==0) && !active && !ratePending &&
                                  gaokun::geniFrameQuiet();
            const auto meta=gaokun::geniFrameMeta();
            const bool penRecent=ego_pen::recentForIdleHold();
            // Do not enter hardware IDLE in the middle of an active 0x0c -> 0x06 freq hop.
            if(hxIdle.observeFrame(nowMs,idleEnabled,frameIdle,frameQuiet && !hxFhop.inFlight,penRecent)) {
                const int sent=gaokun::requestEnterIdle();
                hxIdle.onSendResult(sent>0 ? gaokun::HxIdleController::SendOk
                                  : sent<0 ? gaokun::HxIdleController::SendLocked
                                           : gaokun::HxIdleController::SendRetry);
                if(sent<0) hxFhop.onTransportLocked();
            }
            // Master suffix[24] >= 3000 stylus noise gate (fail-open 200 ms lease,
            // immediately cleared when IC enters IDLE or noise drops below 3000).
            if(meta.stylusNoise>GaokunTouchStats::get(gTouch.stylusNoisePeak))
                GaokunTouchStats::set(gTouch.stylusNoisePeak,meta.stylusNoise);
            const bool stylusNoiseRaw=(meta.stylusNoise>=gaokun::geni_frame::kStylusNoiseThreshold);
            if(stylusNoiseRaw) GaokunTouchStats::bump(gTouch.stylusNoiseHits);
            setStylusNoise(stylusNoiseRaw && !hxIdle.cascadeIdle());
            // Always-on charger-noise telemetry + hysteresis-gated 0x0c/0x06 mutual-cap hop.
            const auto hopAction=hxFhop.observeFrame(
                nowMs, fhopEnabled, hxIdle.cascadeIdle(), frameQuiet,
                meta.freqSlot, meta.freqShiftDone, meta.noiseF0, meta.noiseF1);
            if(hopAction==gaokun::HxFreqHopController::HopToSlot0 ||
               hopAction==gaokun::HxFreqHopController::HopToSlot1) {
                const uint8_t target=(hopAction==gaokun::HxFreqHopController::HopToSlot1) ? 1U : 0U;
                const int sent=gaokun::requestFreqPoint(target);
                hxFhop.onHopResult(sent>0 ? gaokun::HxFreqHopController::SendOk
                                 : sent<0 ? gaokun::HxFreqHopController::SendLocked
                                          : gaokun::HxFreqHopController::SendRetry,
                                   nowMs);
                if(sent<0) hxIdle.onTransportLocked();
            } else if(hopAction==gaokun::HxFreqHopController::ClearShiftDone) {
                const int sent=gaokun::requestClearStatus(gaokun::geni_frame::kClearStatusFreqShift);
                hxFhop.onClearResult(sent>0 ? gaokun::HxFreqHopController::SendOk
                                   : sent<0 ? gaokun::HxFreqHopController::SendLocked
                                            : gaokun::HxFreqHopController::SendRetry,
                                     nowMs);
                if(sent<0) hxIdle.onTransportLocked();
            }
            syncIdleStats();
            syncFhopStats();
            const bool idleChanged=(uint32_t(hxIdle.state)!=lastIdleState) ||
                                   (frameIdle && !(hxIdle.idleFrames%2u));
            const bool fhopChanged=!active && (hxFhop.scanFreq!=lastScanFreq ||
                                               hxFhop.fhopCmds!=lastFhopCmds ||
                                               hxFhop.fhopAcks!=lastFhopAcks);
            if((idleChanged || fhopChanged) && GaokunTouchStats::get(gTouch.ready)) {
                lastIdleState=uint32_t(hxIdle.state);
                lastScanFreq=hxFhop.scanFreq;
                lastFhopCmds=hxFhop.fhopCmds;
                lastFhopAcks=hxFhop.fhopAcks;
                lastIrqMode=GaokunTouchStats::get(gTouch.irqMode);
                touch->reportSpi();
            }
        }
        if(geni==1 && !active && count==0) {
            const uint32_t polls=GaokunTouchStats::get(gTouch.polls);
            const uint32_t curIrqMode=GaokunTouchStats::get(gTouch.irqMode);
            if(polls-lastReportPolls>=128U || curIrqMode!=lastIrqMode) {
                lastReportPolls=polls;
                lastIrqMode=curIrqMode;
                touch->reportSpi();
            }
        }
        if(tryRateHandoff())continue;
        if(geni==1) {
            const bool rateWake=pace();
            if(!GaokunTouchStats::get(gTouch.ready))break;
            if(rateWake) {
                if(tryRateHandoff()) continue;
                if(hxIdle.cascadeIdle()) {
                    bool pending=false;
                    (void)waitIcIdle(pending);
                    if(!GaokunTouchStats::get(gTouch.ready)) break;
                    if(pending) continue;
                }
            }
        } else
#endif
        IOSleep(active?1:24);
        if(!GaokunTouchStats::get(gTouch.ready))break;
#if GK3_MAIN
        count=sample();
#else
        count=gaokun::sampleSpi(track);
#endif
    }
    active=false;
    if(filterOn==1) for(auto &f:filters) f.reset();
    gaokun::closeSpi();
#if GK3_MAIN
    hxIdle.reset();
    hxFhop.reset();
    setStylusNoise(false);
    syncIdleStats();
    syncFhopStats();
    ego_pen::forgetSlaveFrames();
    if(!GaokunTouchStats::get(gTouch.ready))break;
    if(geni==1) {
        GaokunTouchStats::set(gTouch.bus,0);
        touch->reportSpi();
    }
    if(!i2cFallbackTried) {
        i2cFallbackTried=true;
        const bool restored=configurePanelWithRetry(3);
        GaokunTouchStats::set(gTouch.bus,restored?1U:0U);
        if(!GaokunTouchStats::get(gTouch.ready))break;
        if(geni==1)touch->reportSpi();
        IOLog("GK3Touch: SPI fallback to I2C ready=%u\n",unsigned(restored));
        if(restored) {
            poll(touch);
            break;
        }
    }
    if(!recoverEnabled)break;
    IOLog("GK3Touch: entering bounded SPI recovery backoff (offline)\n");
    resyncPolicy.reset();
    cadence={};
    hxIdle.reset(true);
    hxFhop.reset(true);
    setStylusNoise(false);
    syncIdleStats();
    syncFhopStats();
    recovery.arm(false);
    const int recoveredCount=gaokun::recoverSpiOffline(
        offlineRecovery,
        []{return GaokunTouchStats::get(gTouch.ready)!=0U;},
        []{return gaokun_ec_is_lid_closed()!=0U;},
        gaokun::openSpi,
        [&]{return geni==1?gaokun::sampleSpiFirst(track,hdr):gaokun::sampleSpi(track);},
        gaokun::closeSpi,
        [&](unsigned attempt,bool opened,int rc) {
            if(geni==1 && GaokunTouchStats::get(gTouch.ready)) {
                GaokunTouchStats::set(gTouch.bus,0);
                touch->reportSpi();
            }
            if(gaokun::SpiOfflineRecovery::shouldLog(attempt)) {
                IOLog("GK3Touch: SPI offline probe #%u failed open=%u rc=%d\n",
                      attempt,unsigned(opened),rc);
            }
        },
        [](unsigned ms){IOSleep(ms);});
    if(recoveredCount<0)break;
    const unsigned took=offlineRecovery.attempts;
    offlineRecovery.reset();
    GaokunTouchStats::bump(gTouch.recoveries);
    GaokunTouchStats::bump(gTouch.offlineRecoveries);
    if(geni==1 && GaokunTouchStats::get(gTouch.ready))touch->reportSpi();
    IOLog("GK3Touch: SPI recovered after %u offline probe(s) bus=%u\n",
          took,GaokunTouchStats::get(gTouch.bus));
    count=recoveredCount;
    continue;
#else
    break;
#endif
    }
    touch->release();
    return true;
}
#endif
void start(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-touch");
    unsigned i2cAttempts=1;
#if GK3_SPI
#if GK3_MAIN
    unsigned spi=0, digitizer=0, survey=0, recoverOn=1U;
    GK_BOOT_ARG("gaokun-touch-spi",&spi,sizeof(spi));
    PE_parse_boot_argn("gaokun-se6-probe",&survey,sizeof(survey));
    GK_BOOT_ARG("gaokun-digitizer",&digitizer,sizeof(digitizer));
    PE_parse_boot_argn("gaokun-touch-recover",&recoverOn,sizeof(recoverOn));
    const bool wantSpi=(spi==1 && survey==0 && digitizer==1);
    if(wantSpi) {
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
    } else {
        IOLog("GK3Touch: controller unavailable\n");
#if GK3_SPI && GK3_MAIN
        if (wantSpi && recoverOn != 0U) {
            GaokunTouchStats::set(gTouch.bus,0);
            gaokun::SpiOfflineRecovery coldRecovery{};
            for (;;) {
                IOSleep(coldRecovery.nextBackoffMs());
                while (gaokun_ec_is_lid_closed() != 0U) IOSleep(100);
                if (runSpi()) break;
                if (gaokun::SpiOfflineRecovery::shouldLog(coldRecovery.attempts))
                    IOLog("GK3Touch: cold SPI retry #%u failed\n", coldRecovery.attempts);
            }
        }
#endif
    }
    thread_terminate(current_thread());
}
}
extern "C" void gaokun_touch_start(void) {
    unsigned enabled=0;
    if (!PE_parse_boot_argn("gaokun-touch",&enabled,sizeof(enabled)) || enabled!=1) return;
#if GK3_MAIN
    ego_pen::start();
#endif
    // GENI SPI PIO transfers a 5,135-byte HX83121A frame in one CS window (~4.3 ms).
    // Running at BASEPRI_UTILITY (20 -> TH_BUCKET_SHARE_UT) sits 11 levels below
    // sched-daemon-ecore=1 launchd daemons (DF=31) on the E-cluster with E->P mig=0,
    // causing 141 ms - 2.55 s boot-storm preemption stalls and mid-transfer SRAM tears.
    // kGaokunPriHidPoll (47 = BASEPRI_FOREGROUND) is the lowest TH_BUCKET_FIXPRI
    // priority: strictly above all user timeshare buckets (FG/IN/DF/UT/BG) with
    // symmetric P<->E spill, while remaining below WindowServer (55..63) and kernel (81).
    // Override with gaokun-touch-prio=<4..95>.
    unsigned prio=static_cast<unsigned>(kGaokunPriHidPoll);
    PE_parse_boot_argn("gaokun-touch-prio",&prio,sizeof(prio));
    if (prio < 4u || prio > 95u) prio = static_cast<unsigned>(kGaokunPriHidPoll);
#if GK3_NATIVE_TOUCH
    GaokunTouchStats::set(gTouch.prio,prio);
#endif
    thread_t thread=nullptr;
    if (kernel_thread_start_priority(start,nullptr,static_cast<integer_t>(prio),&thread)==KERN_SUCCESS)
        thread_deallocate(thread);
}
