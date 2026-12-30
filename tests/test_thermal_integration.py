#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""ASan/UBSan integration tests for 46-ch TSENS aggregation (GaokunPerf.cpp)
and AppleSMCSensorDispatcher + IOPMrootDomain thermal pressure (GaokunThermal.cpp)."""

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

PERF_STUB_HEADERS = {
    "IOKit/IOLib.h": r"""
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
enum { kIOMapAnywhere = 1, kIOMapInhibitCache = 2, kIOMapReadOnly = 4, kIOMapCacheMask = 2 };
inline void IOLog(const char *, ...) {}
void IOSleep(unsigned ms);
""",
    "IOKit/IOMemoryDescriptor.h": "#pragma once\n",
    "IOKit/IODeviceMemory.h": r"""
#pragma once
#include <stdint.h>
void *mock_perf_map(uint64_t pa, uint64_t len, unsigned opts);
class IOMemoryMap {
public:
    uint64_t pa, len;
    unsigned opts;
    void *va;
    IOMemoryMap(uint64_t p, uint64_t l, unsigned o, void *v) : pa(p), len(l), opts(o), va(v) {}
    uint64_t getPhysicalAddress() const { return pa; }
    uint64_t getLength() const { return len; }
    unsigned getMapOptions() const { return opts; }
    uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(va); }
};
class IODeviceMemory {
public:
    uint64_t pa, len;
    IODeviceMemory(uint64_t p, uint64_t l) : pa(p), len(l) {}
    static IODeviceMemory *withRange(uint64_t p, uint64_t l) { return new IODeviceMemory(p, l); }
    IOMemoryMap *map(unsigned opts = 0) {
        void *v = mock_perf_map(pa, len, opts);
        return v ? new IOMemoryMap(pa, len, opts, v) : nullptr;
    }
    void release() { delete this; }
};
""",
    "IOKit/IOPlatformExpert.h": r"""
#pragma once
#include <string>
class OSString {
public:
    std::string val;
    explicit OSString(const char *s) : val(s ? s : "") {}
    static OSString *withCString(const char *s) { return new OSString(s); }
    void release() { delete this; }
};
class IOPlatformExpert {
public:
    std::string lastEpssProp;
    void setProperty(const char *k, OSString *v) {
        if (k && !strcmp(k, "GaokunEpss") && v) lastEpssProp = v->val;
    }
};
class IOService {
public:
    static inline IOPlatformExpert gPlat{};
    static IOPlatformExpert *getPlatform() { return &gPlat; }
};
""",
    "kern/clock.h": r"""
#pragma once
#include <stdint.h>
enum { kMillisecondScale = 1000000 };
""",
    "kern/thread.h": r"""
#pragma once
#include <stdint.h>
typedef int kern_return_t;
typedef int wait_result_t;
typedef void *thread_t;
typedef void *event_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
enum {
    KERN_SUCCESS = 0,
    THREAD_UNINT = 0,
    THREAD_WAITING = -1,
    THREAD_AWAKENED = 0,
    THREAD_TIMED_OUT = 1,
};
#define THREAD_CONTINUE_NULL ((thread_continue_t)0)
thread_t current_thread(void);
void thread_set_thread_name(thread_t, const char *);
kern_return_t kernel_thread_start(thread_continue_t fn, void *param, thread_t *out);
void thread_deallocate(thread_t);
void thread_terminate(thread_t);
wait_result_t assert_wait_timeout(event_t ev, int interruptible, uint32_t interval, uint32_t scale);
void clear_wait(thread_t t, wait_result_t res);
wait_result_t thread_block(thread_continue_t);
void thread_wakeup(event_t ev);
""",
    "mach/host_info.h": r"""
#pragma once
#include <stdint.h>
typedef void *host_t;
typedef int host_flavor_t;
typedef int *host_info_t;
typedef unsigned mach_msg_type_number_t;
enum {
    HOST_CPU_LOAD_INFO = 3,
    CPU_STATE_USER = 0,
    CPU_STATE_SYSTEM = 1,
    CPU_STATE_IDLE = 2,
    CPU_STATE_NICE = 3,
    CPU_STATE_MAX = 4,
    HOST_CPU_LOAD_INFO_COUNT = 4,
};
struct host_cpu_load_info_data_t { uint32_t cpu_ticks[CPU_STATE_MAX]; };
#define host_self mock_host_self
#define host_statistics mock_host_statistics
""",
    "mach/mach_time.h": r"""
#pragma once
#include <stdint.h>
uint64_t mach_absolute_time(void);
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
""",
    "pexpert/pexpert.h": r"""
#pragma once
#include <stdint.h>
bool PE_parse_boot_argn(const char *arg, void *out, int len);
""",
    "sys/systm.h": "#pragma once\n#include <stdio.h>\n",
}

THERMAL_STUB_HEADERS = {
    "GaokunSpmi.h": r"""
