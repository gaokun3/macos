// SPDX-License-Identifier: BSD-2-Clause-Patent
// Native Apple Silicon IOHIDEventService sensor bus for SC8280XP (gaokun3) macOS 27.3.
// - Publishes a single parent GaokunHidSensorBus owning ONE shared IOWorkLoop
//   and 14 curated, zero-duplication GaokunHidSensor (IOHIDEventService) children.
// - Lazy O(1) copyEvent() backed strictly by existing in-memory TSENS rawT0..3 and
//   EC telemetry caches: zero extra MMIO, zero I2C, zero polling threads, 0% idle CPU.
// - Returns nullptr when underlying sample is stale/absent (strictly zero-fabrication;
//   per-source monotonic TTLs: TSENS 10 s, EC battery 30 s, EC 20-ch NTC 45 s).
// - Private non-4CC LocationIDs (0x00010001..0x0001000E) and honest Qualcomm/Huawei
//   Product names guarantee 100% zero collision with thermalmonitord (K114cAP / MAC).
// - Rollback switch: gaokun-hid-sensors=0 disables registration (0 B daily boot-args).
#include "GaokunHidSensorsModel.h"
#include "OriginalHidEventServiceABI.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOWorkLoop.h>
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
void gaokun_hid_sensors_static_init(void) __asm__("__GLOBAL__sub_I_GaokunHidSensors.cpp");
void gaokun_hid_sensors_start(void);

__attribute__((weak)) bool gaokun_tsens_snapshot_raw(gaokun::thermal::TsensRaw46 *out) {
    (void)out;
    return false;
}
__attribute__((weak)) uint32_t gaokun_ec_ntc_telemetry(
    int16_t outDeciC[20], int16_t *outMaxDeciC, int16_t *outMedianDeciC) {
    (void)outDeciC;
    if (outMaxDeciC) *outMaxDeciC = gaokun::thermal::kInvalidDeciC;
    if (outMedianDeciC) *outMedianDeciC = gaokun::thermal::kInvalidDeciC;
    return 0u;
}
__attribute__((weak)) bool gaokun_ec_battery_telemetry(
    int *tempDeciC, bool *tempValid, unsigned *voltageMv, int *currentMa,
    unsigned *percent, bool *acOnline, bool *charging) {
    (void)tempDeciC; (void)tempValid; (void)voltageMv;
    (void)currentMa; (void)percent; (void)acOnline; (void)charging;
    return false;
}
}

namespace {
using namespace gaokun::hid_sensors;

volatile uint32_t gStarted = 0u;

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

SensorSources readSourcesFor(SourceClass srcClass) {
    SensorSources src{};
    switch (srcClass) {
        case kSourceTsens:
            src.tsensValid = gaokun_tsens_snapshot_raw(&src.tsens);
            break;
        case kSourceEcNtc: {
            int16_t maxDeciC = gaokun::thermal::kInvalidDeciC;
            int16_t medDeciC = gaokun::thermal::kInvalidDeciC;
            const uint32_t mask = gaokun_ec_ntc_telemetry(nullptr, &maxDeciC, &medDeciC);
            if (mask != 0u) {
                src.ecNtcMedianDeciC = medDeciC;
                src.ecNtcValid = true;
            }
            break;
        }
        case kSourceEcBat: {
            int batTemp = 0;
            bool batTempOk = false;
            unsigned batMv = 0u;
            if (gaokun_ec_battery_telemetry(&batTemp, &batTempOk, &batMv,
                                            nullptr, nullptr, nullptr, nullptr)) {
                src.ecBatTempDeciC = batTemp;
                src.ecBatTempValid = batTempOk;
                src.ecBatVoltMv = batMv;
                src.ecBatVoltValid = (batMv != 0u);
            }
            break;
        }
        default:
            break;
    }
    return src;
}

} // namespace

class GaokunHidSensorBus : public IOService {
    OSDeclareDefaultStructors(GaokunHidSensorBus)
    IOWorkLoop *workLoop_ = nullptr;
public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        workLoop_ = IOWorkLoop::workLoop();
        if (!workLoop_) return false;
        return true;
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

class GaokunHidSensor : public IOHIDEventService {
    OSDeclareDefaultStructors(GaokunHidSensor)
    GaokunHidSensorBus *bus_ = nullptr;
    gaokun::hid_sensors::SensorId id_ = gaokun::hid_sensors::kCpuSilver;
    OSString *transport_ = nullptr;
    OSString *manufacturer_ = nullptr;
    OSString *product_ = nullptr;
    OSArray  *usagePairs_ = nullptr;

