# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Integration and concurrency tests for GaokunDisplayReport (DCP/swap IOReport)."""

from pathlib import Path
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]

STUB_HEADERS = {
    "mach/kmod.h": """
#pragma once
typedef struct { const char *name; } kmod_info_t;
""",
    "pexpert/pexpert.h": """
#pragma once
#include <stdbool.h>
extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len);
""",
    "libkern/c++/OSObject.h": """
#pragma once
#include <stdint.h>
#include <stddef.h>

class OSObject {
protected:
    int fRetainCount = 1;
public:
    virtual ~OSObject() = default;
    virtual void retain() { ++fRetainCount; }
    virtual void release() const {
        auto *self = const_cast<OSObject *>(this);
        if (--self->fRetainCount <= 0) {
            self->free();
            delete self;
        }
    }
    virtual void free() {}
};

#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)
""",
    "libkern/c++/OSBoolean.h": """
#pragma once
#include <libkern/c++/OSObject.h>
class OSBoolean : public OSObject {
    bool fVal;
public:
    explicit OSBoolean(bool v) : fVal(v) {}
    bool getValue() const { return fVal; }
    void retain() override {}
    void release() const override {}
};
inline OSBoolean gTrueBool(true);
inline OSBoolean gFalseBool(false);
#define kOSBooleanTrue (&gTrueBool)
#define kOSBooleanFalse (&gFalseBool)
""",
    "libkern/c++/OSSymbol.h": """
#pragma once
#include <libkern/c++/OSObject.h>
#include <string>

class OSSymbol : public OSObject {
    std::string fStr;
public:
    explicit OSSymbol(const char *s) : fStr(s ? s : "") {}
    static const OSSymbol *withCString(const char *s) { return new OSSymbol(s); }
    const char *getCStringNoCopy() const { return fStr.c_str(); }
};
""",
    "IOKit/IOLib.h": """
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdarg.h>
#include <stdio.h>
typedef int IOReturn;
enum {
    kIOReturnSuccess     = 0,
    kIOReturnError       = -1,
    kIOReturnNoMemory    = -2,
    kIOReturnBadArgument = -3,
    kIOReturnUnsupported = -4,
    kIOReturnNotFound    = -5,
    kIOReturnOverrun     = -6,
};
inline void IOLog(const char *, ...) {}
""",
    "IOKit/IOLocks.h": """
#pragma once
#include <atomic>
#include <mutex>

struct IOSimpleLock {
    std::mutex mu;
};
typedef bool IOInterruptState;

inline std::atomic<int> gSimpleLockLiveCount{0};

inline IOSimpleLock *IOSimpleLockAlloc() {
    gSimpleLockLiveCount.fetch_add(1, std::memory_order_relaxed);
    return new IOSimpleLock();
}
inline void IOSimpleLockFree(IOSimpleLock *l) {
    if (l) {
        gSimpleLockLiveCount.fetch_sub(1, std::memory_order_relaxed);
        delete l;
    }
}
inline IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) {
    l->mu.lock();
    return true;
}
inline void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState) {
    l->mu.unlock();
}
""",
    "IOKit/IOReportTypes.h": """
#pragma once
#include <stdint.h>

#define IOR_VALUES_PER_ELEMENT 4
#define kIOReportInvalidIntValue INT64_MIN
#define kIOReportInvalidValue (uint64_t)kIOReportInvalidIntValue

typedef uint16_t IOReportCategories;
#define kIOReportCategoryPower       (1 << 1)
#define kIOReportCategoryTraffic     (1 << 2)
#define kIOReportCategoryPerformance (1 << 3)
#define kIOReportCategoryPeripheral  (1 << 4)

typedef uint8_t IOReportFormat;
enum {
    kIOReportInvalidFormat = 0,
    kIOReportFormatSimple  = 1,
};

typedef struct {
    int64_t  simple_value;
    uint64_t reserved1;
    uint64_t reserved2;
    uint64_t reserved3;
} __attribute__((packed)) IOSimpleReportValues;

typedef uint32_t IOReportConfigureAction;
enum {
    kIOReportDisable           = 0x00,
    kIOReportEnable            = 0x01,
    kIOReportGetDimensions     = 0x02,
    kIOReportNotifyHubOnChange = 0x10,
    kIOReportTraceOnChange     = 0x20,
};

typedef uint32_t IOReportUpdateAction;
enum {
    kIOReportCopyChannelData  = 1,
    kIOReportTraceChannelData = 2,
};

typedef struct {
    uint8_t  report_format;
    uint8_t  reserved;
    uint16_t categories;
    uint16_t nelements;
    int16_t  element_idx;
} __attribute__((packed)) IOReportChannelType;

#define __IOR_lshiftchr(c, chshift) ((uint64_t)(uint8_t)(c) << (8 * (chshift)))
#define IOREPORT_MAKEID(A, B, C, D, E, F, G, H) \\
    (__IOR_lshiftchr(A, 7) | __IOR_lshiftchr(B, 6) | __IOR_lshiftchr(C, 5) \\
    | __IOR_lshiftchr(D, 4) | __IOR_lshiftchr(E, 3) | __IOR_lshiftchr(F, 2) \\
    | __IOR_lshiftchr(G, 1) | __IOR_lshiftchr(H, 0))

typedef struct {
    uint64_t            channel_id;
    IOReportChannelType channel_type;
} IOReportChannel;

typedef struct {
    uint32_t        nchannels;
    IOReportChannel channels[];
} IOReportChannelList;

typedef struct {
    uint64_t v[IOR_VALUES_PER_ELEMENT];
} __attribute__((packed)) IOReportElementValues;

typedef struct {
    uint64_t              provider_id;
    uint64_t              channel_id;
    IOReportChannelType   channel_type;
    uint64_t              timestamp;
    IOReportElementValues values;
} __attribute__((packed)) IOReportElement;

typedef uint64_t IOReportUnit;
#define __IOR_MAKEUNIT(quantity, scale) (((IOReportUnit)(quantity) << 56) | (uint64_t)(scale))
#define kIOReportQuantityEventCount 100
#define kIOReportScaleUnity 0
#define kIOReportUnitEvents __IOR_MAKEUNIT(kIOReportQuantityEventCount, kIOReportScaleUnity)
""",
    "IOKit/IOKernelReportStructs.h": """
#pragma once
#include <IOKit/IOReportTypes.h>
#define kIOReportLegendPublicKey       "IOReportLegendPublic"
#define kIOReportLegendKey             "IOReportLegend"
#define kIOReportLegendChannelsKey     "IOReportChannels"
#define kIOReportLegendGroupNameKey    "IOReportGroupName"
#define kIOReportLegendSubGroupNameKey "IOReportSubGroupName"
#define kIOReportLegendInfoKey         "IOReportChannelInfo"
#define kIOReportLegendUnitKey         "IOReportChannelUnit"
""",
    "IOKit/IOService.h": """
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOReportTypes.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSSymbol.h>
#include <atomic>
#include <map>
#include <set>
#include <string>
#include <vector>

class OSMetaClass {
public:
    static inline bool gPreCalled = false;
    static inline bool gPostCalled = false;
    static inline bool gFailPre = false;
    static inline bool gFailPost = false;
    static inline std::set<std::string> gRegisteredClasses;

    static const OSMetaClass *getMetaClassWithName(const OSSymbol *sym) {
        if (!sym) return nullptr;
        return gRegisteredClasses.count(sym->getCStringNoCopy())
                   ? reinterpret_cast<const OSMetaClass *>(1)
                   : nullptr;
    }
    static void *preModLoad(const char *) {
        if (gFailPre) return nullptr;
        gPreCalled = true;
        return reinterpret_cast<void *>(0x1);
    }
    static int postModLoad(void *) {
        if (gFailPost) return -1;
        gPostCalled = true;
        return 0;
    }
};

#define OSDeclareDefaultStructors(cls) \\
public: \\
    static cls *alloc();
#define OSDefineMetaClassAndStructors(cls, super) \\
cls *cls::alloc() { return new cls(); }
#define OSTypeAlloc(cls) cls::alloc()

class IOService : public OSObject {
    uint64_t fRegId = 0ULL;
    bool fAttached = false;
public:
    static inline IOService *gPlatPtr = nullptr;
    static inline IOService *gRegisteredSvc = nullptr;
    static inline uint64_t gNextRegId = 0x100000500ULL;
    static inline bool gFailAttach = false;
    static inline std::atomic<unsigned> gSuperConfigureCalls{0u};
    static inline std::atomic<unsigned> gSuperUpdateCalls{0u};
    static inline bool gLegendPresentAtRegister = false;
    static inline bool gLegendPublicAtRegister = false;

    std::map<std::string, OSObject *> objProps;
    std::map<std::string, bool> boolProps;

    ~IOService() override {
        for (auto &kv : objProps) {
            if (kv.second) kv.second->release();
        }
        objProps.clear();
    }

    static IOService *getPlatform() { return gPlatPtr; }
    virtual bool init() { return true; }
    virtual bool attach(IOService *provider) {
        if (!provider || gFailAttach) return false;
        fAttached = true;
        fRegId = gNextRegId++;
        retain();
        return true;
    }
    virtual void detach(IOService *) {
        if (fAttached) {
            fAttached = false;
            release();
        }
    }
    virtual bool start(IOService *) { return true; }
    uint64_t getRegistryEntryID() const { return fRegId; }

    void setProperty(const char *k, OSObject *v) {
        auto it = objProps.find(k);
        if (it != objProps.end() && it->second) it->second->release();
        if (v) {
            v->retain();
            objProps[k] = v;
        } else {
            objProps.erase(k);
        }
    }
    void setProperty(const char *k, OSBoolean *v) {
        boolProps[k] = (v == kOSBooleanTrue);
        setProperty(k, static_cast<OSObject *>(v));
    }
    void setProperty(const char *k, bool v) {
        boolProps[k] = v;
        setProperty(k, static_cast<OSObject *>(v ? kOSBooleanTrue : kOSBooleanFalse));
    }
    OSObject *getProperty(const char *k) const {
        auto it = objProps.find(k);
        return (it != objProps.end()) ? it->second : nullptr;
    }
    void removeProperty(const char *k) {
        auto it = objProps.find(k);
        if (it != objProps.end()) {
            if (it->second) it->second->release();
            objProps.erase(it);
        }
        boolProps.erase(k);
    }
    void registerService() {
        gLegendPresentAtRegister = (getProperty("IOReportLegend") != nullptr);
        auto it = boolProps.find("IOReportLegendPublic");
        gLegendPublicAtRegister = (it != boolProps.end() && it->second);
        gRegisteredSvc = this;
    }

    virtual IOReturn configureReport(IOReportChannelList *, IOReportConfigureAction, void *, void *) {
        gSuperConfigureCalls.fetch_add(1u, std::memory_order_relaxed);
        return kIOReturnSuccess;
    }
    virtual IOReturn updateReport(IOReportChannelList *, IOReportUpdateAction, void *, void *) {
        gSuperUpdateCalls.fetch_add(1u, std::memory_order_relaxed);
        return kIOReturnSuccess;
    }
};
""",
    "IOKit/IOPlatformExpert.h": """
#pragma once
#include <IOKit/IOService.h>
""",
    "IOKit/IOKernelReporters.h": """
#pragma once
#include <IOKit/IOKernelReportStructs.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOService.h>
#include <atomic>
#include <mutex>
#include <string.h>
#include <string>
#include <vector>

extern "C" uint64_t mock_mach_absolute_time(void);

struct MockReportDest {
    std::vector<IOReportElement> elements;
};

struct MockLegendRecord : public OSObject {
    std::string groupName;
    std::string subGroupName;
    uint64_t    driverId = 0ULL;
    uint64_t    channelId = 0ULL;
    std::string channelName;
    uint64_t    channelTypePacked = 0ULL;
    uint64_t    unit = 0ULL;
};

class IOReporter : public OSObject {
protected:
    std::mutex mu_;
    uint64_t driverId_ = 0ULL;
    IOReportChannelType chType_{};
    IOReportUnit unit_ = 0ULL;
    int enabled_ = 0;
    std::vector<IOReportElement> elements_;
    std::vector<std::string> names_;

public:
    static inline std::atomic<int> gLiveCount{0};
    static inline bool gFailWith = false;
    static inline bool gFailAddChannel = false;
    static inline bool gFailSetValue = false;

    IOReporter() { gLiveCount.fetch_add(1, std::memory_order_relaxed); }
    ~IOReporter() override { gLiveCount.fetch_sub(1, std::memory_order_relaxed); }

    bool init(IOService *svc, IOReportChannelType chType, IOReportUnit unit) {
        if (!svc || svc->getRegistryEntryID() == 0ULL) return false;
        driverId_ = svc->getRegistryEntryID();
        chType_ = chType;
        unit_ = unit;
        return true;
    }

    IOReturn addChannel(uint64_t channelId, const char *name = nullptr) {
        if (gFailAddChannel) return kIOReturnNoMemory;
        std::lock_guard<std::mutex> g(mu_);
        IOReportElement el{};
        el.provider_id = driverId_;
        el.channel_id = channelId;
        el.channel_type = chType_;
        el.channel_type.element_idx = 0;
        elements_.push_back(el);
        names_.push_back(name ? name : "");
        return kIOReturnSuccess;
    }

    IOReturn configureReport(IOReportChannelList *list, IOReportConfigureAction action,
                             void *result, void *) {
        if (!list || !result) return kIOReturnError;
        std::lock_guard<std::mutex> g(mu_);
        for (uint32_t i = 0; i < list->nchannels; ++i) {
            for (size_t k = 0; k < elements_.size(); ++k) {
                if (elements_[k].channel_id == list->channels[i].channel_id) {
                    int *out = static_cast<int *>(result);
                    if (action == kIOReportEnable) {
                        ++enabled_;
                        (*out)++;
                    } else if (action == kIOReportDisable) {
                        --enabled_;
                        (*out)++;
                    } else if (action == kIOReportGetDimensions) {
                        *out += chType_.nelements;
                    }
                }
            }
        }
        return kIOReturnSuccess;
    }

    IOReturn updateReport(IOReportChannelList *list, IOReportUpdateAction action,
                          void *result, void *destination) {
        if (!list || !result || !destination) return kIOReturnError;
        std::lock_guard<std::mutex> g(mu_);
        if (!enabled_) return kIOReturnError;
        auto *dest = static_cast<MockReportDest *>(destination);
        int *nElements = static_cast<int *>(result);
        for (uint32_t i = 0; i < list->nchannels; ++i) {
            for (size_t k = 0; k < elements_.size(); ++k) {
                if (elements_[k].channel_id == list->channels[i].channel_id) {
                    if (action != kIOReportCopyChannelData) return kIOReturnError;
                    dest->elements.push_back(elements_[k]);
                    *nElements += 1;
                }
            }
        }
        return kIOReturnSuccess;
    }

    friend class IOReportLegend;
};

class IOSimpleReporter : public IOReporter {
public:
    static IOSimpleReporter *with(IOService *svc, IOReportCategories categories, IOReportUnit unit) {
        if (gFailWith) return nullptr;
        auto *r = new IOSimpleReporter();
        IOReportChannelType t{};
        t.report_format = kIOReportFormatSimple;
        t.reserved = 0;
        t.categories = categories;
        t.nelements = 1;
        t.element_idx = 0;
        if (!r->init(svc, t, unit)) {
            r->release();
            return nullptr;
        }
        return r;
    }

    IOReturn setValue(uint64_t channelId, int64_t value) {
        if (gFailSetValue) return kIOReturnError;
        std::lock_guard<std::mutex> g(mu_);
        for (auto &el : elements_) {
            if (el.channel_id == channelId) {
                IOSimpleReportValues v{};
                v.simple_value = value;
                memcpy(&el.values, &v, sizeof(v));
                el.timestamp = mock_mach_absolute_time();
                return kIOReturnSuccess;
            }
        }
        return kIOReturnBadArgument;
    }

    IOReturn incrementValue(uint64_t channelId, int64_t delta) {
        std::lock_guard<std::mutex> g(mu_);
        for (auto &el : elements_) {
            if (el.channel_id == channelId) {
                IOSimpleReportValues v{};
                memcpy(&v, &el.values, sizeof(v));
                v.simple_value += delta;
                memcpy(&el.values, &v, sizeof(v));
                el.timestamp = mock_mach_absolute_time();
                return kIOReturnSuccess;
            }
        }
        return kIOReturnBadArgument;
    }
};

class IOReportLegend {
public:
    static inline bool gFailLegend = false;
    static inline bool gSimulateSilentLegendOom = false;

    static IOReturn addReporterLegend(IOService *svc, IOReporter *rep,
                                      const char *groupName, const char *subGroupName) {
        if (!svc || !rep || gFailLegend) return kIOReturnError;
        if (gSimulateSilentLegendOom) {
            // Models XNU IOReportLegend.cpp:131 where an inner OOM leaves
            // kIOReportLegendKey unset while returning kIOReturnSuccess.
            svc->setProperty(kIOReportLegendPublicKey, true);
            return kIOReturnSuccess;
        }
        std::lock_guard<std::mutex> g(rep->mu_);
        auto *rec = new MockLegendRecord();
        rec->groupName = groupName ? groupName : "";
        rec->subGroupName = subGroupName ? subGroupName : "";
        rec->driverId = rep->driverId_;
        if (!rep->elements_.empty()) {
            rec->channelId = rep->elements_[0].channel_id;
            rec->channelName = rep->names_[0];
            memcpy(&rec->channelTypePacked, &rep->elements_[0].channel_type, sizeof(uint64_t));
        }
        rec->unit = rep->unit_;
        svc->setProperty(kIOReportLegendKey, rec);
        rec->release();
        svc->setProperty(kIOReportLegendPublicKey, true);
        return kIOReturnSuccess;
    }
};
""",
}