#pragma once
#include <stdint.h>
namespace gaokun_spmi {
extern unsigned gSpmiFindCalls;
inline int findApid(uint32_t, int *owner = nullptr) {
    ++gSpmiFindCalls;
    if (owner) *owner = 0;
    return -1;
}
inline int readObs8(int, uint8_t, uint8_t *out) {
    if (out) *out = 0;
    return -1;
}
}
""",
    "IOKit/IOKitKeys.h": r"""
#pragma once
#define kIOUserClientDefaultLockingKey "IOUserClientDefaultLocking"
""",
    "IOKit/IOLib.h": r"""
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
typedef int IOReturn;
typedef uint32_t UInt32;
enum {
    kIOReturnSuccess     = 0,
    kIOReturnBadArgument = -536870206,
    kIOReturnUnsupported = -536870201,
};
inline void IOLog(const char *, ...) {}
""",
    "IOKit/IOLocks.h": r"""
#pragma once
struct IOLock { int held = 0; };
inline IOLock *IOLockAlloc() { return new IOLock{}; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { ++l->held; }
inline void IOLockUnlock(IOLock *l) { --l->held; }
""",
    "libkern/c++/OSObject.h": r"""
#pragma once
#include <stdint.h>
#include <string>
#include <string.h>
class OSObject {
public:
    mutable int refs = 1;
    virtual ~OSObject() = default;
    virtual void retain() const { ++refs; }
    virtual void release() const { if (--refs <= 0) delete this; }
};
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)
""",
    "libkern/c++/OSBoolean.h": r"""
#pragma once
#include <libkern/c++/OSObject.h>
class OSBoolean : public OSObject {
public:
    bool val;
    explicit OSBoolean(bool v) : val(v) { refs = 1000000; }
    void release() const override {}
};
inline OSBoolean gTrueObj(true), gFalseObj(false);
#define kOSBooleanTrue  (&gTrueObj)
#define kOSBooleanFalse (&gFalseObj)
""",
    "libkern/c++/OSString.h": r"""
#pragma once
#include <libkern/c++/OSObject.h>
class OSString : public OSObject {
public:
    std::string val;
    explicit OSString(const char *s) : val(s ? s : "") {}
    static OSString *withCString(const char *s) { return new OSString(s); }
    const char *getCStringNoCopy() const { return val.c_str(); }
};
""",
    "libkern/c++/OSSymbol.h": r"""
#pragma once
#include <libkern/c++/OSString.h>
class OSSymbol : public OSString {
public:
    explicit OSSymbol(const char *s) : OSString(s) {}
    static const OSSymbol *withCString(const char *s) { return new OSSymbol(s); }
};
class OSMetaClass {
public:
    static inline bool gPreCalled = false;
    static inline bool gPostCalled = false;
    static inline bool gExistingConflict = false;
    static const OSMetaClass *getMetaClassWithName(const OSSymbol *) {
        return gExistingConflict ? reinterpret_cast<const OSMetaClass *>(1) : nullptr;
    }
    static void *preModLoad(const char *) { gPreCalled = true; return reinterpret_cast<void *>(1); }
    static int postModLoad(void *) { gPostCalled = true; return 0; }
};
#define OSDeclareDefaultStructors(cls) \
    public: \
    cls() = default; \
    virtual ~cls() override = default; \
    static cls *alloc();
#define OSDefineMetaClassAndStructors(cls, sup) \
    cls *cls::alloc() { return new cls(); }
#define OSTypeAlloc(cls) (cls::alloc())
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
""",
    "IOKit/pwr_mgt/IOPM.h": r"""
#pragma once
#define kIOPMThermalLevelWarningKey "Thermal_Level_Warning"
enum { kIOPMOverTemp = (1 << 9) };
""",
    "IOKit/pwr_mgt/RootDomain.h": r"""
#pragma once
#include <IOKit/IOLib.h>
#include <libkern/c++/OSSymbol.h>
#include <vector>
class IOPMrootDomain {
public:
    std::vector<uint32_t> warnings;
    unsigned overTempCount = 0;
    IOReturn systemPowerEventOccurred(const OSSymbol *ev, uint32_t val) {
        if (ev && ev->val == "Thermal_Level_Warning") warnings.push_back(val);
        return kIOReturnSuccess;
    }
    IOReturn receivePowerNotification(UInt32 msg) {
        if (msg == (1u << 9)) ++overTempCount;
        return kIOReturnSuccess;
    }
};
""",
    "IOKit/IOService.h": r"""
#pragma once
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <map>
#include <string>
class IOService : public OSObject {
public:
    static inline IOService *gPlatPtr = nullptr;
    static inline IOService *gRegisteredSvc = nullptr;
    static inline IOPMrootDomain gRoot{};
    std::map<std::string, std::string> strProps;
    bool registered = false;
    bool attached = false;
    bool terminated = false;

