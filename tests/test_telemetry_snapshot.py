#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bound hw.gaokun.telemetry sysctl buffer capacity, verify BSD build wiring, and
run ASan/UBSan integration tests compiling real GaokunPerf.cpp + GaokunAppleSmc.cpp
(zero-MMIO cache-only GPU reads, invalid-poll clearing, >10s expiry, mtpl_ok formatting)."""
import ast
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SYSCTL = (ROOT / "board/gaokun3/native/GaokunTelemetrySysctl.c").read_text()
PROTO = (ROOT / "board/gaokun3/native/GaokunAppleSmcProto.h").read_text()
SMC = (ROOT / "board/gaokun3/native/GaokunAppleSmc.cpp").read_text()
KERNEL_BOARD = (ROOT / "tools/_lib/kernel_board.py").read_text()
DEVICE = (ROOT / "tools/_lib/device.py").read_text()

STUB_HEADERS = {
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
enum { kIOMapAnywhere = 1, kIOMapInhibitCache = 2, kIOMapReadOnly = 4, kIOMapCacheMask = 2 };
inline void IOLog(const char *, ...) {}
inline void IOSleep(unsigned) {}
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
    "kern/task.h": "#pragma once\n#include <stdint.h>\ntypedef void *task_t;\ntask_t current_task(void);\n",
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
inline thread_t current_thread(void) { return nullptr; }
inline void thread_set_thread_name(thread_t, const char *) {}
inline kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *) { return KERN_SUCCESS; }
inline void thread_deallocate(thread_t) {}
inline void thread_terminate(thread_t) {}
inline wait_result_t assert_wait_timeout(event_t, int, uint32_t, uint32_t) { return THREAD_TIMED_OUT; }
inline void clear_wait(thread_t, wait_result_t) {}
inline wait_result_t thread_block(thread_continue_t) { return THREAD_TIMED_OUT; }
inline void thread_wakeup(event_t) {}
""",
    "mach/kmod.h": "#pragma once\nstruct kmod_info_t { const char *name; };\n",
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
    static IOReturn clientHasPrivilege(void *, const char *) { return kIOReturnNotPrivileged; }
};
""",
    "pexpert/pexpert.h": "#pragma once\n#include <stdint.h>\nbool PE_parse_boot_argn(const char *arg, void *out, int len);\n",
    "sys/systm.h": "#pragma once\n#include <stdio.h>\n",
}


class TelemetrySnapshotTest(unittest.TestCase):
    def test_sysctl_buffer_budget(self):
        self.assertIn("SYSCTL_NODE(_hw, OID_AUTO, gaokun,", SYSCTL)
        self.assertIn("SYSCTL_PROC(_hw_gaokun, OID_AUTO, telemetry,", SYSCTL)

        handler = SYSCTL.split("static int gaokun_telemetry_sysctl ", 1)[1].split("\n}", 1)[0]
        self.assertIn("gaokun_snapshot_out(", handler)
        self.assertNotIn("EAGAIN", handler)
        capacity = int(re.search(r"char text\[(\d+)\]", handler)[1])

        reader = PROTO.split("inline int formatTelemetrySnapshot(", 1)[1].split("\n}", 1)[0]
        parts = re.findall(r'snprintf\([^,]+,[^,]+,\s*((?:"[^"]+"\s*)+),', reader)
        self.assertEqual(len(parts), 1)
        self.assertEqual(len(parts), reader.count("snprintf("))
        fmt = ast.literal_eval("(" + parts[0] + ")")
        digits = {"%u": 10, "%d": 11, "%x": 8, "%llu": 20}
        longest = re.sub(r"%(?:llu|u|d|x)", lambda m: "9" * digits[m[0]], fmt)
        self.assertNotIn("%", longest, "review the width of the new format specifier")
        self.assertGreaterEqual(capacity, len(longest.encode()) + 1)

    def test_bsd_compile_and_link_wiring(self):
        self.assertIn("GaokunTelemetrySysctl.c", KERNEL_BOARD)
        self.assertIn('compile_obj(SOURCE / "GaokunTelemetrySysctl.c")', DEVICE)
        self.assertIn("gaokun_telemetry_sysctl_anchor()", SMC)
        self.assertIn("gaokun_telemetry_read(", SMC)
        self.assertIn("gaokun_gpuss_temperature_cached(", SMC)
        self.assertNotIn("gaokun_gpuss_temperature_stats(", SMC)

    def test_perf_and_smc_zero_mmio_and_gpu_expiry_under_asan(self):
        """Compile real GaokunPerf.cpp (-DGK3_MAIN=1) + GaokunAppleSmc.cpp under ASan/UBSan:
        verify SMC/sysctl GPU reads perform ZERO MMIO/map calls on cold, warm, invalid, and
        expired (>10s) cache states, invalid GPU polls immediately clear cache, and mtpl_ok
        disambiguates missing vs Nominal(0) thermal pressure."""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            for rel, text in STUB_HEADERS.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)

            smc_src = (ROOT / "board/gaokun3/native/GaokunAppleSmc.cpp").read_text()
            smc_src = smc_src.replace(
                'void gaokun_smc_static_init(void) __asm__("__GLOBAL__sub_I_GaokunAppleSmc.cpp");',
                'inline void gaokun_smc_static_init(void) {}',
            )
            (work / "GaokunAppleSmcTest.cpp").write_text(smc_src)

            perf_src = (ROOT / "board/gaokun3/native/GaokunPerf.cpp").read_text()
            rd_orig = (
                '    uint32_t read(unsigned off) const {\n'
                '        uint32_t value=base[off/4];\n'
                '        __asm__ volatile("dsb ld" ::: "memory");\n'
                '        return value;\n'
                '    }'
            )
            wr_orig = (
                '    bool vote(unsigned off,unsigned index) const {\n'
                '        if (read(off)==index) return true;\n'
                '        base[off/4]=index;\n'
                '        __asm__ volatile("dsb sy" ::: "memory");\n'
                '        return read(off)==index;\n'
                '    }'
            )
            self.assertIn(rd_orig, perf_src)
            self.assertIn(wr_orig, perf_src)
            perf_src = (
                '#include <stdint.h>\n'
                'extern "C" uint32_t mock_perf_rd32(volatile uint32_t *, unsigned);\n'
                + perf_src.replace(
                    rd_orig,
                    '    uint32_t read(unsigned off) const { return mock_perf_rd32(base, off); }',
                    1,
                ).replace(
                    wr_orig,
                    '    bool vote(unsigned off,unsigned index) const { (void)off; (void)index; return true; }',
                    1,
                )
            )
            (work / "GaokunPerfTest.cpp").write_text(perf_src)

            harness = work / "harness_smc_perf.cpp"
            harness.write_text(r"""
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <mach/host_info.h>
#include <mach/kmod.h>
#include "GaokunAppleSmcProto.h"
#include "GaokunEcBus.h"
#include "GaokunTouchStats.h"

