// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native macOS 27.3 IOHIDEventService bridge for SC8280XP (gaokun3) SLPI TCS3701
// Ambient Light Sensor -> CoreBrightness (corebrightnessd) / IOHIDEventSystem.
//
// Invariants:
//   - Strictly gated on gk-slpi-pre=0 (injected by SlpiTrial.efi) and gk-slpi != 0,
//     AND only published once GaokunSlpi has streamed real TCS3701 samples.
//     Zero daily boot-args growth, zero IOHIDFamily loads or nodes on daily boots.
//   - Uses ABI-verified 326-slot OriginalHidEventServiceABI.h and integer-only
//     IOHIDEvent::ambientLightSensorEvent() (zero FP/NEON, zero new prelink kexts).
//   - Strictly zero-fabrication: copyEvent() returns nullptr and CurrentLux is
//     removed whenever SLPI samples are absent, faulted, or >10 s stale.
//   - Zero thermalmonitord collision (0xFF00/4, private non-4CC LocationID 0x00010101).
#include "GaokunSlpiAlsModel.h"
#include "OriginalHidEventServiceABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/clock.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void gaokun_slpi_als_static_init(void) __asm__("__GLOBAL__sub_I_GaokunSlpiAls.cpp");
void gaokun_slpi_als_poll_start(void);
void gaokun_slpi_als_get_diag(uint32_t *state, uint32_t *tx, uint32_t *cp,
                              uint32_t *sp, uint32_t *ri, int32_t *lux);

__attribute__((weak)) bool gaokun_slpi_als_ready(void) {
    return false;
}
__attribute__((weak)) bool gaokun_slpi_als_read_sample(gaokun::slpi_als::AlsSample *out) {
    if (out) *out = gaokun::slpi_als::AlsSample{};
    return false;
}
}

namespace {
using namespace gaokun::slpi_als;

// Trivial POD globals (zero __mod_init_func / __cxa_atexit beyond OSDefineMetaClass).
// gStartState: 0=uninitialized, 1=started or failed-closed, 2=disabled by boot-arg.
volatile uint32_t gStartState       = 0u;
volatile uint32_t gDiagState        = 0u;
volatile uint32_t gDiagTx           = 0u;
volatile uint32_t gDiagCopy         = 0u;
volatile uint32_t gDiagSetProps     = 0u;
volatile uint32_t gDiagReportIntUs  = kDefaultReportIntervalUs;
volatile int32_t  gDiagLastLux      = -1;

uint64_t monotonicMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

OSArray *makeUsagePairs(uint32_t usagePage, uint32_t usage) {
    OSArray *arr = OSArray::withCapacity(1u);
    OSDictionary *pair = OSDictionary::withCapacity(2u);
    OSNumber *pageNum = OSNumber::withNumber(usagePage, 32u);
    OSNumber *usageNum = OSNumber::withNumber(usage, 32u);
    bool ok = arr && pair && pageNum && usageNum &&
              pair->setObject("DeviceUsagePage", pageNum) &&
              pair->setObject("DeviceUsage", usageNum) &&
              arr->setObject(pair);
    OSSafeReleaseNULL(usageNum);
    OSSafeReleaseNULL(pageNum);
    OSSafeReleaseNULL(pair);
    if (!ok) {
        OSSafeReleaseNULL(arr);
        return nullptr;
    }
    return arr;
}

bool metaClassExists(const char *name) {
    const OSSymbol *sym = OSSymbol::withCString(name);
    const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    OSSafeReleaseNULL(sym);
    return mc != nullptr;
}

void publishStatus(IOService *target, const char *text) {
    if (!target || !text) return;
    if (OSString *str = OSString::withCString(text)) {
        target->setProperty("GaokunSlpiAls", str);
        str->release();
    }
}

} // namespace

class GaokunSlpiAlsNub : public IOService {
    OSDeclareDefaultStructors(GaokunSlpiAlsNub)
    IOWorkLoop *workLoop_ = nullptr;
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        workLoop_ = IOWorkLoop::workLoop();
        return workLoop_ != nullptr;
    }
    void stop(IOService *provider) override {
        IOService::stop(provider);
    }
    void free() override {
        OSSafeReleaseNULL(workLoop_);
        IOService::free();
    }
    IOWorkLoop *getWorkLoop() const override {
        return workLoop_;
    }
};

