#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""ASan/UBSan integration tests for AppleSMC 'zETM' Low Power Mode
(GaokunAppleSmc.cpp + GaokunPmPolicy.cpp) and EPSS Gear 3 soft ceiling (GaokunPerf.cpp)."""

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

SMC_PM_STUB_HEADERS = {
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
    kIOReturnSuccess       = 0,
    kIOReturnError         = -536870212,
    kIOReturnNoMemory      = -536870211,
    kIOReturnBadArgument   = -536870206,
    kIOReturnUnsupported   = -536870201,
    kIOReturnNotPrivileged = -536870207,
    kIOReturnNotWritable   = -536870193,
};
inline void IOLog(const char *, ...) {}
""",
    "IOKit/IOLocks.h": r"""
#pragma once
#include <mutex>
struct IOLock { std::mutex m; };
inline IOLock *IOLockAlloc() { return new IOLock{}; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->m.lock(); }
inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }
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
class OSDictionary : public OSObject {};
struct OSMetaClass {
    static void *preModLoad(const char *) { return reinterpret_cast<void *>(1); }
    static int postModLoad(void *) { return 0; }
};
#define OSDeclareDefaultStructors(cls) \
    public: static cls *alloc() { return new cls(); }
#define OSDefineMetaClassAndStructors(cls, super)
#define OSTypeAlloc(cls) cls::alloc()
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
#define OSSafeReleaseNULL(ptr) do { if (ptr) { (ptr)->release(); (ptr) = nullptr; } } while (0)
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
    "kern/task.h": r"""
#pragma once
#include <stdint.h>
typedef void *task_t;
task_t current_task(void);
""",
    "mach/kmod.h": r"""
#pragma once
struct kmod_info_t { const char *name; };
""",
    "IOKit/IOService.h": r"""
#pragma once
#include <IOKit/IOLib.h>
#include <kern/task.h>
#include <libkern/c++/OSString.h>
#include <map>
#include <string>
class IOUserClient;
class IOService : public OSObject {
public:
    static inline IOService *gPlatPtr = nullptr;
    static inline IOService *gRegisteredSmc = nullptr;
    std::map<std::string, std::string> props;
    std::map<std::string, uint64_t> numProps;
    std::string name;

    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual void free() {}
    virtual bool attach(IOService *) { return true; }
    virtual void detach(IOService *) {}
    virtual bool start(IOService *) { return true; }
    virtual void terminate() {}
    void setName(const char *n) { name = n ? n : ""; }
    void registerService() { if (name == "AppleSMC") gRegisteredSmc = this; }
    void setProperty(const char *k, OSString *v) { if (k && v) props[k] = v->val; }
    void setProperty(const char *k, unsigned long long v, unsigned) { if (k) numProps[k] = v; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) {
        return kIOReturnUnsupported;
    }
    virtual IOReturn newUserClient(task_t, void *, UInt32, IOUserClient **) {
        return kIOReturnUnsupported;
    }
    static IOService *getPlatform() { return gPlatPtr; }
};
""",
    "IOKit/IOPlatformExpert.h": "#pragma once\n#include <IOKit/IOService.h>\n",
    "IOKit/IOUserClient.h": r"""
#pragma once
#include <IOKit/IOService.h>
#define kIOClientPrivilegeAdministrator "root"
struct IOExternalMethodDispatch {};
struct IOExternalMethodArguments {
    const void *structureInput;
    size_t      structureInputSize;
    void       *structureOutput;
    size_t      structureOutputSize;
};
class IOUserClient : public IOService {
public:
    virtual bool initWithTask(task_t, void *, UInt32, OSDictionary *) { return true; }
    virtual IOReturn clientClose() { return kIOReturnSuccess; }
    virtual IOReturn externalMethod(uint32_t, IOExternalMethodArguments *,
                                    IOExternalMethodDispatch *, OSObject *, void *) {
        return kIOReturnUnsupported;
    }
    static IOReturn clientHasPrivilege(void *securityToken, const char *privilegeName);
};
""",
    "pexpert/pexpert.h": r"""
#pragma once
#include <stdint.h>
bool PE_parse_boot_argn(const char *arg, void *out, int len);
""",
    "sys/systm.h": "#pragma once\n#include <stdio.h>\n",
}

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
    "IOKit/IOLocks.h": r"""
