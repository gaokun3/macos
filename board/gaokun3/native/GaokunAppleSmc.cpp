// SPDX-License-Identifier: MIT
// Clean-room read-only measured hardware telemetry AppleSMC IOKit service and O(1)
// sysctl hw.gaokun.telemetry exporter for SC8280XP (gaokun3) macOS 27.3.
// Registers AppleSMCFamily / AppleSMC / AppleSMCClient via late metaclass init,
// accepting type-0 (libSMC / PerfPowerServices / Stats.app) and type-1 (powerd)
// user clients with zero refused clients and strictly zero I2C/MMIO blocking in SMC calls.
#include "GaokunAppleSmcProto.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
void proc_selfname(char *, int);
void gaokun_smc_static_init(void) __asm__("__GLOBAL__sub_I_GaokunAppleSmc.cpp");
void gaokun_smc_start(void);
int  gaokun_telemetry_read(char *text, size_t capacity);
int  gaokun_telemetry_sysctl_anchor(void);

// Existing baseline telemetry providers on origin/rework.
__attribute__((weak)) unsigned gaokun_cpu_temperatures(int outDeciC[10]) {
    (void)outDeciC;
    return 0u;
}
__attribute__((weak)) unsigned gaokun_gpuss_temperature_cached(int *peakDeciC, int *avgDeciC) {
    if (peakDeciC) *peakDeciC = 0;
    if (avgDeciC) *avgDeciC = 0;
    return 0u;
}
__attribute__((weak)) bool gaokun_ec_battery_telemetry(
    int *tempDeciC, bool *tempValid, unsigned *voltageMv, int *currentMa,
    unsigned *percent, bool *acOnline, bool *charging) {
    (void)tempDeciC; (void)tempValid; (void)voltageMv;
    (void)currentMa; (void)percent; (void)acOnline; (void)charging;
    return false;
}
__attribute__((weak)) uint32_t gaokun_ec_is_lid_closed(void) {
    return 0u;
}

// Weak hooks to S2-a (extended TSENS channels & thermal pressure level).
__attribute__((weak)) unsigned gaokun_tsens_ext_temperatures(int outDeciC[8]) {
    (void)outDeciC;
    return 0u;
}
__attribute__((weak)) uint32_t gaokun_thermal_pressure_level(void) {
    return UINT32_MAX;
}

// Weak hooks to S3-a/b (Huawei EC 20-ch NTC & negotiated UCSI PD contract).
__attribute__((weak)) uint32_t gaokun_ec_ntc_telemetry(
    int16_t outDeciC[20], int16_t *outMaxDeciC, int16_t *outMedianDeciC) {
    (void)outDeciC;
    if (outMaxDeciC) *outMaxDeciC = -32768;
    if (outMedianDeciC) *outMedianDeciC = -32768;
    return 0u;
}
__attribute__((weak)) bool gaokun_ec_ucsi_pd_telemetry(
    unsigned *voltageMv, unsigned *maxCurrentMa, unsigned *opCurrentMa,
    unsigned *watts, bool *isPd, uint8_t *dpAltMask, uint8_t *dpHpdMask) {
    (void)voltageMv; (void)maxCurrentMa; (void)opCurrentMa;
    (void)watts; (void)isPd; (void)dpAltMask; (void)dpHpdMask;
    return false;
}
__attribute__((weak)) bool gaokun_pm_policy_on_smc_zetm(const uint8_t *payload, size_t len) {
    (void)payload;
    (void)len;
    return false;
}
__attribute__((weak)) bool gaokun_nvme_smart_telemetry(
    int *compositeDeciC, int *sensor1DeciC, int *sensor2DeciC,
    uint8_t *tempValidMask, uint8_t *percentUsed, uint8_t *availSpare,
    uint8_t *criticalWarning) {
    if (compositeDeciC) *compositeDeciC = -32768;
    if (sensor1DeciC) *sensor1DeciC = -32768;
    if (sensor2DeciC) *sensor2DeciC = -32768;
    if (tempValidMask) *tempValidMask = 0u;
    if (percentUsed) *percentUsed = 0u;
    if (availSpare) *availSpare = 0u;
    if (criticalWarning) *criticalWarning = 0u;
    return false;
}
}