class GaokunSlpiAlsHid : public IOHIDEventService {
    OSDeclareDefaultStructors(GaokunSlpiAlsHid)

    GaokunSlpiAlsNub   *nub_              = nullptr;
    IOTimerEventSource *timer_            = nullptr;
    OSString           *transport_        = nullptr;
    OSString           *manufacturer_     = nullptr;
    OSString           *product_          = nullptr;
    OSArray            *usagePairs_       = nullptr;
    volatile uint32_t   reportIntervalUs_ = kDefaultReportIntervalUs;
    volatile uint32_t   stopped_          = 0u;
    bool                forceDispatch_    = true;
    uint32_t            lastArmedMs_      = kInitialTickMs;
    DispatchTracker     tracker_{};

    IOHIDEvent *createLiveEvent(AlsReading &outReading) {
        AlsSample sample{};
        outReading = AlsReading{};
        if (!gaokun_slpi_als_read_sample(&sample)) return nullptr;
        outReading = evaluateSample(sample, monotonicMs());
        if (!outReading.valid) return nullptr;
        const uint64_t ts = outReading.tsAbs ? outReading.tsAbs : mach_absolute_time();
        return IOHIDEvent::ambientLightSensorEvent(ts, outReading.lux, outReading.ch0, 0u, 0u, 0u, 0u);
    }

    static IOReturn stopAction(OSObject *owner, void *, void *, void *, void *) {
        auto *self = OSDynamicCast(GaokunSlpiAlsHid, owner);
        if (!self) return kIOReturnSuccess;
        __atomic_store_n(&self->stopped_, 1u, __ATOMIC_RELEASE);
        if (IOTimerEventSource *t = self->timer_) {
            self->timer_ = nullptr;
            t->cancelTimeout();
            if (IOWorkLoop *wl = self->getWorkLoop()) {
                wl->removeEventSource(t);
            }
            t->release();
        }
        if (self->tracker_.hasCurrentLux) {
            self->removeProperty("CurrentLux");
            self->tracker_.hasCurrentLux = false;
            self->tracker_.lastCurrentLux = 0u;
        }
        return kIOReturnSuccess;
    }

    void stopTimerGated() {
        __atomic_store_n(&stopped_, 1u, __ATOMIC_RELEASE);
        if (IOWorkLoop *wl = getWorkLoop()) {
            (void)wl->runAction(&GaokunSlpiAlsHid::stopAction, this);
        } else if (IOTimerEventSource *t = timer_) {
            timer_ = nullptr;
            t->cancelTimeout();
            t->release();
        }
    }

    static IOReturn rearmAction(OSObject *owner, void *, void *, void *, void *) {
        auto *self = OSDynamicCast(GaokunSlpiAlsHid, owner);
        if (!self || __atomic_load_n(&self->stopped_, __ATOMIC_ACQUIRE) != 0u ||
            !self->timer_ || self->isInactive()) {
            return kIOReturnOffline;
        }
        self->timer_->cancelTimeout();
        const uint32_t us = __atomic_load_n(&self->reportIntervalUs_, __ATOMIC_ACQUIRE);
        const uint32_t ms = reportIntervalToTimerMs(us);
        if (ms > 0u) {
            self->forceDispatch_ = true;
            self->lastArmedMs_ = kWakeTickMs;
            self->timer_->setTimeoutMS(kWakeTickMs);
        }
        return kIOReturnSuccess;
    }