GaokunTouchStats gTouch{};

extern "C" {
kmod_info_t g_kernel_kmod_info = { "gaokun-test" };
volatile uint32_t native_legacy_swap_accepted_count = 0u;
volatile uint32_t gk_ws_jit_seen = 0u;
void proc_selfname(char *buf, int len) { snprintf(buf, size_t(len), "stats"); }
int  gaokun_telemetry_sysctl_anchor(void) { return 0; }
void gaokun_smc_start(void);
int  gaokun_telemetry_read(char *text, size_t capacity);
unsigned gaokun_gpuss_temperature(int *peak);
unsigned gaokun_gpuss_temperature_cached(int *peakDeciC, int *avgDeciC);
int  gaokun_cpu8_online(void) { return 1; }
void gaokun_dcvs_notify_input(void) {}
void gaokun_dcvs_set_panel_off(bool) {}
void gaokun_touch_stats(uint64_t *, uint64_t *, uint64_t *, uint64_t *) {}
host_t mock_host_self(void) { return nullptr; }
int mock_host_statistics(host_t, host_flavor_t, host_info_t, mach_msg_type_number_t *) { return -1; }
}

static uint32_t gMockMtpl = UINT32_MAX;
extern "C" uint32_t gaokun_thermal_pressure_level(void) { return gMockMtpl; }

static bool gMockSmartValid = false;
static int gMockSmartComp = -32768;
static uint8_t gMockSmartMask = 0u;
extern "C" bool gaokun_nvme_smart_telemetry(
    int *compositeDeciC, int *sensor1DeciC, int *sensor2DeciC,
    uint8_t *tempValidMask, uint8_t *percentUsed, uint8_t *availSpare,
    uint8_t *criticalWarning) {
    if (compositeDeciC) *compositeDeciC = gMockSmartValid ? gMockSmartComp : -32768;
    if (sensor1DeciC) *sensor1DeciC = -32768;
    if (sensor2DeciC) *sensor2DeciC = -32768;
    if (tempValidMask) *tempValidMask = gMockSmartValid ? gMockSmartMask : 0u;
    if (percentUsed) *percentUsed = 0u;
    if (availSpare) *availSpare = 100u;
    if (criticalWarning) *criticalWarning = 0u;
    return gMockSmartValid;
}