    virtual bool init() { return true; }
    virtual bool attach(IOService *) { attached = true; retain(); return true; }
    virtual void detach(IOService *) { attached = false; release(); }
    virtual bool start(IOService *) { return true; }
    virtual void registerService() { registered = true; gRegisteredSvc = this; }
    virtual void terminate() { terminated = true; }
    void setProperty(const char *k, const char *v) { strProps[k] = v ? v : ""; }
    void setProperty(const char *k, OSString *v) { if (v) strProps[k] = v->val; }
    void setProperty(const char *k, OSBoolean *v) { strProps[k] = (v == kOSBooleanTrue) ? "true" : "false"; }
    static IOService *getPlatform() { return gPlatPtr; }
    static IOPMrootDomain *getPMRootDomain() { return &gRoot; }
};
""",
    "IOKit/IOPlatformExpert.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "IOKit/IOUserClient.h": r"""
#pragma once
#include <IOKit/IOService.h>
typedef void *task_t;
struct IOExternalMethodArguments {
    uint32_t scalarInputCount = 0;
    uint64_t *scalarInput = nullptr;
    size_t structureInputSize = 0;
    const void *structureInput = nullptr;
    uint32_t scalarOutputCount = 0;
    uint64_t *scalarOutput = nullptr;
    size_t structureOutputSize = 0;
    void *structureOutput = nullptr;
};
typedef IOReturn (*IOExternalMethodAction)(OSObject *target, void *reference, IOExternalMethodArguments *args);
struct IOExternalMethodDispatch {
    IOExternalMethodAction function;
    uint32_t checkScalarInputCount;
    uint32_t checkStructureInputSize;
    uint32_t checkScalarOutputCount;
    uint32_t checkStructureOutputSize;
};
class IOUserClient : public IOService {
public:
    static inline task_t gEntitledTask = reinterpret_cast<task_t>(0x1001);
    static OSObject *copyClientEntitlement(task_t task, const char *ent) {
        if (task == gEntitledTask && ent && !strcmp(ent, "com.apple.private.smcsensor.user-access"))
            return kOSBooleanTrue;
        return nullptr;
    }
    virtual bool initWithTask(task_t, void *, UInt32) { return true; }
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *args,
                                    IOExternalMethodDispatch *disp, OSObject *target, void *ref) {
        if (!disp || !args) return kIOReturnBadArgument;
        if (args->scalarInputCount != disp->checkScalarInputCount ||
            args->structureInputSize != disp->checkStructureInputSize ||
            args->scalarOutputCount != disp->checkScalarOutputCount ||
            args->structureOutputSize != disp->checkStructureOutputSize)
            return kIOReturnBadArgument;
        return disp->function(target, ref, args);
    }
};
""",
    "kern/clock.h": "#pragma once\n",
    "mach/kmod.h": r"""
#pragma once
struct kmod_info_t { const char *name; };
""",
    "mach/mach_time.h": r"""
#pragma once
#include <stdint.h>
uint64_t mach_absolute_time(void);
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
""",
    "pexpert/pexpert.h": r"""
