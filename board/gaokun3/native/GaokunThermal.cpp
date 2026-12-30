// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (gaokun3) macOS 27.3 thermal pressure service:
//   - Registers AppleSMCSensorDispatcher + AppleSMCSensorDispatcherUserClient
//     (late metaclass init, entitlement-gated 4-selector 'mTPL' protocol) so
//     thermalmonitord publishes com.apple.system.thermalpressurelevel.
//   - Aggregates all 46 TSENS channels (tsens0..3) + weak EC battery/NTC telemetry
//     via GaokunThermalMap.h (zero I2C or MMIO writes in the SMC/dispatcher path).
//   - Drives IOPMrootDomain kIOPMThermalLevelWarningKey (0/0/0/100/110 with 10 s
//     clear-hold) + kIOPMOverTemp on sustained critical overtemp.
//   - Optional opt-in read-only SPMI EE0 diagnostic probe for pmk8280 adc-tm@3400
//     (PPID 0x034) gated behind gk-spmi-skin=1 (default off; never writes SPMI).
#include "GaokunThermalMap.h"
#include "GaokunSpmi.h"
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#endif

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
int proc_selfpid(void);
void gaokun_thermal_static_init(void) __asm__("__GLOBAL__sub_I_GaokunThermal.cpp");
void gaokun_thermal_start(void);
void gaokun_thermal_tick(void);
uint32_t gaokun_thermal_pressure_level(void);
uint32_t gaokun_video_pressure_level(void);

__attribute__((weak)) unsigned gaokun_cpu_temperatures(int outDeciC[10]) {
    (void)outDeciC;
    return 0u;
}
__attribute__((weak)) unsigned gaokun_gpuss_temperature_cached(int *peakDeciC, int *avgDeciC) {
    if (peakDeciC) *peakDeciC = 0;
    if (avgDeciC) *avgDeciC = 0;
    return 0u;
}
__attribute__((weak)) unsigned gaokun_tsens_ext_temperatures(int outDeciC[8]) {
    (void)outDeciC;
    return 0u;
}
__attribute__((weak)) void gaokun_tsens_poll_all(void) {}
__attribute__((weak)) void gaokun_tsens_set_skin(int, bool) {}
__attribute__((weak)) bool gaokun_ec_battery_telemetry(
    int *tempDeciC, bool *tempValid, unsigned *voltageMv, int *currentMa,
    unsigned *percent, bool *acOnline, bool *charging) {
    (void)tempDeciC; (void)tempValid; (void)voltageMv;
    (void)currentMa; (void)percent; (void)acOnline; (void)charging;
    return false;
}
__attribute__((weak)) uint32_t gaokun_ec_ntc_telemetry(
    int16_t outDeciC[20], int16_t *outMaxDeciC, int16_t *outMedianDeciC) {
    (void)outDeciC;
    if (outMaxDeciC) *outMaxDeciC = gaokun::thermal::kInvalidDeciC;
    if (outMedianDeciC) *outMedianDeciC = gaokun::thermal::kInvalidDeciC;
    return 0u;
}
}