namespace {

struct __attribute__((packed)) SmcParam168 {
    uint32_t key;
    uint8_t  pad0[24];
    uint32_t dataSize;
    uint32_t dataType;
    uint8_t  dataAttributes;
    uint8_t  pad1[3];
    uint8_t  result;
    uint8_t  status;
    uint8_t  data8;
    uint8_t  pad2;
    uint32_t data32;
    uint8_t  bytes[120];
};
static_assert(sizeof(SmcParam168) == gaokun_smc::kStructSize168, "SmcParam168 must be 168 bytes");
static_assert(offsetof(SmcParam168, key) == 0x00u, "SmcParam168 key offset");
static_assert(offsetof(SmcParam168, dataSize) == 0x1cu, "SmcParam168 dataSize offset");
static_assert(offsetof(SmcParam168, result) == 0x28u, "SmcParam168 result offset");
static_assert(offsetof(SmcParam168, data8) == 0x2au, "SmcParam168 data8 offset");
static_assert(offsetof(SmcParam168, bytes) == 0x30u, "SmcParam168 bytes offset");

static constexpr uint32_t kKeyZetm   = gaokun_smc::fourcc('z', 'E', 'T', 'M');
static constexpr uint32_t kZetmBytes = 120u;

inline IOReturn toIoReturn(gaokun_smc::SmcIoStatus st) {
    switch (st) {
        case gaokun_smc::SmcIoStatus::Success:     return kIOReturnSuccess;
        case gaokun_smc::SmcIoStatus::BadArgument: return kIOReturnBadArgument;
        case gaokun_smc::SmcIoStatus::NotWritable: return kIOReturnNotWritable;
        case gaokun_smc::SmcIoStatus::Unsupported:
        default:                                   return kIOReturnUnsupported;
    }
}

} // namespace

class AppleSMCFamily : public IOService {
    OSDeclareDefaultStructors(AppleSMCFamily)
};

class AppleSMC : public IOService {
    OSDeclareDefaultStructors(AppleSMC)
public:
    bool init(OSDictionary *dictionary = nullptr) override {
        if (!IOService::init(dictionary)) return false;
        fLock = IOLockAlloc();
        if (!fLock) return false;
        fRefusedClientCount = 0u;
        return true;
    }

    void free() override {
        if (fLock) {
            IOLockFree(fLock);
            fLock = nullptr;
        }
        IOService::free();
    }

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override;
    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override;

    // Collects O(1) memory snapshots of measured hardware telemetry (zero I2C, zero MMIO).
    void captureSnapshot(gaokun_smc::SensorSnapshot &snap) const {
        snap = {};

        int cpuRaw[10]{};
        snap.cpuMask = gaokun_cpu_temperatures(cpuRaw);
        for (unsigned i = 0; i < 10u; ++i) snap.cpuDeciC[i] = cpuRaw[i];

        int extRaw[8]{};
        snap.extMask = gaokun_tsens_ext_temperatures(extRaw);
        for (unsigned i = 0; i < 8u; ++i) snap.extDeciC[i] = extRaw[i];

        int gpuPeak = 0, gpuAvg = 0;
        if (gaokun_gpuss_temperature_cached(&gpuPeak, &gpuAvg) != 0u) {
            snap.gpuValid = true;
            snap.gpuPeakDeciC = gpuPeak;
            snap.gpuAvgDeciC = gpuAvg;
        }

        int16_t ntcMax = -32768, ntcMed = -32768;
        snap.ntcValidMask = gaokun_ec_ntc_telemetry(nullptr, &ntcMax, &ntcMed);
        if (snap.ntcValidMask != 0u) {
            snap.ntcMaxDeciC = ntcMax;
            snap.ntcMedianDeciC = ntcMed;
        }

        const uint32_t mtpl = gaokun_thermal_pressure_level();
        if (mtpl <= 4u) {
            snap.thermalPressureValid = true;
            snap.thermalPressureLevel = static_cast<uint8_t>(mtpl);
        }
        snap.lidClosed = (gaokun_ec_is_lid_closed() != 0u);

        int bTemp = 0, bMa = 0;
        bool bTempValid = false, bAc = false, bChg = false;
        unsigned bMv = 0u, bPct = 0u;
        if (gaokun_ec_battery_telemetry(&bTemp, &bTempValid, &bMv, &bMa,
                                        &bPct, &bAc, &bChg)) {
            snap.batValid = true;
            snap.batTempValid = bTempValid;
            snap.batTempDeciC = bTemp;
            snap.batVoltageMv = bMv > 0xFFFFu ? 0xFFFFu : static_cast<uint16_t>(bMv);
            if (bMa > 32767) bMa = 32767;
            if (bMa < -32768) bMa = -32768;
            snap.batCurrentMa = static_cast<int16_t>(bMa);
            snap.batPercent = bPct > 100u ? 100u : static_cast<uint8_t>(bPct);
            snap.batAcOnline = bAc;
            snap.batCharging = bChg;
        }

        unsigned pdMv = 0u, pdW = 0u;
        if (gaokun_ec_ucsi_pd_telemetry(&pdMv, nullptr, nullptr, &pdW, nullptr, nullptr, nullptr)) {
            snap.pdValid = true;
            snap.pdVoltageMv = pdMv;
            snap.pdWatts = pdW;
        }

        int ssdComp = -32768, ssdS1 = -32768, ssdS2 = -32768;
        uint8_t ssdMask = 0u, ssdUsed = 0u, ssdSpare = 0u, ssdWarn = 0u;
        if (gaokun_nvme_smart_telemetry(&ssdComp, &ssdS1, &ssdS2, &ssdMask,
                                        &ssdUsed, &ssdSpare, &ssdWarn)) {
            snap.nvmeSmartValid      = true;
            snap.nvmeCompositeDeciC  = ssdComp;
            snap.nvmeSensor1DeciC    = ssdS1;
            snap.nvmeSensor2DeciC    = ssdS2;
            snap.nvmeTempValidMask   = ssdMask;
            snap.nvmePercentUsed     = ssdUsed;
            snap.nvmeAvailSpare      = ssdSpare;
            snap.nvmeCriticalWarning = ssdWarn;
        }
    }