#pragma once
#include <stdint.h>
bool PE_parse_boot_argn(const char *arg, void *out, int len);
""",
    "sys/systm.h": "#pragma once\n#include <stdio.h>\n",
}


class TestThermalIntegration(unittest.TestCase):
    def test_gaokun_perf_46ch_tsens_and_power_telemetry_under_asan(self):
        """Compile real GaokunPerf.cpp (GK3_MAIN=1) under ASan/UBSan and verify 46-ch TSENS + read-only maps."""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            for rel, text in PERF_STUB_HEADERS.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)

            perf_src = (ROOT / "board/gaokun3/native/GaokunPerf.cpp").read_text()
            perf_src = perf_src.replace('__asm__ volatile("dsb ld" ::: "memory");',
                                        '__atomic_thread_fence(__ATOMIC_ACQUIRE);')
            perf_src = perf_src.replace('__asm__ volatile("dsb sy" ::: "memory");',
                                        '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
            (work / "GaokunPerfTest.cpp").write_text(perf_src)

            harness = work / "harness_tsens46.cpp"
            harness.write_text(r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <mach/host_info.h>
#include "GaokunThermalMap.h"
#include "GaokunTouchStats.h"

GaokunTouchStats gTouch{};
extern "C" {
void gaokun_perf_start(void);
unsigned gaokun_cpu_temperatures(int outDeciC[10]);
unsigned gaokun_gpuss_temperature_cached(int *peakDeciC, int *avgDeciC);
unsigned gaokun_gpuss_temperature_stats(int *peakDeciC, int *avgDeciC);
unsigned gaokun_tsens_ext_temperatures(int outDeciC[8]);
void gaokun_tsens_set_skin(int deciC, bool valid);
void gaokun_tsens_poll_all(void);
bool gaokun_perf_power_telemetry(uint32_t *eKHz, uint32_t *pKHz, uint32_t *l3KHz,
                                 uint32_t *eBusyPermille, uint32_t *pBusyPermille);
bool gaokun_cpu8_online(void) { return true; }
void gaokun_dcvs_notify_input(void) {}
void gaokun_dcvs_set_panel_off(bool) {}
volatile uint32_t native_legacy_swap_accepted_count = 0;
volatile uint32_t gk_ws_jit_seen = 0;
}

struct StopWorker {};
static uint32_t gEpssRegs[0x4000 / 4] = {};
static uint32_t gTsens0[0x200 / 4] = {};
static uint32_t gTsens1[0x200 / 4] = {};
static uint32_t gTsens23[0x4000 / 4] = {};
static bool gSawRoT0 = false, gSawRoT1 = false, gSawRoT23 = false;
static uint64_t gNowNs = 1000ULL * 1000000ULL;
static thread_continue_t gWorkerFn = nullptr;
static void *gWorkerArg = nullptr;

void *mock_perf_map(uint64_t pa, uint64_t len, unsigned opts) {
    if (pa == 0x18590000ULL) return gEpssRegs;
    if (pa == 0x0c263000ULL) {
        assert((opts & kIOMapReadOnly) != 0);
        gSawRoT0 = true;
        return gTsens0;
    }
    if (pa == 0x0c265000ULL) {
        assert((opts & kIOMapReadOnly) != 0 && len == 0x200ULL);
        gSawRoT1 = true;
        return gTsens1;
    }
    if (pa == 0x0c250000ULL) {
        assert((opts & kIOMapReadOnly) != 0 && len == 0x4000ULL);
        gSawRoT23 = true;
        return gTsens23;
    }
    // Never allow SROT mapping (0x0c264000 / 0x0c262000).
    assert(false && "unexpected MMIO base mapped");
    return nullptr;
}

bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gkfq") && len >= 4) { *(uint32_t *)out = 1u; return true; }
    return false;
}
uint64_t mach_absolute_time(void) { return gNowNs; }
thread_t current_thread(void) { return nullptr; }
void thread_set_thread_name(thread_t, const char *) {}
kern_return_t kernel_thread_start(thread_continue_t fn, void *param, thread_t *out) {
    gWorkerFn = fn; gWorkerArg = param; if (out) *out = reinterpret_cast<thread_t>(1);
    return KERN_SUCCESS;
}
void thread_deallocate(thread_t) {}
void thread_terminate(thread_t) { assert(false); }
extern "C" host_t mock_host_self(void) { return nullptr; }
extern "C" kern_return_t mock_host_statistics(host_t, host_flavor_t, host_info_t info, mach_msg_type_number_t *cnt) {
    auto *cpu = reinterpret_cast<host_cpu_load_info_data_t *>(info);
    cpu->cpu_ticks[CPU_STATE_USER] = 250;
    cpu->cpu_ticks[CPU_STATE_SYSTEM] = 50;
    cpu->cpu_ticks[CPU_STATE_IDLE] = 700;
    cpu->cpu_ticks[CPU_STATE_NICE] = 0;
    *cnt = HOST_CPU_LOAD_INFO_COUNT;
    return KERN_SUCCESS;
}
void IOSleep(unsigned) { throw StopWorker{}; }
wait_result_t assert_wait_timeout(event_t, int, uint32_t, uint32_t) { return THREAD_WAITING; }
void clear_wait(thread_t, wait_result_t) {}
void thread_wakeup(event_t) {}
wait_result_t thread_block(thread_continue_t) { throw StopWorker{}; }

static uint32_t mkTsens(int dC) { return (1u << 21) | (static_cast<uint32_t>(dC) & 0xfffu); }

int main() {
    auto setupDom = [](uint32_t base, const uint32_t *m, unsigned n, bool perCore) {
        gEpssRegs[(base + 0x00u) / 4u] = 1u;
        gEpssRegs[(base + 0xb0u) / 4u] = perCore ? 1u : 0u;
        for (unsigned i = 0; i < n; ++i)
            gEpssRegs[(base + 0x100u + 4u * i) / 4u] = (1u << 30) | (4u << 16) | m[i];
        gEpssRegs[(base + 0x100u + 4u * n) / 4u] = (1u << 30) | (4u << 16) | m[n - 1];
        gEpssRegs[(base + 0x20u) / 4u] = m[0];
    };
    static constexpr uint32_t kL3[3] = {66u, 78u, 88u};
    static constexpr uint32_t kLit[6] = {43u, 58u, 76u, 87u, 110u, 125u};
    static constexpr uint32_t kBig[6] = {50u, 67u, 81u, 91u, 125u, 140u};
    setupDom(0x0000u, kL3, 3, false);
    setupDom(0x1000u, kLit, 6, true);
    setupDom(0x2000u, kBig, 6, true);

    // Populate all 46 TSENS channels with distinct values.
    for (unsigned i = 0; i < 14u; ++i) gTsens0[(0xa0u + 4u * i) / 4u] = mkTsens(400 + int(i) * 5);
    for (unsigned i = 0; i < 16u; ++i) gTsens1[(0xa0u + 4u * i) / 4u] = mkTsens(410 + int(i) * 5);
    gTsens1[(0xa0u + 4u * 8u) / 4u] = mkTsens(635);  // hotter cpu7 B-probe
    gTsens1[(0xa0u + 4u * 14u) / 4u] = mkTsens(475); // pcie0 NVMe
    gTsens1[(0xa0u + 4u * 15u) / 4u] = mkTsens(455); // ddrss0
    for (unsigned i = 0; i < 11u; ++i) gTsens23[(0x1000u + 0xa0u + 4u * i) / 4u] = mkTsens(500 + int(i) * 5);
    gTsens23[(0x1000u + 0xa0u + 4u * 5u) / 4u] = mkTsens(465); // pcie1 Wi-Fi
    gTsens23[(0x1000u + 0xa0u + 4u * 6u) / 4u] = mkTsens(485); // ddrss1 (> ddrss0)
    gTsens23[(0x1000u + 0xa0u + 4u * 7u) / 4u] = mkTsens(395); // audio
    gTsens23[(0x1000u + 0xa0u + 4u * 8u) / 4u] = mkTsens(490); // video
    gTsens23[(0x1000u + 0xa0u + 4u * 9u) / 4u] = mkTsens(555); // nsp max
    for (unsigned i = 0; i < 5u; ++i) gTsens23[(0x2000u + 0xa0u + 4u * i) / 4u] = mkTsens(560 + int(i) * 10);

    // Cold GPUSS cache MUST return 0 with ZERO MMIO / ZERO Region::init!
    int gPeak = -1, gAvg = -1;
    assert(gaokun_gpuss_temperature_cached(&gPeak, &gAvg) == 0u);
    assert(!gSawRoT23);

    gaokun_perf_start();
    assert(gWorkerFn != nullptr);
    try { gWorkerFn(gWorkerArg, 0); } catch (const StopWorker &) {}
    assert(gaokun_gpuss_temperature_cached(&gPeak, &gAvg) == 0u);
    assert(!gSawRoT23);

    gaokun_tsens_poll_all();
    gaokun_tsens_set_skin(365, true);

    assert(gSawRoT0 && gSawRoT1 && gSawRoT23);

    int cpu10[10]{};
    const unsigned cm = gaokun_cpu_temperatures(cpu10);
    assert(cm == 0x3ffu);
    assert(cpu10[0] == 400); // aoss0 from tsens0[0]
    assert(cpu10[8] == 635); // max(tsens0[8]=440, tsens1[8]=635)

    gPeak = 0; gAvg = 0;
    const unsigned gmCached = gaokun_gpuss_temperature_cached(&gPeak, &gAvg);
    assert(gmCached == 0xffu && gPeak == 600);
    const unsigned gm = gaokun_gpuss_temperature_stats(&gPeak, &gAvg);
    assert(gm == 0xffu);
    assert(gPeak == 600); // tsens3[4] = 560 + 40 = 600

    int ext[8]{};
    const unsigned em = gaokun_tsens_ext_temperatures(ext);
    assert(em == 0xffu);
    assert(ext[gaokun::thermal::kExtCpuss] == 455); // max(445, 455)
    assert(ext[gaokun::thermal::kExtNsp]   == 555);
    assert(ext[gaokun::thermal::kExtDram]  == 485);
    assert(ext[gaokun::thermal::kExtNvme]  == 475);
    assert(ext[gaokun::thermal::kExtWifi]  == 465);
    assert(ext[gaokun::thermal::kExtAudio] == 395);
    assert(ext[gaokun::thermal::kExtVideo] == 490);
    assert(ext[gaokun::thermal::kExtSkin]  == 365);

    uint32_t eK = 0, pK = 0, lK = 0, eB = 0, pB = 0;
    assert(gaokun_perf_power_telemetry(&eK, &pK, &lK, &eB, &pB));
    assert(eK > 0 && pK > 0 && lK > 0);

    // PR #92 regression 1a: 105.0 C GPUSS followed by all 8 GPU channels losing VALID bit
    // MUST immediately invalidate gpussMask so stats() returns 0 (never sticks at 105.0 C!).
    for (unsigned i = 1u; i <= 4u; ++i) {
        gTsens23[(0x1000u + 0xa0u + 4u * i) / 4u] = mkTsens(1050);
        gTsens23[(0x2000u + 0xa0u + 4u * i) / 4u] = mkTsens(1050);
    }
    gaokun_tsens_poll_all();
    assert(gaokun_gpuss_temperature_stats(&gPeak, &gAvg) == 0xffu && gPeak == 1050);

    // Clear VALID bit (bit 21) on all 8 GPU channels; poll MUST drop gpussMask to 0.
    for (unsigned i = 1u; i <= 4u; ++i) {
        gTsens23[(0x1000u + 0xa0u + 4u * i) / 4u] = 1050u; // VALID=0!
        gTsens23[(0x2000u + 0xa0u + 4u * i) / 4u] = 1050u; // VALID=0!
    }
    gaokun_tsens_poll_all();
    gPeak = -1; gAvg = -1;
    assert(gaokun_gpuss_temperature_cached(&gPeak, &gAvg) == 0u);
    assert(gaokun_gpuss_temperature_stats(&gPeak, &gAvg) == 0u);

    // PR #92 regression 1b: invalidating cached skin immediately drops kExtSkin bit.
    gaokun_tsens_set_skin(700, true);
    assert((gaokun_tsens_ext_temperatures(ext) & (1u << gaokun::thermal::kExtSkin)) != 0u);
    assert(ext[gaokun::thermal::kExtSkin] == 700);
    gaokun_tsens_set_skin(gaokun::thermal::kInvalidDeciC, false);
    assert((gaokun_tsens_ext_temperatures(ext) & (1u << gaokun::thermal::kExtSkin)) == 0u);

    // PR #92 regression 1c: freshness TTL expires stale TSENS0/1, GPUSS cached, and skin samples after >10 s
    // without touching MMIO (even when live TSENS23 registers hold valid values).
    for (unsigned i = 1u; i <= 4u; ++i) {
        gTsens23[(0x1000u + 0xa0u + 4u * i) / 4u] = mkTsens(520);
        gTsens23[(0x2000u + 0xa0u + 4u * i) / 4u] = mkTsens(540);
    }
    gaokun_tsens_poll_all();
    assert(gaokun_gpuss_temperature_cached(&gPeak, &gAvg) == 0xffu && gPeak == 540);
    gaokun_tsens_set_skin(690, true);
    gNowNs += 11000ULL * 1000000ULL;
    assert(gaokun_cpu_temperatures(cpu10) == 0u);
    assert((gaokun_tsens_ext_temperatures(ext) & (1u << gaokun::thermal::kExtSkin)) == 0u);
    assert(gaokun_gpuss_temperature_cached(&gPeak, &gAvg) == 0u); // expired, zero MMIO re-poll!

    // PR #92 regression 1d: zero-clock (t=0) sample is valid through +10 s and expires at +10.001 s.
    gNowNs = 0ULL;
    gaokun_tsens_poll_all();
    assert(gaokun_gpuss_temperature_cached(&gPeak, &gAvg) == 0xffu && gPeak == 540);
    gNowNs = 10000ULL * 1000000ULL;
    assert(gaokun_gpuss_temperature_cached(&gPeak, &gAvg) == 0xffu && gPeak == 540);
    gNowNs = 10001ULL * 1000000ULL;
    assert(gaokun_gpuss_temperature_cached(&gPeak, &gAvg) == 0u);
    puts("PASS GaokunPerf.cpp 46-ch TSENS read-only + invalidation + staleness + power telemetry (ASan/UBSan)");
    return 0;
}
""")
            exe = work / "test_tsens46"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-DGK3_MAIN=1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "board/gaokun3/native",
                work / "GaokunPerfTest.cpp", harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)

    def test_gaokun_thermal_dispatcher_and_iopm_under_asan(self):
        """Compile real GaokunThermal.cpp under ASan/UBSan and verify entitlement, selectors 0..3, IOPM, and gk-therm=0."""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            for rel, text in THERMAL_STUB_HEADERS.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)

            # Strip __asm__ alias on host so we can call the static init directly in the test.
            src = (ROOT / "board/gaokun3/native/GaokunThermal.cpp").read_text()
            src = src.replace('__asm__("__GLOBAL__sub_I_GaokunThermal.cpp")', "")
            (work / "GaokunThermalTest.cpp").write_text(src)

            harness = work / "harness_thermal.cpp"
            harness.write_text(r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <mach/kmod.h>
#include "GaokunThermalMap.h"
#include "GaokunSpmi.h"

namespace gaokun_spmi { unsigned gSpmiFindCalls = 0u; }

extern "C" {
kmod_info_t g_kernel_kmod_info = { "test" };
int proc_selfpid(void) { return 4242; }
void gaokun_thermal_static_init(void) {}
void gaokun_thermal_start(void);
void gaokun_thermal_tick(void);
uint32_t gaokun_thermal_pressure_level(void);
uint32_t gaokun_video_pressure_level(void);
}

static uint64_t gNowMs = 1000ULL;
static int gMockCpuTemp = 450;
static int gMockGpuTemp = 450;
static bool gMockGpuValid = true;
static int gMockSkinTemp = 340;
static bool gMockNtcValid = true;
static int gCachedSkinTemp = gaokun::thermal::kInvalidDeciC;
static bool gCachedSkinValid = false;
static int gMockBatTemp = 300;
static unsigned gBootTherm = 1u;

extern "C" unsigned gaokun_cpu_temperatures(int outDeciC[10]) {
    for (int i = 0; i < 10; ++i) outDeciC[i] = gMockCpuTemp;
    return 0x3ffu;
}
extern "C" unsigned gaokun_gpuss_temperature_cached(int *pk, int *av) {
    if (!gMockGpuValid) return 0u;
    if (pk) *pk = gMockGpuTemp;
    if (av) *av = gMockGpuTemp;
    return 0xffu;
}
extern "C" unsigned gaokun_tsens_ext_temperatures(int out[8]) {
    unsigned mask = 0x7fu;
    for (int i = 0; i < 7; ++i) out[i] = gMockCpuTemp;
    if (gCachedSkinValid) {
        out[gaokun::thermal::kExtSkin] = gCachedSkinTemp;
        mask |= (1u << gaokun::thermal::kExtSkin);
    } else {
        out[gaokun::thermal::kExtSkin] = gaokun::thermal::kInvalidDeciC;
    }
    return mask;
}
extern "C" void gaokun_tsens_poll_all(void) {}
extern "C" void gaokun_tsens_set_skin(int dC, bool valid) {
    gCachedSkinTemp = dC;
    gCachedSkinValid = valid;
}
extern "C" bool gaokun_ec_battery_telemetry(
    int *t, bool *tOk, unsigned *, int *, unsigned *, bool *, bool *) {
    if (t) *t = gMockBatTemp;
    if (tOk) *tOk = true;
    return true;
}
extern "C" uint32_t gaokun_ec_ntc_telemetry(int16_t *, int16_t *mx, int16_t *med) {
    if (!gMockNtcValid) {
        if (mx) *mx = gaokun::thermal::kInvalidDeciC;
        if (med) *med = gaokun::thermal::kInvalidDeciC;
        return 0u;
    }
    if (mx) *mx = int16_t(gMockSkinTemp);
    if (med) *med = int16_t(gMockSkinTemp);
    return 1u;
}
uint64_t mach_absolute_time(void) { return gNowMs * 1000000ULL; }
bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gk-therm") && len >= 4) { *(uint32_t *)out = gBootTherm; return true; }
    return false;
}