namespace {
using namespace gaokun::thermal;

constexpr uint64_t kMinEvalIntervalMs = 500ULL;

IOLock *gLock = nullptr;
PressureGovernor gGov{};
IopmThermalNotifier gIopm{};
uint64_t gLastEvalMs = 0ULL;
uint64_t gLastPropMs = 0ULL;
volatile uint32_t gThermalStarted = 0u;
volatile uint32_t gPressureLevel = kLevelNominal;
uint32_t gClientOpens = 0u;
uint32_t gClientCloses = 0u;
uint32_t gClientRefused = 0u;
uint32_t gClientReads = 0u;
uint32_t gClientUnsupported = 0u;

uint64_t nowMs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

void probeSpmiAdcTmReadOnly() {
    unsigned probe = 0u;
    PE_parse_boot_argn("gk-spmi-skin", &probe, sizeof(probe));
    if (probe != 1u) return;
    // Strictly read-only EE 0 observer probe of PMK8280 adc-tm@3400 (PPID 0x034).
    // Diagnostic only: never writes SPMI and never injects uncalibrated codes into mTPL.
    int owner = -1;
    const int apid = gaokun_spmi::findApid(0x034u, &owner);
    if (apid < 0) {
        IOLog("GaokunThermal: spmi adc-tm@3400 PPID 0x034 not found\n");
        return;
    }
    uint8_t type = 0, subtype = 0, en = 0;
    const int r1 = gaokun_spmi::readObs8(apid, 0x04u, &type);
    const int r2 = gaokun_spmi::readObs8(apid, 0x05u, &subtype);
    const int r3 = gaokun_spmi::readObs8(apid, 0x46u, &en);
    IOLog("GaokunThermal: spmi adc-tm@3400 apid=%d owner=%d type=0x%x/%d sub=0x%x/%d en=0x%x/%d\n",
          apid, owner, type, r1, subtype, r2, en, r3);
}

void notifyRootDomain(uint32_t level, uint64_t tMs) {
#if defined(XNU_TARGET_OS_OSX) && XNU_TARGET_OS_OSX
    IOPMrootDomain *root = IOService::getPMRootDomain();
    if (!root || !gLock) return;

    IOLockLock(gLock);
    const int32_t prevNotified = gIopm.lastNotified;
    const IopmDecision d = gIopm.step(level, tMs);
    IOLockUnlock(gLock);

    if (d.notifyWarning) {
        if (const OSSymbol *event = OSSymbol::withCString(kIOPMThermalLevelWarningKey)) {
            root->systemPowerEventOccurred(event, d.warningValue);
            event->release();
            IOLog("GaokunThermal: mTPL=%u -> IOPM thermal warning=%u\n", level, d.warningValue);
        } else {
            IOLockLock(gLock);
            if (gIopm.lastNotified == int32_t(d.warningValue)) gIopm.lastNotified = prevNotified;
            IOLockUnlock(gLock);
        }
    }
    if (d.sendOverTemp) {
        IOLog("GaokunThermal: sustained critical overtemp (mTPL=4), requesting kIOPMOverTemp\n");
        root->receivePowerNotification(kIOPMOverTemp);
    }
#else
    (void)level;
    (void)tMs;
#endif
}

struct LiveSample {
    uint32_t level    = kLevelNominal;
    int32_t  socMax   = kInvalidDeciC;
    bool     socValid = false;
    int32_t  gpuPeak  = kInvalidDeciC;
    bool     gpuValid = false;
    int32_t  batDeciC = kInvalidDeciC;
    bool     batValid = false;
    int32_t  skinDeciC = kInvalidDeciC;
    bool     skinValid = false;
    int32_t  ext[kExtCount]{};
    uint32_t extMask  = 0u;
};

// Iris has already polled TSENS. Reuse the same bounded EC snapshots when
// the dispatcher was deliberately disabled, without publishing or ticking it.
PressureInput cachedPressure(LiveSample &out, bool updateSkin) {
    // Optional EC NTC median for skin/board thermal (O(1) lock-guarded snapshot, zero I2C).
    // Always invalidate the cached skin snapshot when EC NTC is invalid/out-of-range so
    // stale hot values are never reconsumed by evaluateThermal() or AppleSMC.
    int16_t ntcMax = kInvalidDeciC, ntcMed = kInvalidDeciC;
    const uint32_t ntcMask = gaokun_ec_ntc_telemetry(nullptr, &ntcMax, &ntcMed);
    if (ntcMask != 0u && ntcMed >= -200 && ntcMed <= 1000) {
        out.skinDeciC = ntcMed;
        out.skinValid = true;
        if (updateSkin) gaokun_tsens_set_skin(ntcMed, true);
    } else {
        if (updateSkin) gaokun_tsens_set_skin(kInvalidDeciC, false);
    }

    int cpuRaw[10]{};
    const unsigned cpuMask = gaokun_cpu_temperatures(cpuRaw);
    for (unsigned i = 1u; i < 10u; ++i) {
        if (cpuMask & (1u << i)) foldMax(out.socValid, out.socMax, true, cpuRaw[i]);
    }

    int gpuPk = 0, gpuAvg = 0;
    if (gaokun_gpuss_temperature_cached(&gpuPk, &gpuAvg) != 0u) {
        out.gpuPeak = gpuPk;
        out.gpuValid = true;
        foldMax(out.socValid, out.socMax, true, gpuPk);
    }

    int extRaw[kExtCount]{};
    const unsigned extMask = gaokun_tsens_ext_temperatures(extRaw);
    out.extMask = extMask;
    for (unsigned i = 0; i < kExtCount; ++i) {
        out.ext[i] = (extMask & (1u << i)) ? extRaw[i] : kInvalidDeciC;
        if (i != kExtSkin && (extMask & (1u << i))) {
            foldMax(out.socValid, out.socMax, true, extRaw[i]);
        }
    }
    if (updateSkin && !out.skinValid && (extMask & (1u << kExtSkin)) &&
        extRaw[kExtSkin] >= -200 && extRaw[kExtSkin] <= 1000) {
        out.skinDeciC = extRaw[kExtSkin];
        out.skinValid = true;
    }

    int bTemp = 0;
    bool bTempOk = false;
    if (gaokun_ec_battery_telemetry(&bTemp, &bTempOk, nullptr, nullptr, nullptr, nullptr, nullptr) &&
        bTempOk && bTemp >= -200 && bTemp <= 1000) {
        out.batDeciC = bTemp;
        out.batValid = true;
    }

    PressureInput in{};
    in.socDeciC  = out.socMax;
    in.socValid  = out.socValid;
    in.skinDeciC = out.skinDeciC;
    in.skinValid = out.skinValid;
    in.batDeciC  = out.batDeciC;
    in.batValid  = out.batValid;
    return in;
}

// Evaluate sensors & step pressure governor (caller does NOT hold gLock).
LiveSample evaluateThermal(bool forcePoll) {
    LiveSample out{};
    const uint64_t tMs = nowMs();

    if (!forcePoll && gLock) {
        IOLockLock(gLock);
        if (gLastEvalMs && tMs >= gLastEvalMs && (tMs - gLastEvalMs) < kMinEvalIntervalMs) {
            out.level = gGov.level;
            IOLockUnlock(gLock);
            return out;
        }
        IOLockUnlock(gLock);
    }

    // Refresh TSENS2/3 read-only snapshot (tsens0/1 are refreshed by gaokun-epss).
    gaokun_tsens_poll_all();

    PressureInput in = cachedPressure(out, true);
    in.nowMs     = tMs;

    uint32_t level = kLevelNominal;
    if (gLock) {
        IOLockLock(gLock);
        level = gGov.step(in);
        gLastEvalMs = tMs;
        IOLockUnlock(gLock);
    }
    __atomic_store_n(&gPressureLevel, level, __ATOMIC_RELEASE);
    out.level = level;
    notifyRootDomain(level, tMs);
    return out;
}

void publishProperty(const LiveSample &s) {
    const uint64_t tMs = nowMs();
    if (gLock) {
        IOLockLock(gLock);
        if (gLastPropMs && tMs >= gLastPropMs && (tMs - gLastPropMs) < 1800ULL) {
            IOLockUnlock(gLock);
            return;
        }
        gLastPropMs = tMs;
        IOLockUnlock(gLock);
    }
    IOService *plat = IOService::getPlatform();
    if (!plat) return;

    auto valOf = [](bool ok, int32_t v) -> int { return ok ? int(v) : -999; };
    auto extOf = [&](ExtSlot slot) -> int {
        return (s.extMask & (1u << slot)) ? int(s.ext[slot]) : -999;
    };
    char buf[192];
    snprintf(buf, sizeof(buf),
             "mTPL=%u soc=%d gpu=%d nsp=%d ddr=%d nvme=%d wifi=%d bat=%d skin=%d open=%u rd=%u ref=%u",
             s.level,
             valOf(s.socValid, s.socMax),
             valOf(s.gpuValid, s.gpuPeak),
             extOf(kExtNsp),
             extOf(kExtDram),
             extOf(kExtNvme),
             extOf(kExtWifi),
             valOf(s.batValid, s.batDeciC),
             valOf(s.skinValid, s.skinDeciC),
             __atomic_load_n(&gClientOpens, __ATOMIC_RELAXED),
             __atomic_load_n(&gClientReads, __ATOMIC_RELAXED),
             __atomic_load_n(&gClientRefused, __ATOMIC_RELAXED));
    if (OSString *str = OSString::withCString(buf)) {
        plat->setProperty("GaokunThermal", str);
        str->release();
    }
}

} // namespace