    const gaokun::hid_sensors::SensorSpec &spec() const {
        return gaokun::hid_sensors::kSensors[id_];
    }

public:
    bool configure(GaokunHidSensorBus *bus, gaokun::hid_sensors::SensorId id) {
        if (!bus || id >= gaokun::hid_sensors::kSensorCount) return false;
        const auto &s = gaokun::hid_sensors::kSensors[id];
        if (!gaokun::hid_sensors::isThermalMonitorSafe(s)) return false;
        transport_ = OSString::withCString(s.transport);
        manufacturer_ = OSString::withCString(s.manufacturer);
        product_ = OSString::withCString(s.product);
        usagePairs_ = makeUsagePairs(s.usagePage, s.usage);
        if (!transport_ || !manufacturer_ || !product_ || !usagePairs_) {
            OSSafeReleaseNULL(usagePairs_);
            OSSafeReleaseNULL(product_);
            OSSafeReleaseNULL(manufacturer_);
            OSSafeReleaseNULL(transport_);
            return false;
        }
        bus->retain();
        bus_ = bus;
        id_ = id;
        return true;
    }

    void free() override {
        OSSafeReleaseNULL(usagePairs_);
        OSSafeReleaseNULL(product_);
        OSSafeReleaseNULL(manufacturer_);
        OSSafeReleaseNULL(transport_);
        OSSafeReleaseNULL(bus_);
        IOHIDEventService::free();
    }

    IOWorkLoop *getWorkLoop() const override {
        return bus_ ? bus_->getWorkLoop() : nullptr;
    }

    bool handleStart(IOService *provider) override {
        (void)provider;
        setProperty("Built-In", true);
        setProperty("ReportInterval", 0ULL, 32u);
        setProperty("QueueSize", 0ULL, 32u);
        return true;
    }

    OSString *getTransport() override { return transport_; }
    UInt32    getLocationID() override { return spec().locationId; }
    UInt32    getVendorID() override { return 0u; }
    UInt32    getProductID() override { return 0u; }
    OSString *getManufacturer() override { return manufacturer_; }
    OSString *getProduct() override { return product_; }
    OSArray  *getDeviceUsagePairs() override { return usagePairs_; }
    UInt32    getPrimaryUsagePage() override { return spec().usagePage; }
    UInt32    getPrimaryUsage() override { return spec().usage; }

    IOHIDEvent *copyEvent(IOHIDEventType type, IOHIDEvent *matching, IOOptionBits options) override {
        const auto &s = spec();
        if (type != s.eventType) {
            return IOHIDEventService::copyEvent(type, matching, options);
        }
        const SensorSources src = readSourcesFor(s.source);
        const SensorReading r = gaokun::hid_sensors::extractSensorReading(id_, src);
        if (!r.valid) return nullptr;
        const uint64_t ts = mach_absolute_time();
        if (s.eventType == gaokun::hid_sensors::kEventTypeTemperature) {
            return IOHIDEvent::temperatureEvent(ts, static_cast<IOHIDFixed>(r.fixedQ16), 0u);
        }
        if (s.eventType == gaokun::hid_sensors::kEventTypePower &&
            s.usage == gaokun::hid_sensors::kUsageVoltage) {
            return IOHIDEvent::powerEvent(ts, static_cast<int64_t>(r.fixedQ16),
                                          gaokun::hid_sensors::kPowerTypeVoltage,
                                          gaokun::hid_sensors::kPowerSubTypeNone, 0u);
        }
        return nullptr;
    }