    uint32_t refusedClients() const {
        return __atomic_load_n(&fRefusedClientCount, __ATOMIC_RELAXED);
    }

    IOReturn handleStructCall(const void *inBuf, size_t inSize,
                              void *outBuf, size_t outSize,
                              bool callerIsAdmin = false) {
        if (!inBuf || !outBuf || !gaokun_smc::isValidStructSize(inSize, outSize))
            return kIOReturnBadArgument;

        gaokun_smc::SmcParam80 peek{};
        memcpy(&peek, inBuf, sizeof(peek));

        // Admin-only thermalmonitord -> AppleSMC 'zETM' SensorExchange write (120B).
        // Unlisted in #KEY; delegates to GaokunPmPolicy (EPSS Gear 3 LPM cap).
        // Non-admin, disabled (gk-lpm=0), unlinked, or malformed writes fall through
        // cleanly to evaluateStructCall() -> kIOReturnNotWritable.
        if (callerIsAdmin &&
            inSize == gaokun_smc::kStructSize168 &&
            outSize == gaokun_smc::kStructSize168 &&
            peek.data8 == gaokun_smc::kCmdWriteKey &&
            peek.key == kKeyZetm &&
            peek.dataSize == kZetmBytes) {
            const uint8_t *payload =
                static_cast<const uint8_t *>(inBuf) + offsetof(SmcParam168, bytes);
            if (gaokun_pm_policy_on_smc_zetm(payload, kZetmBytes)) {
                memset(outBuf, 0, outSize);
                gaokun_smc::SmcParam80 out{};
                out.key      = kKeyZetm;
                out.dataSize = kZetmBytes;
                out.data8    = gaokun_smc::kCmdWriteKey;
                out.result   = gaokun_smc::kSmcSuccess;
                memcpy(outBuf, &out, sizeof(out));
                return kIOReturnSuccess;
            }
        }

        gaokun_smc::SensorSnapshot snap{};
        if (peek.data8 == gaokun_smc::kCmdReadKey && !gaokun_smc::isStaticKey(peek.key)) {
            captureSnapshot(snap);
        }

        const gaokun_smc::SmcCallPlan plan =
            gaokun_smc::evaluateStructCall(inBuf, inSize, outBuf, outSize, snap);
        return toIoReturn(plan.ioStatus);
    }

private:
    IOLock *fLock = nullptr;
    uint32_t fRefusedClientCount = 0u;
};

class AppleSMCClient : public IOUserClient {
    OSDeclareDefaultStructors(AppleSMCClient)
public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override {
        return IOUserClient::initWithTask(owningTask, securityID, type, properties);
    }

    bool start(IOService *provider) override {
        if (!IOUserClient::start(provider)) return false;
        fOwner = OSDynamicCast(AppleSMC, provider);
        return fOwner != nullptr;
    }

    IOReturn clientClose() override {
        terminate();
        return kIOReturnSuccess;
    }