// Forward-declare the concrete classes implemented in GaokunThermalTest.cpp so we can drive them.
class AppleSMCSensorDispatcher : public IOService { public: bool publish(); };
class AppleSMCSensorDispatcherUserClient : public IOUserClient { public: static AppleSMCSensorDispatcherUserClient *alloc(); };

int main() {
    IOService plat;
    IOService::gPlatPtr = &plat;

    // 1. gk-therm=0 disables registration cleanly.
    gBootTherm = 0u;
    gaokun_thermal_start();
    assert(IOService::gRegisteredSvc == nullptr);
    assert(gaokun_thermal_pressure_level() == UINT32_MAX);

    gMockGpuTemp = 695;
    assert(gaokun_video_pressure_level() == 0u);
    gMockSkinTemp = 590;
    assert(gaokun_video_pressure_level() == 3u);
    gMockNtcValid = false;
    assert(gaokun_video_pressure_level() == UINT32_MAX);
    gMockBatTemp = 520;
    assert(gaokun_video_pressure_level() == 4u);
    assert(!gCachedSkinValid && gaokun_thermal_pressure_level() == UINT32_MAX);
    gMockNtcValid = true;
    gMockBatTemp = 300;
    gMockSkinTemp = 340;
    gMockGpuTemp = 450;

    // 2. Default gk-therm=1 registers AppleSMCSensorDispatcher with zero SPMI probes.
    gBootTherm = 1u;
    assert(gaokun_video_pressure_level() == UINT32_MAX);
    gaokun_thermal_start();
    assert(gaokun_thermal_pressure_level() == 0u);
    assert(OSMetaClass::gPreCalled && OSMetaClass::gPostCalled);
    assert(IOService::gRegisteredSvc != nullptr);
    assert(gaokun_spmi::gSpmiFindCalls == 0u);
    assert(IOService::gRegisteredSvc->strProps["IOUserClientClass"] == "AppleSMCSensorDispatcherUserClient");
    assert(plat.strProps.count("GaokunThermal") == 1u);

    // 3. Unentitled client is refused.
    auto *badUc = AppleSMCSensorDispatcherUserClient::alloc();
    assert(!badUc->initWithTask(reinterpret_cast<task_t>(0x9999), nullptr, 0));
    badUc->release();

    // 4. Entitled client passes selectors 0..3 and rejects selector 4+.
    auto *uc = AppleSMCSensorDispatcherUserClient::alloc();
    assert(uc->initWithTask(IOUserClient::gEntitledTask, nullptr, 0));
    assert(uc->start(IOService::gRegisteredSvc));
    assert(uc->strProps[kIOUserClientDefaultLockingKey] == "true");

    uint64_t countOut = 0;
    IOExternalMethodArguments a0{};
    a0.scalarOutput = &countOut;
    a0.scalarOutputCount = 1u;
    assert(uc->externalMethod(0, &a0, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(countOut == 1u);

    uint32_t keys[15]{};
    IOExternalMethodArguments a1{};
    a1.structureOutput = keys;
    a1.structureOutputSize = sizeof(keys);
    assert(uc->externalMethod(1, &a1, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(keys[0] == gaokun::thermal::kKeyMtpl);

    uint32_t vals[15]{};
    IOExternalMethodArguments a2{};
    a2.structureOutput = vals;
    a2.structureOutputSize = sizeof(vals);
    assert(uc->externalMethod(2, &a2, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(vals[0] == 0u);

    uint8_t wr[88]{};
    wr[0] = 2u;
    IOExternalMethodArguments a3{};
    a3.structureInput = wr;
    a3.structureInputSize = sizeof(wr);
    assert(uc->externalMethod(3, &a3, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    wr[0] = 6u; // > 5 pairs -> bad argument
    assert(uc->externalMethod(3, &a3, nullptr, nullptr, nullptr) == kIOReturnBadArgument);

    assert(uc->externalMethod(4, &a0, nullptr, nullptr, nullptr) == kIOReturnUnsupported);

    // 5a. PR #92 regression: hot EC NTC (69 C) followed by invalid EC NTC (mask=0)
    //     MUST clear cached skin snapshot so evaluateThermal() does NOT reconsume 69 C -> OverTemp!
    assert(IOService::gRoot.warnings.size() == 1u && IOService::gRoot.warnings[0] == 0u);
    gMockSkinTemp = 690; gMockNtcValid = true;
    gNowMs += 1000ULL; gaokun_thermal_tick();
    assert(gCachedSkinValid && gCachedSkinTemp == 690);
    gMockNtcValid = false; // EC NTC becomes invalid before 3 s dwell completes!
    gNowMs += 1000ULL; gaokun_thermal_tick();
    assert(!gCachedSkinValid);
    gNowMs += 2500ULL; gaokun_thermal_tick();
    assert(gaokun_thermal_pressure_level() == 0u);
    assert(IOService::gRoot.overTempCount == 0u);
    gMockSkinTemp = 340; gMockNtcValid = true;

    // 5b. PR #92 regression: 76 C at t=0,1,2s + single 105 C spike at t=3s -> level 1 ONLY (NO OverTemp!).
    gMockCpuTemp = 760; gMockGpuTemp = 760; gMockGpuValid = true;
    gNowMs += 1000ULL; gaokun_thermal_tick(); // t0
    gNowMs += 1000ULL; gaokun_thermal_tick(); // t0 + 1s
    gNowMs += 1000ULL; gaokun_thermal_tick(); // t0 + 2s
    assert(gaokun_thermal_pressure_level() == 0u);
    gMockCpuTemp = 1050; gMockGpuTemp = 1050;
    gNowMs += 1000ULL; gaokun_thermal_tick(); // t0 + 3s: single 105 C sample!
    assert(gaokun_thermal_pressure_level() == 1u);
    assert(IOService::gRoot.overTempCount == 0u);
    assert(IOService::gRoot.warnings.size() == 1u); // silent at level 1!

    // 5c. Sustained thermal escalation -> IOPMrootDomain silence on Heavy(2), 100 on Trapping(3), 110 + OverTemp on Sleeping(4).
    gMockCpuTemp = 880; gMockGpuTemp = 880; // Heavy (2)
    gNowMs += 2000ULL; gaokun_thermal_tick();
    gNowMs += 3100ULL; gaokun_thermal_tick();
    assert(gaokun_thermal_pressure_level() == 2u);
    assert(IOService::gRoot.warnings.size() == 1u); // silent!

    gMockCpuTemp = 980; gMockGpuTemp = 980; // Trapping (3)
    gNowMs += 2000ULL; gaokun_thermal_tick();
    gNowMs += 3100ULL; gaokun_thermal_tick();
    assert(gaokun_thermal_pressure_level() == 3u);
    assert(gaokun_video_pressure_level() == 3u);
    assert(IOService::gRoot.warnings.back() == 100u);
    assert(IOService::gRoot.overTempCount == 0u);

    gMockCpuTemp = 1050; gMockGpuTemp = 1050; // Sleeping (4)
    gNowMs += 2000ULL; gaokun_thermal_tick();
    gNowMs += 3100ULL; gaokun_thermal_tick();
    assert(gaokun_thermal_pressure_level() == 4u);
    assert(IOService::gRoot.warnings.back() == 110u);
    assert(IOService::gRoot.overTempCount == 1u);

    // Selector 2 reads live level 4.
    assert(uc->externalMethod(2, &a2, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(vals[0] == 4u);

    assert(uc->clientClose() == kIOReturnSuccess);
    uc->release();
    IOService::gRegisteredSvc->detach(&plat);
    IOService::gRegisteredSvc = nullptr;
    puts("PASS GaokunThermal.cpp dispatcher + IOPMrootDomain + entitlement (ASan/UBSan)");
    return 0;
}
""")
            exe = work / "test_thermal"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-DXNU_TARGET_OS_OSX=1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "board/gaokun3/native",
                work / "GaokunThermalTest.cpp", harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