    static void tickFired(OSObject *owner, IOTimerEventSource *sender) {
        auto *self = OSDynamicCast(GaokunSlpiAlsHid, owner);
        if (!self || __atomic_load_n(&self->stopped_, __ATOMIC_ACQUIRE) != 0u ||
            !self->timer_ || self->isInactive()) {
            return;
        }

        const uint32_t us = __atomic_load_n(&self->reportIntervalUs_, __ATOMIC_ACQUIRE);
        const uint32_t intervalMs = reportIntervalToTimerMs(us);

        AlsSample sample{};
        const bool haveRaw = gaokun_slpi_als_read_sample(&sample);
        const AlsReading r = haveRaw ? evaluateSample(sample, monotonicMs()) : AlsReading{};

        if (!r.valid) {
            if (self->tracker_.hasCurrentLux) {
                self->removeProperty("CurrentLux");
                self->tracker_.hasCurrentLux = false;
                self->tracker_.lastCurrentLux = 0u;
            }
            self->tracker_.lastSeq = 0u;
            self->tracker_.quietMs = 0u;
            __atomic_store_n(&gDiagLastLux, -1, __ATOMIC_RELAXED);
        } else {
            if (!self->tracker_.hasCurrentLux || self->tracker_.lastCurrentLux != r.lux) {
                self->setProperty("CurrentLux", uint64_t(r.lux), 32u);
                self->tracker_.hasCurrentLux = true;
                self->tracker_.lastCurrentLux = r.lux;
            }
            __atomic_store_n(&gDiagLastLux, static_cast<int32_t>(r.lux), __ATOMIC_RELAXED);

            if (intervalMs > 0u) {
                const bool force = self->forceDispatch_;
                const uint32_t elapsed = self->lastArmedMs_;
                if (shouldDispatchOnTick(self->tracker_, sample.seq, elapsed, force)) {
                    self->forceDispatch_ = false;
                    const uint64_t ts = r.tsAbs ? r.tsAbs : mach_absolute_time();
                    if (IOHIDEvent *ev = IOHIDEvent::ambientLightSensorEvent(
                            ts, r.lux, r.ch0, 0u, 0u, 0u, 0u)) {
                        self->dispatchEvent(ev, 0u);
                        ev->release();
                        __atomic_add_fetch(&gDiagTx, 1u, __ATOMIC_RELAXED);
                    }
                }
            }
        }

        if (intervalMs > 0u && sender &&
            __atomic_load_n(&self->stopped_, __ATOMIC_ACQUIRE) == 0u && !self->isInactive()) {
            self->lastArmedMs_ = intervalMs;
            sender->setTimeoutMS(intervalMs);
        }
    }

public:
    bool configure(GaokunSlpiAlsNub *nub) {
        if (!nub) return false;
        if (!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, kAlsLocationId,
                                  kAlsTransport, kAlsManufacturer, kAlsProduct)) {
            return false;
        }
        transport_ = OSString::withCString(kAlsTransport);
        manufacturer_ = OSString::withCString(kAlsManufacturer);
        product_ = OSString::withCString(kAlsProduct);
        usagePairs_ = makeUsagePairs(kUsagePageAppleVendor, kUsageAmbientLight);
        if (!transport_ || !manufacturer_ || !product_ || !usagePairs_) {
            OSSafeReleaseNULL(usagePairs_);
            OSSafeReleaseNULL(product_);
            OSSafeReleaseNULL(manufacturer_);
            OSSafeReleaseNULL(transport_);
            return false;
        }
        nub->retain();
        nub_ = nub;
        return true;
    }

    void free() override {
        stopTimerGated();
        OSSafeReleaseNULL(usagePairs_);
        OSSafeReleaseNULL(product_);
        OSSafeReleaseNULL(manufacturer_);
        OSSafeReleaseNULL(transport_);
        OSSafeReleaseNULL(nub_);
        IOHIDEventService::free();
    }

    IOWorkLoop *getWorkLoop() const override {
        return nub_ ? nub_->getWorkLoop() : nullptr;
    }

    bool handleStart(IOService *provider) override {
        if (!IOHIDEventService::handleStart(provider)) return false;

        IOWorkLoop *wl = getWorkLoop();
        timer_ = wl ? IOTimerEventSource::timerEventSource(this, &GaokunSlpiAlsHid::tickFired)
                    : nullptr;
        if (!wl || !timer_ || wl->addEventSource(timer_) != kIOReturnSuccess) {
            OSSafeReleaseNULL(timer_);
            return false;
        }

        // Publish CoreBrightness / IOHIDEventService front-facing ALS properties
        // before IOHIDEventService::start() checks Built-In & calls registerService().
        setProperty("Built-In", true);
        setProperty("HIDServiceSupport", true);
        setProperty("Calibrated", true);
        setProperty("Placement", uint64_t(kAlsPlacementFront), 32u);
        setProperty("Orientation", uint64_t(kAlsOrientationFront), 32u);
        setProperty("IOHIDPlacementType", uint64_t(kAlsPlacementFront), 32u);
        setProperty("IOHIDOrientationType", uint64_t(kAlsOrientationFront), 32u);
        setProperty("ALSSensorType", uint64_t(kAlsSensorTypeLux), 32u);
        setProperty("SensorPropertySupported", uint64_t(kSensorPropertyReportInt), 32u);
        setProperty("QueueSize", uint64_t(kAlsQueueSize), 32u);

        AlsSample sample{};
        if (gaokun_slpi_als_read_sample(&sample)) {
            const AlsReading r = evaluateSample(sample, monotonicMs());
            if (r.valid) {
                setProperty("CurrentLux", uint64_t(r.lux), 32u);
                tracker_.hasCurrentLux = true;
                tracker_.lastCurrentLux = r.lux;
                __atomic_store_n(&gDiagLastLux, static_cast<int32_t>(r.lux), __ATOMIC_RELAXED);
            }
        }

        __atomic_store_n(&stopped_, 0u, __ATOMIC_RELEASE);
        forceDispatch_ = true;
        lastArmedMs_ = kInitialTickMs;
        timer_->setTimeoutMS(kInitialTickMs);
        return true;
    }

    void handleStop(IOService *provider) override {
        stopTimerGated();
        __atomic_store_n(&gDiagState, 0u, __ATOMIC_RELEASE);
        IOHIDEventService::handleStop(provider);
    }

    OSString *getTransport() override { return transport_; }
    UInt32    getLocationID() override { return kAlsLocationId; }
    UInt32    getVendorID() override { return 0u; }
    UInt32    getProductID() override { return 0u; }
    OSString *getManufacturer() override { return manufacturer_; }
    OSString *getProduct() override { return product_; }
    OSArray  *getDeviceUsagePairs() override { return usagePairs_; }
    UInt32    getPrimaryUsagePage() override { return kUsagePageAppleVendor; }
    UInt32    getPrimaryUsage() override { return kUsageAmbientLight; }
    UInt32    getReportInterval() override {
        return __atomic_load_n(&reportIntervalUs_, __ATOMIC_ACQUIRE);
    }

    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) override {
        if (type != kEventTypeAmbientLight) {
            return IOHIDEventService::copyEvent(type, matching, options);
        }
        __atomic_add_fetch(&gDiagCopy, 1u, __ATOMIC_RELAXED);
        AlsReading r{};
        return createLiveEvent(r);
    }

    IOHIDEvent *copyMatchingEvent(OSDictionary *matching) override {
        IOHIDEventType wanted = kEventTypeAmbientLight;
        if (matching) {
            if (auto *num = OSDynamicCast(OSNumber, matching->getObject("EventType"))) {
                wanted = num->unsigned32BitValue();
            }
        }
        return copyEvent(wanted, nullptr, 0u);
    }

    IOReturn setProperties(OSObject *properties) override {
        if (auto *dict = OSDynamicCast(OSDictionary, properties)) {
            if (auto *ri = OSDynamicCast(OSNumber, dict->getObject("ReportInterval"))) {
                const uint32_t nextUs = clampReportIntervalUs(ri->unsigned64BitValue());
                const uint32_t prevUs = __atomic_exchange_n(&reportIntervalUs_, nextUs, __ATOMIC_ACQ_REL);
                __atomic_store_n(&gDiagReportIntUs, nextUs, __ATOMIC_RELAXED);
                __atomic_add_fetch(&gDiagSetProps, 1u, __ATOMIC_RELAXED);
                setProperty("ReportInterval", uint64_t(nextUs), 32u);
                if (shouldRearmOnIntervalChange(prevUs, nextUs) &&
                    __atomic_load_n(&stopped_, __ATOMIC_ACQUIRE) == 0u && !isInactive()) {
                    if (IOWorkLoop *wl = getWorkLoop()) {
                        (void)wl->runAction(&GaokunSlpiAlsHid::rearmAction, this);
                    }
                }
            }
        }
        return IOHIDEventService::setProperties(properties);
    }
};