class AppleSMCSensorDispatcher : public IOService {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcher)
public:
    bool publish() {
        setProperty("IOUserClientClass", "AppleSMCSensorDispatcherUserClient");
        registerService();
        return true;
    }
};

class AppleSMCSensorDispatcherUserClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCSensorDispatcherUserClient)
    int fPid = 0;

    static IOReturn sCount(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args || !args->scalarOutput || args->scalarOutputCount < 1u)
            return kIOReturnBadArgument;
        args->scalarOutput[0] = kDispatcherKeyCount;
        return kIOReturnSuccess;
    }

    static IOReturn sKeys(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args || !args->structureOutput || args->structureOutputSize < kDispatcherArrayBytes)
            return kIOReturnBadArgument;
        uint32_t keys[kDispatcherSlots];
        fillDispatcherKeys(keys);
        memcpy(args->structureOutput, keys, sizeof(keys));
        return kIOReturnSuccess;
    }

    static IOReturn sValues(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args || !args->structureOutput || args->structureOutputSize < kDispatcherArrayBytes)
            return kIOReturnBadArgument;
        const LiveSample sample = evaluateThermal(false);
        uint32_t values[kDispatcherSlots];
        fillDispatcherValues(values, sample.level);
        memcpy(args->structureOutput, values, sizeof(values));
        __atomic_fetch_add(&gClientReads, 1u, __ATOMIC_RELAXED);
        return kIOReturnSuccess;
    }

    static IOReturn sWrite(OSObject *, void *, IOExternalMethodArguments *args) {
        if (!args || !validateDispatcherWrite(
                         static_cast<const uint8_t *>(args->structureInput),
                         args->structureInputSize))
            return kIOReturnBadArgument;
        return kIOReturnSuccess;
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type) override {
        OSObject *ent = copyClientEntitlement(task, kDispatcherEntitlement);
        const bool entitled = (ent == kOSBooleanTrue);
        OSSafeReleaseNULL(ent);
        if (!entitled) {
            __atomic_fetch_add(&gClientRefused, 1u, __ATOMIC_RELAXED);
            return false;
        }
        if (!IOUserClient::initWithTask(task, security, type)) return false;
        fPid = proc_selfpid();
        return true;
    }

    bool start(IOService *provider) override {
        if (!OSDynamicCast(AppleSMCSensorDispatcher, provider) || !IOUserClient::start(provider))
            return false;
        setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
        __atomic_fetch_add(&gClientOpens, 1u, __ATOMIC_RELAXED);
        return true;
    }

    IOReturn clientClose() override {
        __atomic_fetch_add(&gClientCloses, 1u, __ATOMIC_RELAXED);
        terminate();
        return kIOReturnSuccess;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        static const IOExternalMethodDispatch kMethods[kDispatcherSelectors] = {
            { &AppleSMCSensorDispatcherUserClient::sCount,  0, 0,                     1, 0                     },
            { &AppleSMCSensorDispatcherUserClient::sKeys,   0, 0,                     0, kDispatcherArrayBytes },
            { &AppleSMCSensorDispatcherUserClient::sValues, 0, 0,                     0, kDispatcherArrayBytes },
            { &AppleSMCSensorDispatcherUserClient::sWrite,  0, kDispatcherWriteBytes, 0, 0                     },
        };
        if (selector >= kDispatcherSelectors) {
            __atomic_fetch_add(&gClientUnsupported, 1u, __ATOMIC_RELAXED);
            return kIOReturnUnsupported;
        }
        return IOUserClient::externalMethod(
            selector, args, const_cast<IOExternalMethodDispatch *>(&kMethods[selector]), this, nullptr);
    }
};