static uint64_t gNowMs = 0ULL;
static bool gMockBatValid = false;
static uint64_t gMockBatUpdatedMs = 0ULL;
static unsigned gMockBatMv = 0u;
static int gMockBatMa = 0;
static bool gMockBatAc = false;
static bool gMockBatChg = false;
extern "C" bool gaokun_ec_battery_telemetry(
    int *tempDeciC, bool *tempValid, unsigned *voltageMv, int *currentMa,
    unsigned *percent, bool *acOnline, bool *charging) {
    if (!gaokun_ec::isBatteryTelemetryFresh(gMockBatValid, gMockBatUpdatedMs, gNowMs))
        return false;
    if (tempDeciC) *tempDeciC = 320;
    if (tempValid) *tempValid = true;
    if (voltageMv) *voltageMv = gMockBatMv;
    if (currentMa) *currentMa = gMockBatMa;
    if (percent) *percent = 80u;
    if (acOnline) *acOnline = gMockBatAc;
    if (charging) *charging = gMockBatChg;
    return true;
}

uint64_t mach_absolute_time(void) { return gNowMs * 1000000ULL; }
task_t current_task(void) { return reinterpret_cast<task_t>(0x1001); }
bool PE_parse_boot_argn(const char *, void *, int) { return false; }

static uint32_t gTsensRegs[0x4000 / 4] = {};
static unsigned gMapCalls = 0u;
static unsigned gMmioReads = 0u;

void *mock_perf_map(uint64_t pa, uint64_t len, unsigned opts) {
    ++gMapCalls;
    assert(pa == 0x0c250000ULL && len == 0x4000ULL && (opts & kIOMapReadOnly));
    return gTsensRegs;
}

extern "C" uint32_t mock_perf_rd32(volatile uint32_t *base, unsigned off) {
    assert(base == gTsensRegs && off < sizeof(gTsensRegs));
    ++gMmioReads;
    return base[off / 4u];
}

static void setGpuRegs(bool valid, int peakDeciC, int otherDeciC) {
    memset(gTsensRegs, 0, sizeof(gTsensRegs));
    if (!valid) return;
    for (unsigned bank = 0; bank < 2u; ++bank) {
        const unsigned baseOff = 0x1000u * (bank + 1u);
        for (unsigned id = 1u; id <= 4u; ++id) {
            const int v = (bank == 0u && id == 1u) ? peakDeciC : otherDeciC;
            const uint32_t raw12 = static_cast<uint32_t>(v) & 0xFFFu;
            gTsensRegs[(baseOff + 0xa0u + id * 4u) / 4u] = (1u << 21) | raw12;
        }
    }
}

static float decodeFltLe(const uint8_t b[4]) {
    float f = 0.0f;
    memcpy(&f, b, 4u);
    return f;
}