class TestDisplayReportIntegration(unittest.TestCase):
    def test_wiring_and_zero_daily_bootargs_diff(self):
        device_py = (ROOT / "tools/_lib/device.py").read_text()
        self.assertIn('compile_obj(SOURCE / "GaokunDisplayReport.cpp", True)', device_py)

        session_cpp = (ROOT / "board/gaokun3/native/GaokunSession.cpp").read_text()
        self.assertIn("void gaokun_display_report_start(void);", session_cpp)
        self.assertIn("gaokun_display_report_start();", session_cpp)

        daily_args = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        self.assertNotIn("gk-disp-rep", daily_args)

    def _run_compiled_harness(self, sanitizer_flags):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            for rel, text in STUB_HEADERS.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)

            src = (ROOT / "board/gaokun3/native/GaokunDisplayReport.cpp").read_text()
            src = src.replace('__asm__("__GLOBAL__sub_I_GaokunDisplayReport.cpp")', "")
            (work / "GaokunDisplayReportTest.cpp").write_text(src)

            harness = work / "harness_display_report.cpp"
            harness.write_text(r"""
#include <assert.h>
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <thread>
#include <vector>
#include <IOKit/IOKernelReporters.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <mach/kmod.h>
#include "GaokunDisplayReport.h"

extern "C" {
kmod_info_t g_kernel_kmod_info = { "test" };
volatile uint32_t native_legacy_retirement_calls = 0u;
void gaokun_display_report_static_init(void) {}
void gaokun_display_report_start(void);
}

static std::atomic<uint64_t> gMockTime{1000000ULL};
static unsigned gBootDispRep = 1u;

extern "C" uint64_t mock_mach_absolute_time(void) {
    return gMockTime.fetch_add(2400000ULL, std::memory_order_relaxed);
}

extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gk-disp-rep") && len >= 4) {
        *(uint32_t *)out = gBootDispRep;
        return true;
    }
    return false;
}

class GaokunDisplayReport : public IOService {
public:
    static GaokunDisplayReport *alloc();
};

struct SingleList {
    uint32_t        nchannels;
    IOReportChannel channels[2];
};

static SingleList makeList(uint64_t ch0) {
    SingleList l{};
    l.nchannels = 1u;
    l.channels[0].channel_id = ch0;
    return l;
}

static int64_t readSimpleValue(const IOReportElement &el) {
    IOSimpleReportValues v{};
    memcpy(&v, &el.values, sizeof(v));
    return v.simple_value;
}

static void testStartFailureRollbacks(IOService &plat) {
    using namespace gaokun::display_report;
    // 1. start() before attach() -> registryEntryID == 0 must fail cleanly.
    {
        auto *svc = GaokunDisplayReport::alloc();
        assert(svc->init());
        assert(!svc->start(&plat));
        svc->release();
        assert(IOReporter::gLiveCount.load() == 0);
        assert(gSimpleLockLiveCount.load() == 0);
        assert(IOService::gRegisteredSvc == nullptr);
    }
    // 2. IOSimpleReporter::with OOM rollback.
    {
        IOReporter::gFailWith = true;
        auto *svc = GaokunDisplayReport::alloc();
        assert(svc->init() && svc->attach(&plat));
        assert(!svc->start(&plat));
        svc->detach(&plat);
        svc->release();
        IOReporter::gFailWith = false;
        assert(IOReporter::gLiveCount.load() == 0);
        assert(gSimpleLockLiveCount.load() == 0);
        assert(IOService::gRegisteredSvc == nullptr);
    }
    // 3. addChannel failure rollback.
    {
        IOReporter::gFailAddChannel = true;
        auto *svc = GaokunDisplayReport::alloc();
        assert(svc->init() && svc->attach(&plat));
        assert(!svc->start(&plat));
        svc->detach(&plat);
        svc->release();
        IOReporter::gFailAddChannel = false;
        assert(IOReporter::gLiveCount.load() == 0);
        assert(gSimpleLockLiveCount.load() == 0);
    }
    // 4. addReporterLegend error rollback.
    {
        IOReportLegend::gFailLegend = true;
        auto *svc = GaokunDisplayReport::alloc();
        assert(svc->init() && svc->attach(&plat));
        assert(!svc->start(&plat));
        svc->detach(&plat);
        svc->release();
        IOReportLegend::gFailLegend = false;
        assert(IOReporter::gLiveCount.load() == 0);
        assert(gSimpleLockLiveCount.load() == 0);
    }
    // 5. Silent legend OOM (XNU IOReportLegend.cpp:131 leaves legend unset).
    {
        IOReportLegend::gSimulateSilentLegendOom = true;
        auto *svc = GaokunDisplayReport::alloc();
        assert(svc->init() && svc->attach(&plat));
        assert(!svc->start(&plat));
        assert(svc->getProperty(kIOReportLegendKey) == nullptr);
        assert(svc->getProperty(kIOReportLegendPublicKey) == nullptr);
        svc->detach(&plat);
        svc->release();
        IOReportLegend::gSimulateSilentLegendOom = false;
        assert(IOReporter::gLiveCount.load() == 0);
        assert(gSimpleLockLiveCount.load() == 0);
        assert(IOService::gRegisteredSvc == nullptr);
    }
}

int main() {
    using namespace gaokun::display_report;

    IOService plat;
    IOService::gPlatPtr = &plat;

    // 1. Rollback hygiene before any service starts.
    testStartFailureRollbacks(plat);

    // 2. gk-disp-rep=0 disables registration cleanly.
    gBootDispRep = 0u;
    gaokun_display_report_start();
    assert(IOService::gRegisteredSvc == nullptr);
    assert(!OSMetaClass::gPreCalled && !OSMetaClass::gPostCalled);

    // 3. Default gk-disp-rep=1 registers GaokunDisplayReport with exact DCP/swap legend.
    gBootDispRep = 1u;
    __atomic_store_n(&native_legacy_retirement_calls, 120u, __ATOMIC_RELEASE);
    gaokun_display_report_start();
    // Second call is an idempotent no-op.
    gaokun_display_report_start();

    assert(OSMetaClass::gPreCalled && OSMetaClass::gPostCalled);
    IOService *svc = IOService::gRegisteredSvc;
    assert(svc != nullptr);
    assert(svc->getRegistryEntryID() != 0ULL);
    assert(IOService::gLegendPresentAtRegister);
    assert(IOService::gLegendPublicAtRegister);

    auto *rec = static_cast<MockLegendRecord *>(svc->getProperty(kIOReportLegendKey));
    assert(rec != nullptr);
    assert(rec->groupName == "DCP");
    assert(rec->subGroupName == "swap");
    assert(rec->driverId == svc->getRegistryEntryID());
    assert(rec->channelId == 0x494f4d4642553030ULL);
    assert(rec->channelName == "subframes(0)");
    assert(rec->channelTypePacked == 0x0000000100020001ULL);
    assert(rec->unit == 0x6400000000000000ULL);
    assert(svc->boolProps[kIOReportLegendPublicKey] == true);

    // 4. Null & invalid argument guards.
    int dim = 0;
    MockReportDest dest{};
    SingleList chOur = makeList(kChannelId);
    SingleList chOther = makeList(0x123456789abcdef0ULL);
    auto *chListOur = reinterpret_cast<IOReportChannelList *>(&chOur);
    auto *chListOther = reinterpret_cast<IOReportChannelList *>(&chOther);

    assert(svc->configureReport(nullptr, kIOReportGetDimensions, &dim, nullptr) == kIOReturnBadArgument);
    assert(svc->configureReport(chListOur, kIOReportGetDimensions, nullptr, nullptr) == kIOReturnBadArgument);
    assert(svc->configureReport(chListOur, kIOReportNotifyHubOnChange, &dim, nullptr) == kIOReturnUnsupported);
    assert(svc->updateReport(nullptr, kIOReportCopyChannelData, &dim, &dest) == kIOReturnBadArgument);
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, nullptr, &dest) == kIOReturnBadArgument);
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &dim, nullptr) == kIOReturnBadArgument);
    assert(svc->updateReport(chListOur, kIOReportTraceChannelData, &dim, &dest) == kIOReturnUnsupported);

    // Non-matching channel forwards to super without failing even while disabled.
    const unsigned superCfgBefore = IOService::gSuperConfigureCalls.load();
    const unsigned superUpdBefore = IOService::gSuperUpdateCalls.load();
    assert(svc->configureReport(chListOther, kIOReportGetDimensions, &dim, nullptr) == kIOReturnSuccess);
    assert(dim == 0);
    assert(svc->updateReport(chListOther, kIOReportCopyChannelData, &dim, &dest) == kIOReturnSuccess);
    assert(IOService::gSuperConfigureCalls.load() == superCfgBefore + 1u);
    assert(IOService::gSuperUpdateCalls.load() == superUpdBefore + 1u);

    // 5. Standard IOReport lifecycle: GetDimensions -> update while disabled fails -> Enable -> poll.
    assert(svc->configureReport(chListOur, kIOReportGetDimensions, &dim, nullptr) == kIOReturnSuccess);
    assert(dim == 1);

    int copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnError);

    int enabledCh = 0;
    assert(svc->configureReport(chListOur, kIOReportEnable, &enabledCh, nullptr) == kIOReturnSuccess);
    assert(enabledCh == 1);

    // Static idle polls: exact 0 delta (0 FPS), timestamp still advances cleanly.
    dest.elements.clear();
    copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnSuccess);
    assert(copied == 1 && dest.elements.size() == 1u);
    const int64_t v0 = readSimpleValue(dest.elements[0]);
    const uint64_t ts0 = dest.elements[0].timestamp;
    assert(v0 == 120LL);

    dest.elements.clear();
    copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnSuccess);
    assert(copied == 1 && readSimpleValue(dest.elements[0]) == 120LL);
    assert(dest.elements[0].timestamp > ts0);

    // Active 60 Hz & 120 Hz swaps -> exact delta.
    __atomic_store_n(&native_legacy_retirement_calls, 180u, __ATOMIC_RELEASE);
    dest.elements.clear(); copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnSuccess);
    assert(readSimpleValue(dest.elements[0]) == 180LL);

    __atomic_store_n(&native_legacy_retirement_calls, 300u, __ATOMIC_RELEASE);
    dest.elements.clear(); copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnSuccess);
    assert(readSimpleValue(dest.elements[0]) == 300LL);

    // uint32_t wraparound: 300 -> 0xFFFFFFF0 -> 0x00000010 -> monotonic 64-bit.
    __atomic_store_n(&native_legacy_retirement_calls, 0xFFFFFFF0u, __ATOMIC_RELEASE);
    dest.elements.clear(); copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnSuccess);
    assert(readSimpleValue(dest.elements[0]) == 0xFFFFFFF0LL);

    __atomic_store_n(&native_legacy_retirement_calls, 0x00000010u, __ATOMIC_RELEASE);
    dest.elements.clear(); copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnSuccess);
    assert(readSimpleValue(dest.elements[0]) == 0x100000010LL);

    // Disable -> swaps happen while unsubscribed -> Re-enable -> exact monotonic resume.
    int disabledCh = 0;
    assert(svc->configureReport(chListOur, kIOReportDisable, &disabledCh, nullptr) == kIOReturnSuccess);
    assert(disabledCh == 1);
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnError);

    __atomic_store_n(&native_legacy_retirement_calls, 0x00000070u, __ATOMIC_RELEASE);
    enabledCh = 0;
    assert(svc->configureReport(chListOur, kIOReportEnable, &enabledCh, nullptr) == kIOReturnSuccess);
    dest.elements.clear(); copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnSuccess);
    assert(readSimpleValue(dest.elements[0]) == 0x100000070LL);

    // 6. Concurrent stress (1 display swap writer + 4 concurrent updateReport readers).
    constexpr uint32_t kStartRaw = 0xFFFFFF00u;
    constexpr uint32_t kWriterSteps = 20000u;
    __atomic_store_n(&native_legacy_retirement_calls, kStartRaw, __ATOMIC_RELEASE);
    dest.elements.clear(); copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnSuccess);
    const int64_t baseBeforeStress = readSimpleValue(dest.elements[0]);

    std::atomic<bool> writerDone{false};
    std::thread writer([&]() {
        for (uint32_t i = 1u; i <= kWriterSteps; ++i) {
            __atomic_store_n(&native_legacy_retirement_calls, kStartRaw + i, __ATOMIC_RELEASE);
        }
        writerDone.store(true, std::memory_order_release);
    });

    std::vector<std::thread> readers;
    for (int t = 0; t < 4; ++t) {
        readers.emplace_back([&]() {
            SingleList localList = makeList(kChannelId);
            auto *l = reinterpret_cast<IOReportChannelList *>(&localList);
            int64_t prev = baseBeforeStress;
            int polls = 0;
            while (!writerDone.load(std::memory_order_acquire) || polls < 20) {
                MockReportDest d{};
                int n = 0;
                IOReturn rc = svc->updateReport(l, kIOReportCopyChannelData, &n, &d);
                assert(rc == kIOReturnSuccess && n == 1 && d.elements.size() == 1u);
                const int64_t cur = readSimpleValue(d.elements[0]);
                assert(cur >= prev);
                assert(cur <= baseBeforeStress + static_cast<int64_t>(kWriterSteps));
                prev = cur;
                ++polls;
            }
        });
    }
    writer.join();
    for (auto &r : readers) r.join();

    // Final quiescent sample MUST equal exact base + kWriterSteps (0 lost, 0 double-counted).
    dest.elements.clear(); copied = 0;
    assert(svc->updateReport(chListOur, kIOReportCopyChannelData, &copied, &dest) == kIOReturnSuccess);
    assert(readSimpleValue(dest.elements[0]) == baseBeforeStress + static_cast<int64_t>(kWriterSteps));

    // Clean teardown frees reporter and spinlock without leaks.
    svc->detach(&plat);
    assert(IOReporter::gLiveCount.load() == 0);
    assert(gSimpleLockLiveCount.load() == 0);

    puts("PASS GaokunDisplayReport.cpp integration + concurrency");
    return 0;
}
""")

            exe = work / "test_display_report"
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-O1", "-g",
                    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    *sanitizer_flags, "-pthread",
                    "-I", stubs, "-I", ROOT / "board/gaokun3/native",
                    work / "GaokunDisplayReportTest.cpp", harness,
                    "-o", exe,
                ],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_gaokun_display_report_asan_ubsan(self):
        self._run_compiled_harness(["-fsanitize=address,undefined", "-fno-sanitize-recover=all"])

    def test_gaokun_display_report_tsan(self):
        self._run_compiled_harness(["-fsanitize=thread"])

    def test_packaging_option_and_install_capability_check(self):
        import sys
        from unittest import mock

        lib_dir = str(ROOT / "tools/_lib")
        if lib_dir not in sys.path:
            sys.path.insert(0, lib_dir)
        import device_package

        self.assertEqual(device_package.DISP_REP, "gk-disp-rep")
        self.assertIn(device_package.DISP_REP, device_package.EXPERIMENTS)
        for value in ("0", "1"):
            self.assertEqual(device_package.options(f"gk-disp-rep={value}")["gk-disp-rep"], value)
        for bad in ("gk-disp-rep=2", "gk-disp-rep=yes", "gk-disp-rep=0 gk-disp-rep=1"):
            with self.assertRaises(ValueError):
                device_package.options(bad)

        kernel = mock.Mock()
        kernel.read_bytes.return_value = b"old-kernel-without-display-report"
        for value in ("0", "1"):
            with self.assertRaises(ValueError):
                device_package.validate_gpu_options({"gk-disp-rep": value}, kernel)
        kernel.read_bytes.return_value = b"gk-disp-rep\0GaokunDisplayReport\0"
        for value in ("0", "1"):
            device_package.validate_gpu_options({"gk-disp-rep": value}, kernel)

        install_text = (ROOT / "tools/_lib/device_install.py").read_text()
        self.assertIn("DISP_REP", install_text)
        self.assertIn('b"gk-disp-rep\\0"', install_text)
        self.assertIn('b"GaokunDisplayReport\\0"', install_text)


if __name__ == "__main__":
    unittest.main()