OSDefineMetaClassAndStructors(AppleSMCSensorDispatcher, IOService)
OSDefineMetaClassAndStructors(AppleSMCSensorDispatcherUserClient, IOUserClient)

extern "C" uint32_t gaokun_thermal_pressure_level(void) {
    // The AppleSMC snapshot distinguishes unavailable from a valid nominal zero.
    if (__atomic_load_n(&gThermalStarted, __ATOMIC_ACQUIRE) != 2u) return UINT32_MAX;
    return __atomic_load_n(&gPressureLevel, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t gaokun_video_pressure_level(void) {
    const uint32_t level = gaokun_thermal_pressure_level();
    if (level != UINT32_MAX) return level;
    unsigned enabled = 1u;
    if (!PE_parse_boot_argn("gk-therm", &enabled, sizeof(enabled)) || enabled) return UINT32_MAX;
    LiveSample sample{};
    const PressureInput in = cachedPressure(sample, false);
    const uint32_t raw = PressureGovernor::rawEscalateLevel(in);
    // A hot rail vetoes even if another sensor is missing. Only complete
    // snapshots may qualify for warm starts without the pressure governor.
    if (raw >= kLevelTrapping) return raw;
    return in.socValid && in.skinValid && in.batValid ? raw : UINT32_MAX;
}

extern "C" void gaokun_thermal_tick(void) {
    if (__atomic_load_n(&gThermalStarted, __ATOMIC_ACQUIRE) != 2u) return;
    const LiveSample s = evaluateThermal(true);
    publishProperty(s);
}

extern "C" void gaokun_thermal_start(void) {
    unsigned en = 1u;
    PE_parse_boot_argn("gk-therm", &en, sizeof(en));
    if (en == 0u) return;
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gThermalStarted, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    IOService *plat = IOService::getPlatform();
    if (!plat) {
        __atomic_store_n(&gThermalStarted, 0u, __ATOMIC_RELEASE);
        return;
    }

    gLock = IOLockAlloc();
    if (!gLock) {
        IOLog("GaokunThermal: IOLockAlloc failed\n");
        return;
    }

    probeSpmiAdcTmReadOnly();

    auto failStart = []() {
        if (gLock) {
            IOLockFree(gLock);
            gLock = nullptr;
        }
    };

    static const char *const kClassNames[2] = {
        "AppleSMCSensorDispatcher",
        "AppleSMCSensorDispatcherUserClient",
    };
    for (const char *name : kClassNames) {
        const OSSymbol *sym = OSSymbol::withCString(name);
        const bool taken = sym && OSMetaClass::getMetaClassWithName(sym);
        OSSafeReleaseNULL(sym);
        if (taken) {
            IOLog("GaokunThermal: class %s already registered\n", name);
            failStart();
            return;
        }
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("GaokunThermal: preModLoad failed\n");
        failStart();
        return;
    }
    gaokun_thermal_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        IOLog("GaokunThermal: postModLoad failed\n");
        failStart();
        return;
    }

    AppleSMCSensorDispatcher *svc = OSTypeAlloc(AppleSMCSensorDispatcher);
    if (!svc || !svc->init()) {
        OSSafeReleaseNULL(svc);
        IOLog("GaokunThermal: alloc/init failed\n");
        failStart();
        return;
    }
    if (!svc->attach(plat) || !svc->start(plat) || !svc->publish()) {
        svc->detach(plat);
        svc->release();
        IOLog("GaokunThermal: attach/start failed\n");
        failStart();
        return;
    }
    svc->release(); // platform attachment retains the service

    __atomic_store_n(&gThermalStarted, 2u, __ATOMIC_RELEASE);
    const LiveSample initial = evaluateThermal(true);
    publishProperty(initial);
    IOLog("GaokunThermal: registered AppleSMCSensorDispatcher ('mTPL'=%u)\n", initial.level);
}