#pragma once
struct IOLock { int held = 0; };
inline IOLock *IOLockAlloc() { return new IOLock{}; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { ++l->held; }
inline void IOLockUnlock(IOLock *l) { --l->held; }
""",
    "IOKit/IOMemoryDescriptor.h": "#pragma once\n",
    "IOKit/IODeviceMemory.h": r"""
#pragma once
#include <stdint.h>
void *mock_perf_map(uint64_t pa, uint64_t len);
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
        void *v = mock_perf_map(pa, len);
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
    "kern/clock.h": "#pragma once\n#include <stdint.h>\nenum { kMillisecondScale = 1000000 };\n",
    "kern/thread.h": r"""
#pragma once
#include <stdint.h>
typedef int kern_return_t;
typedef int wait_result_t;
typedef void *thread_t;
typedef void *event_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
enum { KERN_SUCCESS = 0, THREAD_UNINT = 0, THREAD_WAITING = -1, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1 };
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
    CPU_STATE_USER = 0, CPU_STATE_SYSTEM = 1, CPU_STATE_IDLE = 2, CPU_STATE_NICE = 3,
    CPU_STATE_MAX = 4, HOST_CPU_LOAD_INFO_COUNT = 4,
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
    "pexpert/pexpert.h": "#pragma once\n#include <stdint.h>\nbool PE_parse_boot_argn(const char *arg, void *out, int len);\n",
    "sys/systm.h": "#pragma once\n#include <stdio.h>\n",
}


class TestPmPolicyIntegration(unittest.TestCase):
    def test_smc_zetm_to_pm_policy_end_to_end_under_asan(self):
        """Compile real GaokunAppleSmc.cpp + GaokunPmPolicy.cpp under ASan/UBSan and verify
        admin-only 'zETM' 168B dispatch, gk-lpm=0 rollback, ProMode override, and read-only SMC."""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            for rel, text in SMC_PM_STUB_HEADERS.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)

            # Remove the __asm__ Mach-O static initializer alias on host compilation.
            smc_src = (ROOT / "board/gaokun3/native/GaokunAppleSmc.cpp").read_text()
            smc_src = smc_src.replace(
                'void gaokun_smc_static_init(void) __asm__("__GLOBAL__sub_I_GaokunAppleSmc.cpp");',
                'inline void gaokun_smc_static_init(void) {}',
            )
            (work / "GaokunAppleSmcTest.cpp").write_text(smc_src)

            harness = work / "harness_smc_pm.cpp"
            harness.write_text(r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <mach/kmod.h>
#include "GaokunAppleSmcProto.h"
#include "GaokunPmPolicy.h"

extern "C" {
kmod_info_t g_kernel_kmod_info = { "gaokun-test" };
void proc_selfname(char *buf, int len) { snprintf(buf, size_t(len), "thermalmonitord"); }
int  gaokun_telemetry_sysctl_anchor(void) { return 0; }
void gaokun_smc_start(void);
void gaokun_pm_policy_start(void);
bool gaokun_low_power_mode(void);
uint32_t gaokun_pm_settings_mask(void);
}

static std::vector<bool> gHookCalls;
static std::vector<bool> gGpuHookCalls;
extern "C" void gaokun_perf_set_low_power(bool enabled) {
    gHookCalls.push_back(enabled);
}
extern "C" void gaokun_dcvs_set_low_power(bool enabled) {
    gGpuHookCalls.push_back(enabled);
}

static unsigned gBootLpm = 1u;
static task_t gRootTask = reinterpret_cast<task_t>(0x1001);
static task_t gUserTask = reinterpret_cast<task_t>(0x2002);
static task_t gCurTask = gRootTask;

task_t current_task(void) { return gCurTask; }
IOReturn IOUserClient::clientHasPrivilege(void *securityToken, const char *privilegeName) {
    if (privilegeName && !strcmp(privilegeName, kIOClientPrivilegeAdministrator) &&
        securityToken == reinterpret_cast<void *>(gRootTask)) {
        return kIOReturnSuccess;
    }
    return kIOReturnNotPrivileged;
}
bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gk-lpm") && len >= 4) { *(uint32_t *)out = gBootLpm; return true; }
    return false;
}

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
static_assert(sizeof(SmcParam168) == 168u, "168B jumbo struct");

static void putLe32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v & 0xFFu); p[1] = uint8_t((v >> 8) & 0xFFu);
    p[2] = uint8_t((v >> 16) & 0xFFu); p[3] = uint8_t((v >> 24) & 0xFFu);
}

static SmcParam168 makeZetmReq(uint32_t key, uint32_t dataSize, uint8_t num, uint8_t ver,
                               uint8_t seq, uint32_t lpmBits, uint32_t proBits) {
    SmcParam168 req{};
    req.key = key;
    req.dataSize = dataSize;
    req.data8 = gaokun_smc::kCmdWriteKey;
    req.bytes[0] = num;
    req.bytes[1] = ver;
    req.bytes[2] = seq;
    putLe32(req.bytes + 4u + 18u * 4u, lpmBits);
    putLe32(req.bytes + 4u + 27u * 4u, proBits);
    return req;
}

static IOReturn callSmc168(IOUserClient *uc, const SmcParam168 &in, SmcParam168 &out) {
    memset(&out, 0xA5, sizeof(out));
    IOExternalMethodArguments args{&in, sizeof(in), &out, sizeof(out)};
    return uc->externalMethod(2u, &args, nullptr, nullptr, nullptr);
}

int main() {
    using namespace gaokun::pm;
    IOService plat;
    IOService::gPlatPtr = &plat;

    // 1. gk-lpm=0 disables GaokunPmPolicy: AppleSMC MUST reject 'zETM' with kIOReturnNotWritable!
    gBootLpm = 0u;
    gaokun_pm_policy_start();
    gaokun_smc_start();
    IOService *smc = IOService::gRegisteredSmc;
    assert(smc != nullptr);

    IOUserClient *rootUc = nullptr;
    assert(smc->newUserClient(gRootTask, nullptr, 0u, &rootUc) == kIOReturnSuccess && rootUc);
    IOUserClient *userUc = nullptr;
    assert(smc->newUserClient(gUserTask, nullptr, 0u, &userUc) == kIOReturnSuccess && userUc);

    SmcParam168 out{};
    gCurTask = gRootTask;
    auto reqOn = makeZetmReq(kSmcKeyZetm, 120u, 29u, 1u, 1u, kFloat32PosOne, kFloat32PosZero);
    assert(callSmc168(rootUc, reqOn, out) == kIOReturnNotWritable);
    assert(!gaokun_low_power_mode());

    // 2. Enable GaokunPmPolicy (gk-lpm=1) — simulates normal boot!
    gBootLpm = 1u;
    gaokun_pm_policy_start();
    assert(!gaokun_low_power_mode());
    assert(!gHookCalls.empty() && gHookCalls.back() == false);
    assert(gGpuHookCalls == gHookCalls);
    assert(plat.props["GaokunPmPolicy"] == "st=2 src=smc lpm=0 ps=0 pro=0 wr=0 tr=0 seq=0");

    // 3. Unprivileged client CANNOT write 'zETM' (both non-root open AND root-handle forwarded to user).
    gCurTask = gUserTask;
    assert(callSmc168(userUc, reqOn, out) == kIOReturnNotWritable);
    assert(callSmc168(rootUc, reqOn, out) == kIOReturnNotWritable); // capability-forwarding guard!
    assert(!gaokun_low_power_mode());

    // 4. Root client writing OTHER SMC keys (e.g. 'zECm', 'CHLS') MUST still get kIOReturnNotWritable!
    gCurTask = gRootTask;
    auto reqOther = makeZetmReq(gaokun_smc::fourcc('z', 'E', 'C', 'm'), 64u, 11u, 1u, 1u, kFloat32PosOne, 0u);
    assert(callSmc168(rootUc, reqOther, out) == kIOReturnNotWritable);
    auto reqChls = makeZetmReq(gaokun_smc::fourcc('C', 'H', 'L', 'S'), 2u, 29u, 1u, 1u, kFloat32PosOne, 0u);
    assert(callSmc168(rootUc, reqChls, out) == kIOReturnNotWritable);

    // 5. Root client writing malformed 'zETM' (wrong dataSize, bad version, NaN) -> kIOReturnNotWritable.
    auto reqBadSz = makeZetmReq(kSmcKeyZetm, 80u, 29u, 1u, 1u, kFloat32PosOne, 0u);
    assert(callSmc168(rootUc, reqBadSz, out) == kIOReturnNotWritable);
    auto reqBadVer = makeZetmReq(kSmcKeyZetm, 120u, 29u, 2u, 1u, kFloat32PosOne, 0u);
    assert(callSmc168(rootUc, reqBadVer, out) == kIOReturnNotWritable);
    auto reqNan = makeZetmReq(kSmcKeyZetm, 120u, 29u, 1u, 1u, 0x7FC00000u, 0u);
    assert(callSmc168(rootUc, reqNan, out) == kIOReturnNotWritable);
    assert(!gaokun_low_power_mode());

    // 6. Verify 'zETM' is NEVER enumerated via #KEY / cmd 8.
    for (uint32_t i = 0; i < gaokun_smc::kKeyCount; ++i) {
        gaokun_smc::SmcParam80 in80{}, out80{};
        in80.data8 = gaokun_smc::kCmdGetKeyFromIndex;
        in80.data32 = i;
        IOExternalMethodArguments a80{&in80, sizeof(in80), &out80, sizeof(out80)};
        assert(rootUc->externalMethod(2u, &a80, nullptr, nullptr, nullptr) == kIOReturnSuccess);
        assert(out80.key != kSmcKeyZetm);
    }

    // 7. Root thermalmonitord writes 'zETM' with powerSaveActive=1.0f -> kIOReturnSuccess, lpm=1!
    assert(callSmc168(rootUc, reqOn, out) == kIOReturnSuccess);
    assert(out.result == gaokun_smc::kSmcSuccess && out.key == kSmcKeyZetm && out.dataSize == 120u);
    assert(gaokun_low_power_mode());
    assert(gaokun_pm_settings_mask() == kBitLowPower);
    assert(gHookCalls.back() == true && gGpuHookCalls == gHookCalls);
    assert(plat.props["GaokunPmPolicy"] == "st=2 src=smc lpm=1 ps=1 pro=0 wr=1 tr=1 seq=1");

    // 8. ProMode=1.0f overrides powerSaveActive=1.0f -> lpm=0.
    auto reqPro = makeZetmReq(kSmcKeyZetm, 120u, 29u, 1u, 2u, kFloat32PosOne, kFloat32PosOne);
    assert(callSmc168(rootUc, reqPro, out) == kIOReturnSuccess);
    assert(!gaokun_low_power_mode());
    assert(gHookCalls.back() == false && gGpuHookCalls == gHookCalls);
    assert(plat.props["GaokunPmPolicy"] == "st=2 src=smc lpm=0 ps=1 pro=1 wr=2 tr=2 seq=2");

    // 9. ProMode=0.0f while powerSaveActive=1.0f -> restores lpm=1.
    auto reqRestore = makeZetmReq(kSmcKeyZetm, 120u, 29u, 1u, 3u, kFloat32PosOne, kFloat32PosZero);
    assert(callSmc168(rootUc, reqRestore, out) == kIOReturnSuccess);
    assert(gaokun_low_power_mode());
    assert(gHookCalls.back() == true && gGpuHookCalls == gHookCalls);

    // 10. powerSaveActive=0.0f -> lpm=0 cleanly.
    auto reqOff = makeZetmReq(kSmcKeyZetm, 120u, 29u, 1u, 4u, kFloat32PosZero, kFloat32PosZero);
    assert(callSmc168(rootUc, reqOff, out) == kIOReturnSuccess);
    assert(!gaokun_low_power_mode());
    assert(gHookCalls.back() == false && gGpuHookCalls == gHookCalls);
    assert(plat.props["GaokunPmPolicy"] == "st=2 src=smc lpm=0 ps=0 pro=0 wr=4 tr=4 seq=4");

    rootUc->clientClose();
    rootUc->release();
    userUc->clientClose();
    userUc->release();
    puts("PASS GaokunAppleSmc + GaokunPmPolicy zETM LPM end-to-end (ASan/UBSan)");
    return 0;
}
""")
            exe = work / "test_smc_pm_policy"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "board/gaokun3/native",
                work / "GaokunAppleSmcTest.cpp",
                ROOT / "board/gaokun3/native/GaokunPmPolicy.cpp",
                harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)

    def test_gaokun_perf_low_power_gear3_clamp_and_thermal_preservation_under_asan(self):
        """Compile real GaokunPerf.cpp under ASan/UBSan and verify LPM caps at Gear 3 while preserving lower thermal caps."""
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

            harness = work / "harness_perf_lpm.cpp"
            harness.write_text(r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <mach/host_info.h>
#include "GaokunTouchStats.h"

GaokunTouchStats gTouch{};
extern "C" {
void gaokun_perf_start(void);
void gaokun_perf_set_low_power(bool);
volatile uint32_t native_legacy_swap_accepted_count = 0;
volatile uint32_t gk_ws_jit_seen = 0;
}

struct StopWorker {};
static uint32_t gEpssRegs[0x4000 / 4] = {};
static uint32_t gTsensRegs[0x200 / 4] = {};
static uint64_t gNowNs = 1000ULL * 1000000ULL;
static uint32_t gCpuUser = 0, gCpuIdle = 0;
static int gStep = 0;
static thread_continue_t gWorkerFn = nullptr;
static void *gWorkerArg = nullptr;
static bool gSawLpmCap3 = false;
static bool gSawThermalBelowLpm = false;
static bool gSawLpmRelease = false;

void *mock_perf_map(uint64_t pa, uint64_t) {
    if (pa == 0x18590000ULL) return gEpssRegs;
    if (pa == 0x0c263000ULL) return gTsensRegs;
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
static void syncObs() {
    static constexpr uint32_t kLit[6] = {43u, 58u, 76u, 87u, 110u, 125u};
    static constexpr uint32_t kBig[6] = {50u, 67u, 81u, 91u, 125u, 140u};
    const uint32_t li = gEpssRegs[(0x1000u + 0x320u) / 4u];
    const uint32_t bi = gEpssRegs[(0x2000u + 0x320u) / 4u];
    gEpssRegs[(0x1000u + 0x20u) / 4u] = li < 6u ? kLit[li] : 43u;
    gEpssRegs[(0x2000u + 0x20u) / 4u] = bi < 6u ? kBig[bi] : 50u;
}
extern "C" kern_return_t mock_host_statistics(host_t, host_flavor_t, host_info_t info, mach_msg_type_number_t *cnt) {
    syncObs();
    auto *cpu = reinterpret_cast<host_cpu_load_info_data_t *>(info);
    cpu->cpu_ticks[CPU_STATE_USER] = gCpuUser;
    cpu->cpu_ticks[CPU_STATE_SYSTEM] = 0;
    cpu->cpu_ticks[CPU_STATE_IDLE] = gCpuIdle;
    cpu->cpu_ticks[CPU_STATE_NICE] = 0;
    *cnt = HOST_CPU_LOAD_INFO_COUNT;
    return KERN_SUCCESS;
}

static void stepTick() {
    ++gStep;
    const std::string &prop = IOService::gPlat.lastEpssProp;
    if (gStep == 1) {
        gaokun_perf_set_low_power(true);
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 95; gCpuIdle += 5;
        return;
    }
    if (gStep == 2) {
        assert(gEpssRegs[(0x1000u + 0x320u) / 4u] == 3u);
        assert(gEpssRegs[(0x2000u + 0x320u) / 4u] == 3u);
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 95; gCpuIdle += 5;
        return;
    }
    if (gStep == 3) {
        assert(prop.find("tier=3") != std::string::npos);
        assert(prop.find("ep=3/3") != std::string::npos);
        assert(prop.find("lpm=1") != std::string::npos);
        gSawLpmCap3 = true;
        for (unsigned i = 0; i < 16u; ++i) gTsensRegs[(0xa0u + 4u * i) / 4u] = (1u << 21) | 740u;
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 95; gCpuIdle += 5;
        return;
    }
    if (gStep == 4) {
        assert(gEpssRegs[(0x2000u + 0x320u) / 4u] < 3u);
        gSawThermalBelowLpm = true;
        for (unsigned i = 0; i < 16u; ++i) gTsensRegs[(0xa0u + 4u * i) / 4u] = (1u << 21) | 420u;
        gaokun_perf_set_low_power(false);
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 95; gCpuIdle += 5;
        return;
    }
    if (gStep == 5) {
        assert(gEpssRegs[(0x2000u + 0x320u) / 4u] >= 4u);
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 95; gCpuIdle += 5;
        return;
    }
    if (gStep == 6) {
        assert(prop.find("lpm=0") != std::string::npos);
        gSawLpmRelease = true;
        throw StopWorker{};
    }
    assert(false);
}

void IOSleep(unsigned) { stepTick(); }
wait_result_t assert_wait_timeout(event_t, int, uint32_t, uint32_t) { return THREAD_WAITING; }
void clear_wait(thread_t, wait_result_t) {}
void thread_wakeup(event_t) {}
wait_result_t thread_block(thread_continue_t) { stepTick(); return THREAD_AWAKENED; }

int main() {
    auto setupDom = [](uint32_t base, const uint32_t *m, unsigned n, bool perCore) {
        gEpssRegs[(base + 0x00u) / 4u] = 1u;
        gEpssRegs[(base + 0xb0u) / 4u] = perCore ? 1u : 0u;
        for (unsigned i = 0; i < n; ++i)
            gEpssRegs[(base + 0x100u + 4u * i) / 4u] = (1u << 30) | (4u << 16) | m[i];
        gEpssRegs[(base + 0x100u + 4u * n) / 4u] = (1u << 30) | (4u << 16) | m[n - 1];
    };
    static constexpr uint32_t kL3[3]  = {66u, 78u, 88u};
    static constexpr uint32_t kLit[6] = {43u, 58u, 76u, 87u, 110u, 125u};
    static constexpr uint32_t kBig[6] = {50u, 67u, 81u, 91u, 125u, 140u};
    setupDom(0x0000u, kL3, 3, false);
    setupDom(0x1000u, kLit, 6, true);
    setupDom(0x2000u, kBig, 6, true);
    syncObs();
    for (unsigned i = 0; i < 16u; ++i) gTsensRegs[(0xa0u + 4u * i) / 4u] = (1u << 21) | 400u;

    gaokun_perf_start();
    assert(gWorkerFn != nullptr);
    try { gWorkerFn(gWorkerArg, 0); } catch (const StopWorker &) {}
    assert(gSawLpmCap3 && gSawThermalBelowLpm && gSawLpmRelease);
    puts("PASS GaokunPerf.cpp Low Power Mode Gear 3 clamp + thermal preservation (ASan/UBSan)");
    return 0;
}
""")
            exe = work / "test_perf_lpm"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "board/gaokun3/native",
                work / "GaokunPerfTest.cpp", harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)

    def test_gaokun_dcvs_inc_low_power_clamp_wake_and_rollback_under_asan(self):
        """Compile real gpu/native/GaokunDcvs.inc under ASan/UBSan and verify L6->L3 clamp,
        WakeLpm early wakeup with 0 ReadingWindow bad samples, 65 C Cooling priority,
        L3->L6 restore, and gk-lpm-gpu=0 rollback."""
        dcvs_stubs = {
            "kern/clock.h": "#pragma once\n#include <stdint.h>\nenum { kMillisecondScale = 1000000 };\n",
            "kern/cpu_data.h": "#pragma once\ninline bool preemption_enabled() { return true; }\ninline bool ml_get_interrupts_enabled() { return true; }\n",
            "kern/thread.h": r"""
#pragma once
#include <stdint.h>
typedef int kern_return_t;
typedef int wait_result_t;
typedef void *thread_t;
typedef void *event_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
enum { KERN_SUCCESS = 0, THREAD_UNINT = 0, THREAD_WAITING = -1, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 1 };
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
            "pexpert/pexpert.h": "#pragma once\n#include <stdint.h>\nbool PE_parse_boot_argn(const char *arg, void *out, int len);\n",
        }
        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

struct StopDcvs {};
static uint64_t gNowUs = 100000ULL;
static int gTempDeciC = 450;
static unsigned gBusyPctMock = 90u;
static unsigned gBootLpmGpu = 1u;
static unsigned gWakeupCalls = 0u;
static unsigned gStep = 0u;
static std::vector<unsigned> gHfiLevels;
static bool gTestingRollback = false;
static bool gTestingEarlyLpm = false;
static bool gTestingIfpcOn = false;
static unsigned gIfpcIdleTicks = 0u;
static unsigned gIfpcPanelOffTicks = 0u;
static unsigned gAccessibleGxCalls = 0u;
static unsigned gAccessibleCxOnlyCalls = 0u;
static unsigned gReadCpCalls = 0u;
static unsigned gReadCxOnlyCalls = 0u;

static uint64_t mach_absolute_time(void) { return gNowUs * 1000ULL; }
static void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
static void IOSleep(unsigned) {}
static bool gaokun_rotation_active(void) { return true; }
static unsigned gaokun_gpuss_temperature(int *peak) { if (peak) *peak = gTempDeciC; return 255u; }

struct LivePanel { bool orderedScan = true; bool timed = false; };
static LivePanel gPanel{};
static LivePanel *livePanel = &gPanel;

struct A690GmuHfi { bool poisoned = false; uint32_t pending_header = 0; void *cookie = nullptr; };
struct A690GmuStartup { bool completed = true; };
struct A690GmuDevice { bool poisoned = false; A690GmuHfi hfi{}; A690GmuStartup startup{}; };
struct GxState { bool gx_on = true; uint32_t vote_status = 0, vote_error = 0; };
struct HfiGpuEntry { uint64_t hz = 0; };
struct HfiTable { unsigned gpu_count = 9; unsigned bandwidth_count = 1; HfiGpuEntry gpu[9]{}; uint32_t ddr_data[16][8]{}; };
struct Device { A690GmuDevice gmu{}; GxState gx{}; HfiTable hfi{}; };
struct Rsc {};
struct Platform { Device *device = nullptr; Rsc rsc{}; unsigned io[8]{}; };

enum { AdrenoHfiSuccess = 0 };
static int AdrenoHfiExchange(A690GmuHfi *, unsigned cmd, const uint32_t *req, size_t n,
                             unsigned, int (*)(void *), uint32_t *, size_t, size_t *outCnt, uint32_t *err) {
    assert(cmd == 30u && n == 3u && req[0] == 1u && req[2] == 0u);
    assert(req[1] >= 1u && req[1] <= 6u);
    gHfiLevels.push_back(req[1]);
    if (outCnt) *outCnt = 0;
    if (err) *err = 0;
    return AdrenoHfiSuccess;
}

extern "C" {
uint32_t gk_display_submit = 1u;
bool gaokun_ifpc_active(void) { return gTestingIfpcOn; }
void gaokun_ifpc_idle_tick(bool panelOff) {
    ++gIfpcIdleTicks;
    if (panelOff) ++gIfpcPanelOffTicks;
}
uint32_t gaokun_ifpc_sleep_cap_ms(bool) { return 0u; }
}
namespace gaokun {
static bool dcvsBudget(const Rsc &, const Device &, unsigned lv) { return lv >= 1u && lv <= 6u; }
static void publishPerfStats(unsigned, bool, unsigned, uint64_t, bool) {}
static unsigned gaokun_runtime_hz(void) { return 120u; }
namespace telemetry {
static bool accessible(const Platform &, bool needGx = true) {
    if (needGx) ++gAccessibleGxCalls;
    else ++gAccessibleCxOnlyCalls;
    return true;
}
static bool word(unsigned, unsigned off, uint32_t &out) {
    if (off == 0x5000) { out = 0u; return true; }
    if (off == 0x5180) { out = 1u; return true; }
    if (off == 0x5192) { out = 0u; return true; }
    if (off == 0x50e8) { out = 0xf11u; return true; }
    out = 0u;
    return true;
}
static uint64_t gXo = 1920000ULL, gCp = 10000000ULL, gBusy = 1000000ULL;
static uint64_t gLastReadUs = 0ULL;
} // namespace telemetry
} // namespace gaokun

#include "GaokunDcvs.h"
namespace gaokun::telemetry {
static unsigned readCounters(const Platform &, Counters &c, bool includeCP) {
    if (includeCP) ++gReadCpCalls;
    else ++gReadCxOnlyCalls;
    const uint64_t dt = gLastReadUs ? (gNowUs - gLastReadUs) : 36000ULL;
    gLastReadUs = gNowUs;
    const uint64_t ticks = dt * 192ULL / 10ULL;
    gXo += ticks;
    gBusy += ticks * gBusyPctMock / 100ULL;
    gCp += ticks * 20ULL;
    c.xo = gXo; c.cp = gCp; c.busy = gBusy; c.table = 0; c.done = 10; c.skew = 10;
    return 0u;
}
} // namespace gaokun::telemetry

using namespace gaokun;
#include "GaokunDcvs.inc"

bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gk-lpm-gpu") && len >= 4) { *(uint32_t *)out = gBootLpmGpu; return true; }
    return false;
}
thread_t current_thread(void) { return nullptr; }
void thread_set_thread_name(thread_t, const char *) {}
kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *) { return KERN_SUCCESS; }
void thread_deallocate(thread_t) {}
void thread_terminate(thread_t) { throw StopDcvs{}; }
void clear_wait(thread_t, wait_result_t) {}
void thread_wakeup(event_t) { ++gWakeupCalls; }