    IOHIDEvent *copyMatchingEvent(OSDictionary *matching) override {
        IOHIDEventType wanted = spec().eventType;
        if (matching) {
            if (auto *num = OSDynamicCast(OSNumber, matching->getObject("EventType"))) {
                wanted = num->unsigned32BitValue();
            }
        }
        return copyEvent(wanted, nullptr, 0u);
    }
};

OSDefineMetaClassAndStructors(GaokunHidSensorBus, IOService)
OSDefineMetaClassAndStructors(GaokunHidSensor, IOHIDEventService)

namespace {
bool metaClassExists(const char *name) {
    const OSSymbol *sym = OSSymbol::withCString(name);
    const OSMetaClass *mc = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    OSSafeReleaseNULL(sym);
    return mc != nullptr;
}

void publishStatus(IOService *target, const char *text) {
    if (!target || !text) return;
    if (OSString *str = OSString::withCString(text)) {
        target->setProperty("GaokunHidSensors", str);
        str->release();
    }
}
} // namespace

extern "C" void gaokun_hid_sensors_start(void) {
    unsigned enable = 1u;
    PE_parse_boot_argn("gaokun-hid-sensors", &enable, sizeof(enable));
    if (enable == 0u) {
        publishStatus(IOService::getPlatform(), "on=0");
        IOLog("GaokunHidSensors: disabled by gaokun-hid-sensors=0\n");
        return;
    }

    if (__atomic_exchange_n(&gStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    const kern_return_t loadRc = OSKextLoadKextWithIdentifier("com.apple.iokit.IOHIDFamily");
    const OSSymbol *esSym = OSSymbol::withCString("IOHIDEventService");
    const OSMetaClass *esMeta = esSym ? OSMetaClass::getMetaClassWithName(esSym) : nullptr;
    OSSafeReleaseNULL(esSym);
    if (!esMeta || esMeta->getClassSize() != sizeof(IOHIDEventService)) {
        IOLog("GaokunHidSensors: IOHIDEventService ABI unavailable load=0x%x size=%u\n",
              unsigned(loadRc), esMeta ? unsigned(esMeta->getClassSize()) : 0u);
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return;
    }

    if (!metaClassExists("GaokunHidSensorBus") && !metaClassExists("GaokunHidSensor")) {
        void *h = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
        if (!h) {
            IOLog("GaokunHidSensors: OSMetaClass::preModLoad failed\n");
            __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
            return;
        }
        gaokun_hid_sensors_static_init();
        if (OSMetaClass::postModLoad(h) != kOSReturnSuccess) {
            IOLog("GaokunHidSensors: OSMetaClass::postModLoad failed\n");
            __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
            return;
        }
    }

    IOService *plat = IOService::getPlatform();
    if (!plat) {
        IOLog("GaokunHidSensors: platform service unavailable\n");
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return;
    }

    GaokunHidSensorBus *bus = OSTypeAlloc(GaokunHidSensorBus);
    if (!bus) {
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return;
    }
    const bool busAttached = bus->init() && bus->attach(plat);
    if (!busAttached || !bus->start(plat)) {
        if (busAttached) bus->detach(plat);
        OSSafeReleaseNULL(bus);
        IOLog("GaokunHidSensors: failed to start GaokunHidSensorBus\n");
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return;
    }
    bus->registerService();

    unsigned startedTemp = 0u;
    unsigned startedVolt = 0u;
    for (unsigned i = 0u; i < gaokun::hid_sensors::kSensorCount; ++i) {
        const auto id = static_cast<gaokun::hid_sensors::SensorId>(i);
        GaokunHidSensor *sensor = OSTypeAlloc(GaokunHidSensor);
        if (!sensor) continue;
        if (!sensor->init() || !sensor->configure(bus, id)) {
            OSSafeReleaseNULL(sensor);
            continue;
        }
        const bool attached = sensor->attach(bus);
        if (attached && sensor->start(bus)) {
            // IOHIDEventService::start() invokes registerService(kIOServiceAsynchronous);
            // bus attachment retains the sensor.
            sensor->release();
            if (gaokun::hid_sensors::kSensors[i].eventType == gaokun::hid_sensors::kEventTypeTemperature) {
                ++startedTemp;
            } else {
                ++startedVolt;
            }
        } else {
            if (attached) sensor->detach(bus);
            OSSafeReleaseNULL(sensor);
        }
    }

    const unsigned started = startedTemp + startedVolt;
    char status[96];
    snprintf(status, sizeof(status), "on=1 n=%u temp=%u volt=%u", started, startedTemp, startedVolt);
    publishStatus(bus, status);
    publishStatus(plat, status);
    bus->release(); // platform attachment retains the bus
    IOLog("GaokunHidSensors: published %u/%u sensors (temp=%u volt=%u, shared IOWorkLoop)\n",
          started, unsigned(gaokun::hid_sensors::kSensorCount), startedTemp, startedVolt);
}
