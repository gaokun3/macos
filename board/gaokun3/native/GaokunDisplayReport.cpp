// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (gaokun3) macOS 27.3 real display swap IOReport publisher:
//   - Registers GaokunDisplayReport (IOService, late metaclass init) and publishes
//     an IOSimpleReporter legend under group "DCP", subgroup "swap", channel ID
//     'IOMFBU00' (0x494f4d4642553030), name "subframes(0)", unit Events,
//     IOReportLegendPublic = true.
//   - Lazily reads the real IOMobileFramebuffer completed swap retirement
//     counter (native_legacy_retirement_calls) inside updateReport(), widening
//     uint32_t wraparounds monotonically to 64-bit with zero locks or extra
//     instructions on the display flip hot path and zero synthetic VSync ticks.
//   - Metric semantics: DCP/swap ("subframes(0)") reports the IOMFB completed
//     swap count/rate (dropping to 0 on static screens under ca-free-wakeup=1),
//     NOT the raw hardware panel refresh rate (kern.gaokun_hz / hw.unixnu_panel_hz).
//   - Default-on (0 B daily boot-args), kill-switchable via gk-disp-rep=0.
#include "GaokunDisplayReport.h"
#include <IOKit/IOKernelReportStructs.h>
#include <IOKit/IOKernelReporters.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern volatile uint32_t native_legacy_retirement_calls;
void gaokun_display_report_static_init(void) __asm__("__GLOBAL__sub_I_GaokunDisplayReport.cpp");
void gaokun_display_report_start(void);
}

namespace {
using namespace gaokun::display_report;

static_assert(kChannelId == IOREPORT_MAKEID('I', 'O', 'M', 'F', 'B', 'U', '0', '0'));
static_assert(kFormatSimple == kIOReportFormatSimple);
static_assert(kCategoryPower == kIOReportCategoryPower);
static_assert(kUnitEvents == kIOReportUnitEvents);
static_assert(kActionDisable == kIOReportDisable);
static_assert(kActionEnable == kIOReportEnable);
static_assert(kActionGetDimensions == kIOReportGetDimensions);
static_assert(kActionCopyChannelData == kIOReportCopyChannelData);
static_assert(sizeof(IOReportChannelType) == sizeof(uint64_t));

volatile uint32_t gStarted = 0u;

inline uint32_t readRawCompletedSwaps() {
    return __atomic_load_n(&native_legacy_retirement_calls, __ATOMIC_ACQUIRE);
}

} // namespace

class GaokunDisplayReport : public IOService {
    OSDeclareDefaultStructors(GaokunDisplayReport)

    IOSimpleReporter *fReporter    = nullptr;
    IOSimpleLock     *fCounterLock = nullptr;
    SwapCounter       fCounter{};

    void cleanupResources() {
        OSSafeReleaseNULL(fReporter);
        if (fCounterLock) {
            IOSimpleLockFree(fCounterLock);
            fCounterLock = nullptr;
        }
    }

    void syncSwapValue() {
        if (!fReporter || !fCounterLock) return;
        const IOInterruptState state = IOSimpleLockLockDisableInterrupt(fCounterLock);
        const uint32_t raw = readRawCompletedSwaps();
        const uint32_t delta = fCounter.advanceDelta(raw);
        IOSimpleLockUnlockEnableInterrupt(fCounterLock, state);
        // Commutative non-negative increment avoids nested spinlocks and never
        // steps backward under concurrent updateReport() calls; calling with
        // delta == 0 still refreshes the element timestamp when screen is idle.
        (void)fReporter->incrementValue(kChannelId, static_cast<int64_t>(delta));
    }

public:
    bool start(IOService *provider) override {
        if (!IOService::start(provider)) return false;
        if (getRegistryEntryID() == 0ULL) return false;

        fCounterLock = IOSimpleLockAlloc();
        if (!fCounterLock) return false;

        fReporter = IOSimpleReporter::with(this, kCategoryPower, kUnitEvents);
        if (!fReporter) {
            cleanupResources();
            return false;
        }
        if (fReporter->addChannel(kChannelId, kChannelName) != kIOReturnSuccess) {
            cleanupResources();
            return false;
        }

        const uint32_t raw0 = readRawCompletedSwaps();
        const int64_t initial = fCounter.seed(raw0);
        if (fReporter->setValue(kChannelId, initial) != kIOReturnSuccess) {
            cleanupResources();
            return false;
        }

        if (IOReportLegend::addReporterLegend(this, fReporter, kGroupName, kSubGroupName) != kIOReturnSuccess ||
            getProperty(kIOReportLegendKey) == nullptr) {
            removeProperty(kIOReportLegendKey);
            removeProperty(kIOReportLegendPublicKey);
            cleanupResources();
            return false;
        }
        setProperty(kIOReportLegendPublicKey, kOSBooleanTrue);

        registerService();
        IOLog("GaokunDisplayReport: published DCP/swap subframes(0) init=%lld\n",
              static_cast<long long>(initial));
        return true;
    }