static uint8_t readSmcKey(IOUserClient *uc, uint32_t key, uint8_t outBytes[32]) {
    gaokun_smc::SmcParam80 in{}, out{};
    in.key = key;
    in.data8 = gaokun_smc::kCmdReadKey;
    IOExternalMethodArguments args{&in, sizeof(in), &out, sizeof(out)};
    assert(uc->externalMethod(2u, &args, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    memcpy(outBytes, out.bytes, 32u);
    return out.result;
}

int main() {
    IOService plat;
    IOService::gPlatPtr = &plat;
    gaokun_smc_start();
    IOService *smc = IOService::gRegisteredSmc;
    assert(smc != nullptr);

    IOUserClient *uc = nullptr;
    assert(smc->newUserClient(current_task(), nullptr, 0u, &uc) == kIOReturnSuccess && uc);

    // 1. Cold GPU cache: SMC read (TG0D) + hw.gaokun.telemetry MUST perform ZERO maps & ZERO MMIO!
    uint8_t bytes[32]{};
    char snap[512]{};
    assert(readSmcKey(uc, gaokun_smc::kKeyTG0D, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::fourcc('T','g','0','5'), bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::kKeyTH0x, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(gaokun_telemetry_read(snap, sizeof(snap)) > 0);
    assert(strstr(snap, "mtpl_ok=0 mtpl=-1 ") != nullptr);
    assert(strstr(snap, "gpu=-32768 ") != nullptr);
    assert(strstr(snap, "ssd=-32768 ") != nullptr);
    assert(gMapCalls == 0u && gMmioReads == 0u);

    // 1b. Real NVMe SMART telemetry surfaces on TH0x + hw.gaokun.telemetry ssd= with ZERO MMIO.
    gMockSmartValid = true;
    gMockSmartComp = 410;
    gMockSmartMask = 1u;
    assert(readSmcKey(uc, gaokun_smc::kKeyTH0x, bytes) == gaokun_smc::kSmcSuccess);
    assert(fabsf(decodeFltLe(bytes) - 41.0f) < 0.01f);
    assert(gaokun_telemetry_read(snap, sizeof(snap)) > 0);
    assert(strstr(snap, "ssd=410 ") != nullptr);
    assert(gMapCalls == 0u && gMmioReads == 0u);
    gMockSmartValid = false;
    assert(readSmcKey(uc, gaokun_smc::kKeyTH0x, bytes) == gaokun_smc::kSmcKeyNotFound);

    // 2. Valid GPU poll at t=0ms (zero-clock safe; 1 channel @ 58.0C, 7 @ 50.0C -> peak=580, avg=510).
    setGpuRegs(true, 580, 500);
    int pk = 0;
    assert(gaokun_gpuss_temperature(&pk) == 0xFFu && pk == 580);
    assert(gMapCalls == 1u && gMmioReads >= 16u);
    const unsigned readsAfterPoll = gMmioReads;

    // Warm cache: SMC + sysctl read cached GPU peak with ZERO additional MMIO!
    assert(readSmcKey(uc, gaokun_smc::kKeyTG0D, bytes) == gaokun_smc::kSmcSuccess);
    assert(fabsf(decodeFltLe(bytes) - 58.0f) < 0.01f);
    assert(readSmcKey(uc, gaokun_smc::fourcc('T','g','0','5'), bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::fourcc('T','g','0','D'), bytes) == gaokun_smc::kSmcKeyNotFound);
    gMockMtpl = 0u; // Nominal (valid 0!)
    assert(gaokun_telemetry_read(snap, sizeof(snap)) > 0);
    assert(strstr(snap, "mtpl_ok=1 mtpl=0 ") != nullptr);
    assert(strstr(snap, "gpu=580 ") != nullptr);
    assert(gMapCalls == 1u && gMmioReads == readsAfterPoll);

    // 3. Boundary freshness at t=10000ms (age == 10000ms: still fresh) vs t=10001ms (age > 10000ms: expired!).
    gNowMs = 10000ULL;
    assert(readSmcKey(uc, gaokun_smc::kKeyTG0D, bytes) == gaokun_smc::kSmcSuccess);
    gNowMs = 10001ULL;
    assert(readSmcKey(uc, gaokun_smc::kKeyTG0D, bytes) == gaokun_smc::kSmcKeyNotFound);
    gMockMtpl = 4u; // Critical
    assert(gaokun_telemetry_read(snap, sizeof(snap)) > 0);
    assert(strstr(snap, "mtpl_ok=1 mtpl=4 ") != nullptr);
    assert(strstr(snap, "gpu=-32768 ") != nullptr);
    assert(gMapCalls == 1u && gMmioReads == readsAfterPoll); // STILL zero MMIO!

    // 4. Fresh hot poll at t=12000ms followed by invalid poll (all 8 VALID=0 at t=12500ms)
    //    must immediately clear gpussMask so cached readers never see stale 105C!
    gNowMs = 12000ULL;
    setGpuRegs(true, 1050, 1050);
    assert(gaokun_gpuss_temperature(&pk) == 0xFFu && pk == 1050);
    assert(readSmcKey(uc, gaokun_smc::kKeyTG0D, bytes) == gaokun_smc::kSmcSuccess);
    assert(fabsf(decodeFltLe(bytes) - 105.0f) < 0.01f);

    gNowMs = 12500ULL;
    setGpuRegs(false, 0, 0);
    pk = 999;
    assert(gaokun_gpuss_temperature(&pk) == 0u && pk == 0);
    const unsigned readsAfterInvalid = gMmioReads;
    int cpk = 999, cavg = 999;
    assert(gaokun_gpuss_temperature_cached(&cpk, &cavg) == 0u && cpk == 0 && cavg == 0);
    assert(readSmcKey(uc, gaokun_smc::kKeyTG0D, bytes) == gaokun_smc::kSmcKeyNotFound);
    gMockMtpl = UINT32_MAX;
    assert(gaokun_telemetry_read(snap, sizeof(snap)) > 0);
    assert(strstr(snap, "mtpl_ok=0 mtpl=-1 ") != nullptr);
    assert(strstr(snap, "gpu=-32768 ") != nullptr);
    assert(gMmioReads == readsAfterInvalid);

    // 5. Null peak pointer safe on gaokun_gpuss_temperature(nullptr).
    setGpuRegs(true, 620, 620);
    assert(gaokun_gpuss_temperature(nullptr) == 0xFFu);
    assert(gaokun_gpuss_temperature_cached(&cpk, &cavg) == 0xFFu && cpk == 620 && cavg == 620);

    // 6. Real AppleSMC IOUserClient PSTR (discharge-only) & IBAC (signed Amps) end-to-end.
    assert(readSmcKey(uc, gaokun_smc::kKeyPSTR, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::kKeyIBAC, bytes) == gaokun_smc::kSmcKeyNotFound);
    // Pure battery discharge -> PSTR = |V*I| W, IBAC = negative A.
    gMockBatValid = true;
    gMockBatUpdatedMs = gNowMs;
    gMockBatMv = 8200u;
    gMockBatMa = -1500;
    gMockBatAc = false;
    gMockBatChg = false;
    assert(readSmcKey(uc, gaokun_smc::kKeyPSTR, bytes) == gaokun_smc::kSmcSuccess);
    assert(fabsf(decodeFltLe(bytes) - 12.3f) < 0.01f);
    assert(readSmcKey(uc, gaokun_smc::kKeyIBAC, bytes) == gaokun_smc::kSmcSuccess);
    assert(fabsf(decodeFltLe(bytes) - (-1.5f)) < 0.01f);
    // Plugged into AC charging -> PSTR strictly 0x84, IBAC = positive A, PPBR still valid.
    gMockBatAc = true;
    gMockBatChg = true;
    gMockBatMa = 1000;
    assert(readSmcKey(uc, gaokun_smc::kKeyPSTR, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::kKeyIBAC, bytes) == gaokun_smc::kSmcSuccess);
    assert(fabsf(decodeFltLe(bytes) - 1.0f) < 0.01f);
    assert(readSmcKey(uc, gaokun_smc::kKeyPPBR, bytes) == gaokun_smc::kSmcSuccess);
    assert(fabsf(decodeFltLe(bytes) - 8.2f) < 0.01f);
    // Plugged into AC at 100% idle (ma == 0) -> PSTR strictly 0x84, IBAC = 0.0 A.
    gMockBatChg = false;
    gMockBatMa = 0;
    assert(readSmcKey(uc, gaokun_smc::kKeyPSTR, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::kKeyIBAC, bytes) == gaokun_smc::kSmcSuccess);
    assert(fabsf(decodeFltLe(bytes) - 0.0f) < 0.001f);

    // 7. EC battery producer-stall TTL expiry (30 s): valid at +30000 ms, 0x84 at +30001 ms!
    gMockBatAc = false;
    gMockBatMa = -1500;
    gMockBatUpdatedMs = gNowMs;
    gNowMs = gMockBatUpdatedMs + gaokun_ec::kBatteryTelemetryMaxAgeMs;
    assert(readSmcKey(uc, gaokun_smc::kKeyTB1T, bytes) == gaokun_smc::kSmcSuccess);
    assert(readSmcKey(uc, gaokun_smc::kKeyVB0R, bytes) == gaokun_smc::kSmcSuccess);
    assert(readSmcKey(uc, gaokun_smc::kKeyPSTR, bytes) == gaokun_smc::kSmcSuccess);
    gNowMs = gMockBatUpdatedMs + gaokun_ec::kBatteryTelemetryMaxAgeMs + 1ULL;
    assert(readSmcKey(uc, gaokun_smc::kKeyTB1T, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::kKeyVB0R, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::kKeyIBAC, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::kKeyPSTR, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(readSmcKey(uc, gaokun_smc::kKeyPPBR, bytes) == gaokun_smc::kSmcKeyNotFound);
    assert(gaokun_telemetry_read(snap, sizeof(snap)) > 0);
    assert(strstr(snap, "bat=0 ") != nullptr);
    assert(strstr(snap, "smc=31/0") != nullptr);

    uc->release();
    smc->release();
    puts("PASS real GaokunPerf + GaokunAppleSmc zero-MMIO, invalid-clear, >10s expiry & mtpl_ok suite");
    return 0;
}
""")
            exe = work / "test_smc_perf"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-DGK3_MAIN=1",
                "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "board/gaokun3/native",
                work / "GaokunPerfTest.cpp", work / "GaokunAppleSmcTest.cpp",
                harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