OSDefineMetaClassAndStructors(GaokunSlpiAlsNub, IOService)
OSDefineMetaClassAndStructors(GaokunSlpiAlsHid, IOHIDEventService)

extern "C" void gaokun_slpi_als_poll_start(void) {
    if (__atomic_load_n(&gStartState, __ATOMIC_ACQUIRE) != 0u) return;

    int32_t pre = -1;
    (void)PE_parse_boot_argn("gk-slpi-pre", &pre, sizeof(pre));
    unsigned opt = 1u;
    (void)PE_parse_boot_argn("gk-slpi", &opt, sizeof(opt));
    if (pre != 0 || opt == 0u) {
        __atomic_store_n(&gStartState, 2u, __ATOMIC_RELEASE);
        return;
    }

    // Wait until GaokunSlpi has discovered TCS3701 and streamed a real sample.
    if (!gaokun_slpi_als_ready()) return;

    if (__atomic_exchange_n(&gStartState, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    const kern_return_t loadRc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    const OSSymbol *esSym = OSSymbol::withCString("IOHIDEventService");
    const OSMetaClass *esMeta = esSym ? OSMetaClass::getMetaClassWithName(esSym) : nullptr;
    OSSafeReleaseNULL(esSym);
    if (!esMeta || esMeta->getClassSize() != sizeof(IOHIDEventService)) {
        IOLog("GaokunSlpiAls: IOHIDEventService ABI unavailable load=0x%x size=%u\n",
              unsigned(loadRc), esMeta ? unsigned(esMeta->getClassSize()) : 0u);
        return;
    }

    if (!metaClassExists("GaokunSlpiAlsNub") && !metaClassExists("GaokunSlpiAlsHid")) {
        void *h = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!h) {
            IOLog("GaokunSlpiAls: OSMetaClass::preModLoad failed\n");
            return;
        }
        gaokun_slpi_als_static_init();
        if (OSMetaClass::postModLoad(h) != kOSReturnSuccess) {
            IOLog("GaokunSlpiAls: OSMetaClass::postModLoad failed\n");
            return;
        }
    }

    IOService *plat = IOService::getPlatform();
    if (!plat) {
        IOLog("GaokunSlpiAls: platform service unavailable\n");
        return;
    }

    GaokunSlpiAlsNub *nub = OSTypeAlloc(GaokunSlpiAlsNub);
    if (!nub) return;
    const bool nubAttached = nub->init() && nub->attach(plat);
    if (!nubAttached || !nub->start(plat)) {
        if (nubAttached) nub->detach(plat);
        OSSafeReleaseNULL(nub);
        IOLog("GaokunSlpiAls: failed to start GaokunSlpiAlsNub\n");
        return;
    }
    nub->registerService();

    GaokunSlpiAlsHid *als = OSTypeAlloc(GaokunSlpiAlsHid);
    if (!als || !als->init() || !als->configure(nub)) {
        OSSafeReleaseNULL(als);
        nub->stop(plat);
        nub->detach(plat);
        OSSafeReleaseNULL(nub);
        IOLog("GaokunSlpiAls: failed to configure GaokunSlpiAlsHid\n");
        return;
    }

    const bool alsAttached = als->attach(nub);
    if (!alsAttached || !als->start(nub)) {
        if (alsAttached) als->detach(nub);
        OSSafeReleaseNULL(als);
        nub->stop(plat);
        nub->detach(plat);
        OSSafeReleaseNULL(nub);
        IOLog("GaokunSlpiAls: failed to start GaokunSlpiAlsHid\n");
        return;
    }

    // IOHIDEventService::start() invoked registerService(kIOServiceAsynchronous);
    // nub attachment retains als, platform attachment retains nub.
    als->release();
    publishStatus(nub, "on=1 usage=0xff00/4 loc=0x00010101");
    __atomic_store_n(&gDiagState, 1u, __ATOMIC_RELEASE);
    nub->release();
    IOLog("GaokunSlpiAls: published TCS3701 IOHIDEventService (0xff00/4 loc=0x%08x)\n",
          unsigned(kAlsLocationId));
}

extern "C" void gaokun_slpi_als_get_diag(uint32_t *state, uint32_t *tx, uint32_t *cp,
                                         uint32_t *sp, uint32_t *ri, int32_t *lux) {
    if (state) *state = __atomic_load_n(&gDiagState, __ATOMIC_ACQUIRE);
    if (tx)    *tx    = __atomic_load_n(&gDiagTx, __ATOMIC_RELAXED);
    if (cp)    *cp    = __atomic_load_n(&gDiagCopy, __ATOMIC_RELAXED);
    if (sp)    *sp    = __atomic_load_n(&gDiagSetProps, __ATOMIC_RELAXED);
    if (ri)    *ri    = __atomic_load_n(&gDiagReportIntUs, __ATOMIC_RELAXED);
    if (lux)   *lux   = __atomic_load_n(&gDiagLastLux, __ATOMIC_RELAXED);
}