    IOReturn configureReport(IOReportChannelList    *channelList,
                             IOReportConfigureAction action,
                             void                   *result,
                             void                   *destination) override {
        if (!channelList || !result) return kIOReturnBadArgument;
        if (fReporter && containsChannel(channelList, kChannelId)) {
            if (!isSupportedConfigureAction(action)) return kIOReturnUnsupported;
            const IOReturn err = fReporter->configureReport(channelList, action, result, destination);
            if (err != kIOReturnSuccess) return err;
        }
        return IOService::configureReport(channelList, action, result, destination);
    }

    IOReturn updateReport(IOReportChannelList *channelList,
                          IOReportUpdateAction action,
                          void                *result,
                          void                *destination) override {
        if (!channelList || !result) return kIOReturnBadArgument;
        if (fReporter && containsChannel(channelList, kChannelId)) {
            if (!destination) return kIOReturnBadArgument;
            if (!isSupportedUpdateAction(action)) return kIOReturnUnsupported;
            syncSwapValue();
            const IOReturn err = fReporter->updateReport(channelList, action, result, destination);
            if (err != kIOReturnSuccess) return err;
        }
        return IOService::updateReport(channelList, action, result, destination);
    }

    void free() override {
        // IOReport calls may arrive until free() (IOKernelReporters.h); keep
        // fReporter and fCounterLock valid until the final release reaches free().
        cleanupResources();
        IOService::free();
    }
};

OSDefineMetaClassAndStructors(GaokunDisplayReport, IOService)

extern "C" void gaokun_display_report_start(void) {
    unsigned en = 1u;
    PE_parse_boot_argn("gk-disp-rep", &en, sizeof(en));
    if (en == 0u) return;

    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    IOService *plat = IOService::getPlatform();
    if (!plat) {
        __atomic_store_n(&gStarted, 0u, __ATOMIC_RELEASE);
        return;
    }

    const OSSymbol *sym = OSSymbol::withCString("GaokunDisplayReport");
    const bool taken = sym && OSMetaClass::getMetaClassWithName(sym);
    OSSafeReleaseNULL(sym);
    if (taken) {
        IOLog("GaokunDisplayReport: class already registered\n");
        return;
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        IOLog("GaokunDisplayReport: preModLoad failed\n");
        return;
    }
    gaokun_display_report_static_init();
    if (OSMetaClass::postModLoad(handle)) {
        IOLog("GaokunDisplayReport: postModLoad failed\n");
        return;
    }

    GaokunDisplayReport *svc = OSTypeAlloc(GaokunDisplayReport);
    if (!svc || !svc->init()) {
        OSSafeReleaseNULL(svc);
        IOLog("GaokunDisplayReport: alloc/init failed\n");
        return;
    }
    if (!svc->attach(plat)) {
        svc->release();
        IOLog("GaokunDisplayReport: attach failed\n");
        return;
    }
    if (!svc->start(plat)) {
        svc->detach(plat);
        svc->release();
        IOLog("GaokunDisplayReport: start failed\n");
        return;
    }
    svc->release(); // platform attachment retains the service
    __atomic_store_n(&gStarted, 2u, __ATOMIC_RELEASE);
}