static std::string readDcvs() {
    char buf[384]{};
    const int n = gaokun_dcvs_read(buf, sizeof(buf));
    assert(n > 0 && n <= int(sizeof(buf)));
    return std::string(buf);
}

wait_result_t assert_wait_timeout(event_t, int, uint32_t, uint32_t) { return THREAD_WAITING; }
wait_result_t thread_block(thread_continue_t) {
    ++gStep;
    ++gk_display_submit;
    if (gTestingRollback) {
        if (gStep <= 4u) { gNowUs += 36000ULL; return THREAD_TIMED_OUT; }
        assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 6u);
        assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);
        const auto s = readDcvs();
        assert(s.find("ack=6 ") != std::string::npos);
        assert(s.find("lpm=0") != std::string::npos);
        gaokun::dcvs::put(gaokun::dcvs::st.stop, 1u);
        return THREAD_AWAKENED;
    }
    if (gTestingEarlyLpm) {
        if (gStep <= 4u) { gNowUs += 36000ULL; return THREAD_TIMED_OUT; }
        assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 3u);
        assert(gaokun::dcvs::get(gaokun::dcvs::st.high) == 3u);
        assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);
        const auto s = readDcvs();
        assert(s.find("ack=3 ") != std::string::npos);
        assert(s.find("lpm=1") != std::string::npos);
        gaokun::dcvs::put(gaokun::dcvs::st.stop, 1u);
        return THREAD_AWAKENED;
    }
    if (gTestingIfpcOn) {
        if (gStep <= 3u) { gNowUs += 25000ULL; return THREAD_TIMED_OUT; }
        if (gStep == 4u) {
            // Verify CX-only telemetry & send(), plus idle tick invocation; then wake on panel-off!
            assert(gAccessibleGxCalls == 0u && gAccessibleCxOnlyCalls > 0u);
            assert(gReadCpCalls == 0u && gReadCxOnlyCalls > 0u);
            assert(gIfpcIdleTicks >= 4u && gIfpcPanelOffTicks == 0u);
            const unsigned wakesBefore = gWakeupCalls;
            gNowUs += 5000ULL;
            gaokun_dcvs_set_panel_off(true);
            assert(gWakeupCalls == wakesBefore + 1u); // WakePanel fired!
            return THREAD_AWAKENED;
        }
        assert(gIfpcPanelOffTicks >= 1u);
        assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);
        gaokun::dcvs::put(gaokun::dcvs::st.stop, 1u);
        return THREAD_AWAKENED;
    }
    if (gStep <= 3u) {
        // Build ReadingWindow anchors and climb L1 -> L5 -> L6.
        gNowUs += 36000ULL;
        return THREAD_TIMED_OUT;
    }
    if (gStep == 4u) {
        // Now at L6 with valid ReadingWindow (prev + cur): toggle LPM ON mid-sleep (+5 ms)!
        assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 6u);
        const unsigned wakesBefore = gWakeupCalls;
        gNowUs += 5000ULL; // early wake 5 ms after cur!
        gaokun_dcvs_set_low_power(true);
        assert(gWakeupCalls == wakesBefore + 1u); // WakeLpm fired immediately!
        return THREAD_AWAKENED;
    }
    if (gStep == 5u) {
        // Must have clamped L6 -> L3 with ZERO bad ReadingWindow samples!
        assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 3u);
        assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);
        const auto s = readDcvs();
        assert(s.find("ack=3 ") != std::string::npos);
        assert(s.find("lpm=1") != std::string::npos);
        // Sustained 95% load while LPM ON must stay at L3; then inject 65.0 C hot!
        gBusyPctMock = 95u;
        gNowUs += 36000ULL;
        return THREAD_TIMED_OUT;
    }
    if (gStep == 6u) {
        assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 3u);
        gTempDeciC = 650; // 65.0 C -> Cooling MUST override LPM to L1!
        gNowUs += 36000ULL;
        return THREAD_TIMED_OUT;
    }
    if (gStep == 7u) {
        assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 1u);
        assert(gaokun::dcvs::get(gaokun::dcvs::st.cooling) == 1u);
        gTempDeciC = 550; // cool down across 3 polls while LPM still ON
        gNowUs += 36000ULL;
        return THREAD_TIMED_OUT;
    }
    if (gStep <= 9u) {
        gNowUs += 36000ULL;
        return THREAD_TIMED_OUT;
    }
    if (gStep == 10u) {
        // Recovered from Cooling, STILL capped at L3 because LPM is ON!
        assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 3u);
        assert(gaokun::dcvs::get(gaokun::dcvs::st.cooling) == 0u);
        // Now toggle LPM OFF mid-sleep (+5 ms) -> WakeLpm fires immediately!
        const unsigned wakesBefore = gWakeupCalls;
        gNowUs += 5000ULL;
        gaokun_dcvs_set_low_power(false);
        assert(gWakeupCalls == wakesBefore + 1u);
        return THREAD_AWAKENED;
    }
    if (gStep <= 12u) {
        gNowUs += 36000ULL;
        return THREAD_TIMED_OUT;
    }
    assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 6u);
    assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);
    const auto s = readDcvs();
    assert(s.find("ack=6 ") != std::string::npos);
    assert(s.find("lpm=0") != std::string::npos);
    gaokun::dcvs::put(gaokun::dcvs::st.stop, 1u);
    return THREAD_AWAKENED;
}