    void setAdmin(bool isAdmin) { fIsAdmin = isAdmin; }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *dispatch, OSObject *target,
                            void *reference) override {
        (void)dispatch;
        (void)target;
        (void)reference;
        if (selector == 0u || selector == 1u) return kIOReturnSuccess;
        if (selector == 2u) {
            if (!fOwner || !args) return kIOReturnBadArgument;
            const bool isAdmin =
                fIsAdmin &&
                (IOUserClient::clientHasPrivilege(
                     reinterpret_cast<void *>(current_task()),
                     kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
            return fOwner->handleStructCall(args->structureInput, args->structureInputSize,
                                            args->structureOutput, args->structureOutputSize,
                                            isAdmin);
        }
        return kIOReturnUnsupported;
    }

private:
    AppleSMC *fOwner = nullptr;
    bool      fIsAdmin = false;
};

OSDefineMetaClassAndStructors(AppleSMCFamily, IOService)
OSDefineMetaClassAndStructors(AppleSMC, IOService)
OSDefineMetaClassAndStructors(AppleSMCClient, IOUserClient)

IOReturn AppleSMC::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 OSDictionary *properties, IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (!gaokun_smc::isValidClientType(type)) {
        char caller[24] = {};
        proc_selfname(caller, sizeof(caller));
        if (fLock) {
            IOLockLock(fLock);
            const uint32_t next = __atomic_add_fetch(&fRefusedClientCount, 1u, __ATOMIC_RELAXED);
            setProperty("GaokunAppleSmcRefusedClients",
                        static_cast<unsigned long long>(next), 32u);
            IOLockUnlock(fLock);
        }
        IOLog("GaokunAppleSmc: refused client type=%u caller=%s\n",
              static_cast<unsigned>(type), caller[0] ? caller : "unknown");
        return kIOReturnUnsupported;
    }

    AppleSMCClient *client = OSTypeAlloc(AppleSMCClient);
    if (!client) return kIOReturnNoMemory;
    if (!client->initWithTask(owningTask, securityID, type, properties)) {
        client->release();
        return kIOReturnError;
    }
    const bool isAdmin = (owningTask != nullptr) &&
                         (IOUserClient::clientHasPrivilege(
                              reinterpret_cast<void *>(owningTask),
                              kIOClientPrivilegeAdministrator) == kIOReturnSuccess);
    client->setAdmin(isAdmin);
    if (!client->attach(this)) {
        client->release();
        return kIOReturnError;
    }
    if (!client->start(this)) {
        client->detach(this);
        client->release();
        return kIOReturnError;
    }
    *handler = client;
    return kIOReturnSuccess;
}

IOReturn AppleSMC::newUserClient(task_t owningTask, void *securityID, UInt32 type,
                                 IOUserClient **handler) {
    return newUserClient(owningTask, securityID, type, nullptr, handler);
}

namespace {
static AppleSMC *g_smc = nullptr;
static volatile uint32_t g_smcStarted = 0u;
}

extern "C" int gaokun_telemetry_read(char *text, size_t capacity) {
    if (!text || !capacity) return 0;
    AppleSMC *smc = __atomic_load_n(&g_smc, __ATOMIC_ACQUIRE);
    gaokun_smc::SensorSnapshot snap{};
    uint32_t refused = 0u;
    uint32_t keyCount = 0u;
    if (smc) {
        smc->captureSnapshot(snap);
        refused = smc->refusedClients();
        keyCount = gaokun_smc::kKeyCount;
    }
    return gaokun_smc::formatTelemetrySnapshot(text, capacity, snap, refused, keyCount);
}

extern "C" void gaokun_smc_start(void) {
    (void)gaokun_telemetry_sysctl_anchor();
    unsigned en = 1u;
    PE_parse_boot_argn("gaokun-smc", &en, sizeof(en));
    if (en == 0u) return;
    if (__atomic_exchange_n(&g_smcStarted, 1u, __ATOMIC_ACQ_REL) != 0u) return;

    IOService *plat = IOService::getPlatform();
    if (!plat) {
        __atomic_store_n(&g_smcStarted, 0u, __ATOMIC_RELEASE);
        return;
    }
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("GaokunAppleSmc: preModLoad failed\n");
        return;
    }
    gaokun_smc_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        IOLog("GaokunAppleSmc: postModLoad failed\n");
        return;
    }

    AppleSMC *smc = OSTypeAlloc(AppleSMC);
    if (!smc || !smc->init() || !smc->attach(plat)) {
        OSSafeReleaseNULL(smc);
        IOLog("GaokunAppleSmc: attach failed\n");
        return;
    }
    smc->setName("AppleSMC");
    smc->setProperty("smc-keys", static_cast<unsigned long long>(gaokun_smc::kKeyCount), 32u);
    smc->setProperty("GaokunAppleSmcRefusedClients", 0ULL, 32u);
    __atomic_store_n(&g_smc, smc, __ATOMIC_RELEASE);
    smc->registerService();
    IOLog("GaokunAppleSmc: registered read-only AppleSMC (%u measured keys, hw.gaokun.telemetry ready)\n",
          static_cast<unsigned>(gaokun_smc::kKeyCount));
}