int main(int argc, char **argv) {
    (void)&gaokun::dcvs::sample;
    Device dev{};
    dev.gmu.hfi.cookie = &dev.gmu;
    dev.hfi.gpu[1].hz = 270000000ULL;
    Platform plat{};
    plat.device = &dev;

    gaokun::dcvs::put(gaokun::dcvs::st.current, gaokun::dcvs::floorLevel);
    gaokun::dcvs::put(gaokun::dcvs::st.high, gaokun::dcvs::floorLevel);
    gaokun::dcvs::put(gaokun::dcvs::st.stage, gaokun::dcvs::Running);

    if (argc > 1 && !strcmp(argv[1], "--rollback")) {
        gTestingRollback = true;
        gBootLpmGpu = 0u;
        gaokun_dcvs_set_low_power(true); // set BEFORE run() starts!
    } else if (argc > 1 && !strcmp(argv[1], "--early-lpm")) {
        gTestingEarlyLpm = true;
        gaokun_dcvs_set_low_power(true); // LPM toggled before DCVS thread starts
    } else if (argc > 1 && !strcmp(argv[1], "--ifpc")) {
        gTestingIfpcOn = true;
    }
    try { gaokun::dcvs::run(&plat, 0); } catch (const StopDcvs &) {}
    assert(gaokun::dcvs::get(gaokun::dcvs::st.error) == 0u);
    if (gTestingIfpcOn) {
        assert(gAccessibleGxCalls == 0u && gAccessibleCxOnlyCalls > 0u);
        assert(gReadCpCalls == 0u && gReadCxOnlyCalls > 0u);
        puts("PASS GaokunDcvs.inc IFPC-on CX-only + WakePanel idle ticks (ASan/UBSan)");
    } else {
        // IFPC-off invariant: ALWAYS check GX power + CP counters, ZERO idle ticks!
        assert(gAccessibleCxOnlyCalls == 0u && gAccessibleGxCalls > 0u);
        assert(gReadCxOnlyCalls == 0u && gReadCpCalls > 0u);
        assert(gIfpcIdleTicks == 0u);
        if (gTestingRollback)
            puts("PASS GaokunDcvs.inc gk-lpm-gpu=0 rollback ignores LPM (ASan/UBSan)");
        else if (gTestingEarlyLpm)
            puts("PASS GaokunDcvs.inc pre-start LPM caps at L3 from poll 1 (ASan/UBSan)");
        else
            puts("PASS GaokunDcvs.inc WakeLpm L6->L3 clamp + 0-bad ReadingWindow + 65C Cooling + L3->L6 restore (ASan/UBSan)");
    }
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            for rel, text in dcvs_stubs.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)
            src = work / "dcvs_lpm_host.cpp"
            exe = work / "dcvs_lpm_host"
            src.write_text(harness)
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "gpu/native",
                src, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)
            subprocess.run([exe, "--rollback"], check=True)
            subprocess.run([exe, "--early-lpm"], check=True)
            subprocess.run([exe, "--ifpc"], check=True)


if __name__ == "__main__":
    unittest.main()
