# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Integration and ASan/UBSan tests for Power P0-A (wakeups, EPSS quiet floor, NVMe idle)."""
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
NATIVE = ROOT / "board/gaokun3/native"
sys.path.insert(0, str(ROOT / "tools/_lib"))


class TestPowerP0PackagingAndSafety(unittest.TestCase):
    def test_zero_daily_bootargs_growth(self):
        """Daily profile (GaokunProfile.def) and default D39 menu MUST NOT add gk-pm-off (0 B growth)."""
        profile = (NATIVE / "GaokunProfile.def").read_text()
        self.assertNotIn("gk-pm-off", profile)
        import device_package as dp
        self.assertNotIn("gk-pm-off", dp.PROFILE)

    def test_pm_mask_roundtrip(self):
        import device_package as dp
        import tomllib

        for mask in range(64):
            for value in (str(mask), hex(mask)):
                with self.subTest(value=value):
                    token = f"gk-pm-off={value}"
                    menu = tomllib.loads(dp.menu(single=True, flags=token).decode())
                    args = menu["entry"][0]["args"].split()
                    self.assertEqual([x for x in args if x.startswith("gk-pm-off=")], [token])
        # XNU getval interprets 010/063 as octal and 08 as a string.
        for value in ("00", "010", "063", "08", "00063", "0x40", "64"):
            with self.subTest(value=value), self.assertRaises(ValueError):
                dp.menu(single=True, flags=f"gk-pm-off={value}")

    def test_emergency_bootarg_validation(self):
        import device_package as dp
        self.assertEqual(dp.PM_OFF, "gk-pm-off")
        self.assertIn(dp.PM_OFF, dp.EXPERIMENTS)
        self.assertEqual(dp.options("gk-pm-off=0x3f")["gk-pm-off"], "0x3f")
        self.assertEqual(dp.options("gk-pm-off=0x10")["gk-pm-off"], "0x10")
        self.assertEqual(dp.options("gk-pm-off=63")["gk-pm-off"], "63")
        self.assertEqual(dp.options("gk-pm-off=0")["gk-pm-off"], "0")
        with self.assertRaises(ValueError):
            dp.options("gk-pm-off=0x40")
        with self.assertRaises(ValueError):
            dp.options("gk-pm-off=64")

    def test_hard_safety_boundaries(self):
        cover = (NATIVE / "GaokunCover.cpp").read_text()
        # NEVER mask HCSPARAMS1 MaxIntrs=1 (AppleUSBXHCI requires >= 3).
        self.assertNotIn("0x06000140", cover)
        self.assertIn("kPmUsbEmptyGate", cover)
        self.assertIn("kPmUsbIdleBackoff", cover)
        self.assertIn("kPmUsbNoBlindU3", cover)
        # Keep synchronous doorbell U3 resume intact.
        self.assertIn("resumeUsb2PortsIfU3(false)", cover)
        self.assertIn("nubRef->noteDoorbell()", cover)
        # Fix #783-1: handle() must unconditionally call noteWake(false) (no wakeArmed pre-gate)
        # to close the Dekker lost-wakeup race, and scanSecondaries() must reset idlePolls on replug.
        handle_body = cover[cover.index("static void handle(void *p)"):cover.index("void noteWake(bool fromDoorbell)")]
        self.assertIn("self->noteWake(false);", handle_body)
        self.assertNotIn("self->wakeArmed", handle_body)
        self.assertIn("bool wasEmpty=false;", cover)
        # Fix #783-2: gActiveCoverNubs[nubIdx] must only be published AFTER kernel_thread_start succeeds.
        prep_body = cover[cover.index("bool prepare()"):cover.index("void quiesce()")]
        self.assertLess(prep_body.index("kernel_thread_start(scanSecondaries"), prep_body.index("gActiveCoverNubs[nubIdx]"))

        power_cpp = (NATIVE / "GaokunPower.cpp").read_text()
        install_body = power_cpp[power_cpp.index("gaokun_power_install(void)"):]
        self.assertIn("ensurePmP0Init();", install_body)

        perf_cpp = (NATIVE / "GaokunPerf.cpp").read_text()
        self.assertIn("void restoreAll()", perf_cpp)
        self.assertIn("if (curL3>=l3.count || l3.original[0]>curL3)", perf_cpp)

        sysctl = (NATIVE / "GaokunBacklightSysctl.c").read_text()
        self.assertIn("gaokun_pm_mask", sysctl)
        self.assertIn("gaokun_pm_usb_ms", sysctl)
        self.assertIn("gaokun_pm_info", sysctl)

        nvme = (NATIVE / "GaokunNvme.cpp").read_text()
        self.assertIn("gaokun_log_panic(", nvme)
        self.assertIn("gaokun_log_transition(", nvme)
        self.assertIn("nvmeHudIntervalMs(", nvme)
        self.assertIn("nvmeSmartIntervalUs(", nvme)
        self.assertIn("nvmeSmartStaleUs(", nvme)

    def test_epss_power_p0_live_toggle_and_l3_unlock_asan(self):
        """Compile real GaokunPerf.cpp + GaokunPower.cpp under ASan/UBSan and verify:
        1. Default P0-A4 (mask=0x3f) unlocks Gear 0 (300/825.6 MHz) and drops L3 vote
           from UEFI boot original[0]=5 (1689.6 MHz) down to slot 0 (300 MHz).
        2. Ordering invariant: L3 ALWAYS raises before CPU up and lowers only after CPU down.
        3. Live gaokun_pm_p0_set_mask(0) wakes EPSS and restores legacy L3>=original[0] floor.
        4. Live gaokun_pm_p0_set_mask(0x3f) re-drops L3 to slot 0 (300 MHz).
        5. gaokun_pm_p0_info_read() returns valid NUL-terminated snapshot text.
        """
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            for d in ("IOKit", "kern", "mach", "pexpert", "sys", "libkern/c++"):
                (work / d).mkdir(parents=True, exist_ok=True)
            (work / "IOKit/IOLib.h").write_text(
                "#pragma once\n#include <stdint.h>\n"
                "void IOLog(const char *, ...);\nvoid IOSleep(unsigned);\n"
            )
            (work / "IOKit/IOMemoryDescriptor.h").write_text(
                "#pragma once\n#include <stdint.h>\n"
                "constexpr unsigned kIOMapAnywhere = 1, kIOMapInhibitCache = 2, "
                "kIOMapReadOnly = 4, kIOMapCacheMask = 2;\n"
                "struct IOMemoryMap { uint64_t pa, len; unsigned opts; void *va;\n"
                "  uint64_t getPhysicalAddress() const { return pa; }\n"
                "  uint64_t getLength() const { return len; }\n"
                "  unsigned getMapOptions() const { return opts; }\n"
                "  uintptr_t getVirtualAddress() const { return (uintptr_t)va; }\n"
                "  void release() { delete this; } };\n"
            )
            (work / "IOKit/IODeviceMemory.h").write_text(
                "#pragma once\n#include <IOKit/IOMemoryDescriptor.h>\n"
                "struct IODeviceMemory { uint64_t pa, len;\n"
                "  static IODeviceMemory *withRange(uint64_t p, uint64_t l) { return new IODeviceMemory{p,l}; }\n"
                "  IOMemoryMap *map(unsigned opts);\n"
                "  void release() { delete this; } };\n"
            )
            (work / "libkern/c++/OSString.h").write_text(
                "#pragma once\n#include <string>\n"
                "struct OSString { std::string s;\n"
                "  static OSString *withCString(const char *p) { return new OSString{p}; }\n"
                "  void release() { delete this; } };\n"
            )
            (work / "libkern/c++/OSData.h").write_text(
                "#pragma once\n#include <stdint.h>\n"
                "struct OSData { unsigned getLength() const { return 0; } const void *getBytesNoCopy() const { return nullptr; } void release() {} };\n"
            )
            (work / "IOKit/IODeviceTreeSupport.h").write_text(
                "#pragma once\n#include <libkern/c++/OSData.h>\n"
                "#define OSDynamicCast(T, x) ((T *)(x))\n"
                "#define OSSafeReleaseNULL(x) do { if (x) (x)->release(); (x) = nullptr; } while (0)\n"
                "static int gIODTPlane = 0;\n"
                "struct IORegistryEntry {\n"
                "  static IORegistryEntry *fromPath(const char *, int) { return nullptr; }\n"
                "  void *getProperty(const char *) { return nullptr; }\n"
                "  void release() {}\n"
                "};\n"
            )
            (work / "IOKit/IOPlatformExpert.h").write_text(
                "#pragma once\n#include <libkern/c++/OSString.h>\n#include <string>\n"
                "constexpr unsigned kPEHaltCPU = 0, kPEUPSDelayHaltCPU = 1, kPERestartCPU = 2;\n"
                "extern int (*PE_halt_restart)(unsigned);\n"
                "struct IOService { std::string lastProp;\n"
                "  void setProperty(const char *k, OSString *v) { if (!strcmp(k, \"GaokunEpss\")) lastProp = v->s; }\n"
                "  static IOService gPlat;\n"
                "  static IOService *getPlatform() { return &gPlat; } };\n"
            )
            (work / "kern/clock.h").write_text("#pragma once\nconstexpr unsigned kMillisecondScale = 1000000u;\n")
            (work / "kern/thread.h").write_text(
                "#pragma once\n#include <stdint.h>\n"
                "typedef void *thread_t; typedef void *event_t; typedef int wait_result_t;\n"
                "typedef void (*thread_continue_t)(void *, wait_result_t);\n"
                "typedef int kern_return_t;\n"
                "constexpr kern_return_t KERN_SUCCESS = 0;\n"
                "constexpr int THREAD_UNINT = 0, THREAD_WAITING = 1, THREAD_AWAKENED = 0, THREAD_TIMED_OUT = 2;\n"
                "#define THREAD_CONTINUE_NULL ((thread_continue_t)0)\n"
                "thread_t current_thread(void);\n"
                "void thread_set_thread_name(thread_t, const char *);\n"
                "void thread_terminate(thread_t);\n"
                "void thread_deallocate(thread_t);\n"
                "kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);\n"
                "wait_result_t assert_wait_timeout(event_t, int, uint32_t, uint32_t);\n"
                "void clear_wait(thread_t, wait_result_t);\n"
                "void thread_wakeup(event_t);\n"
                "wait_result_t thread_block(thread_continue_t);\n"
            )
            (work / "mach/host_info.h").write_text(
                "#pragma once\n#include <stdint.h>\n"
                "typedef void *host_t; typedef int host_flavor_t; typedef int *host_info_t;\n"
                "typedef unsigned mach_msg_type_number_t;\n"
                "constexpr int HOST_CPU_LOAD_INFO = 3, HOST_CPU_LOAD_INFO_COUNT = 4;\n"
                "constexpr int CPU_STATE_USER = 0, CPU_STATE_SYSTEM = 1, CPU_STATE_IDLE = 2, CPU_STATE_NICE = 3;\n"
                "struct host_cpu_load_info_data_t { uint32_t cpu_ticks[4]; };\n"
            )
            (work / "mach/mach_time.h").write_text(
                "#pragma once\n#include <stdint.h>\n"
                "uint64_t mach_absolute_time(void);\n"
                "void absolutetime_to_nanoseconds(uint64_t, uint64_t *);\n"
            )
            (work / "pexpert/pexpert.h").write_text(
                "#pragma once\n#include <stdint.h>\n"
                "extern \"C\" bool PE_parse_boot_argn(const char *, void *, int);\n"
            )
            (work / "sys/systm.h").write_text("#pragma once\n#include <cstdio>\n#include <cstring>\n")
            (work / "BootPower.h").write_text(
                "#pragma once\n#include <stdint.h>\n"
                "constexpr uint32_t BootPowerOff = 1, BootPowerReset = 2;\n"
                "inline int boot_power_dispatch(unsigned, bool, bool, int (*)(uint32_t)) { return 0; }\n"
            )

            perf_src = (NATIVE / "GaokunPerf.cpp").read_text()
            perf_src = perf_src.replace('__asm__ volatile("dsb ld" ::: "memory");', "")
            perf_src = perf_src.replace('__asm__ volatile("dsb sy" ::: "memory");', "")
            perf_src = perf_src.replace("host_statistics(", "mock_host_statistics(")
            perf_src = (
                '#include <stdint.h>\n'
                'extern "C" uint32_t mockEpssRead(const volatile uint32_t *, unsigned);\n'
                'extern "C" bool mockEpssVote(volatile uint32_t *, unsigned, unsigned);\n'
            ) + perf_src
            perf_src = perf_src.replace(
                "uint32_t read(unsigned off) const {\n"
                "        uint32_t value=base[off/4];\n"
                "        \n"
                "        return value;\n"
                "    }\n"
                "    bool vote(unsigned off,unsigned index) const {\n"
                "        if (read(off)==index) return true;\n"
                "        base[off/4]=index;\n"
                "        \n"
                "        return read(off)==index;\n"
                "    }",
                "uint32_t read(unsigned off) const {\n"
                "        return ::mockEpssRead(base, off);\n"
                "    }\n"
                "    bool vote(unsigned off,unsigned index) const {\n"
                "        return ::mockEpssVote(base, off, index);\n"
                "    }"
            )
            (work / "GaokunPerfTest.cpp").write_text(perf_src)

            power_src = (NATIVE / "GaokunPower.cpp").read_text()
            power_src = power_src.replace('__asm__ volatile("yield" ::: "memory");', "")
            # Replace PSCI smc inline asm on host build (not called in this test).
            power_src = power_src.replace(
                'register uint64_t x0 __asm__("x0")=function;\n'
                '    register uint64_t x1 __asm__("x1")=argument;\n'
                '    register uint64_t x2 __asm__("x2")=0, x3 __asm__("x3")=0;\n'
                '    __asm__ volatile("dsb sy\\n\\tsmc #0" : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3)\n'
                '        :: "cc","memory","x4","x5","x6","x7","x8","x9","x10","x11","x12",\n'
                '           "x13","x14","x15","x16","x17");\n'
                '    return static_cast<int32_t>(x0);',
                '(void)function; (void)argument; return -1;'
            )
            (work / "GaokunPowerTest.cpp").write_text(power_src)

            (work / "harness.cpp").write_text(r"""
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <mach/host_info.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include "GaokunPowerPolicy.h"
#include "GaokunTouchStats.h"
#include <cassert>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

IOService IOService::gPlat{};
GaokunTouchStats gTouch{};
int (*PE_halt_restart)(unsigned) = nullptr;
extern "C" {
volatile uint32_t native_legacy_swap_accepted_count = 0;
volatile uint32_t gk_ws_jit_seen = 0;
void gaokun_perf_start(void);
bool gaokun_perf_power_telemetry(uint32_t *, uint32_t *, uint32_t *, uint32_t *, uint32_t *);
}

struct StopWorker {};
static uint32_t gEpssRegs[0x4000 / 4]{};
static uint32_t gTsensRegs[0x200 / 4]{};
static bool gInjectFailOnBigVote = false;
static bool gRecordingRestoreOrder = false;
struct VoteEvent { unsigned dom; unsigned val; };
static std::vector<VoteEvent> gRestoreEvents;

extern "C" uint32_t mockEpssRead(const volatile uint32_t *base, unsigned off) {
    return base[off / 4];
}
extern "C" bool mockEpssVote(volatile uint32_t *base, unsigned off, unsigned index) {
    if (base == gEpssRegs) {
        if (gInjectFailOnBigVote && off >= 0x2320u && off < 0x2330u) {
            // Simulate readback failure on Big cluster vote while L3 is still at slot 0 (< original[0]=5)!
            gInjectFailOnBigVote = false;
            gRecordingRestoreOrder = true;
            gRestoreEvents.clear();
            return false;
        }
        if (gRecordingRestoreOrder) {
            const unsigned dom = off >> 12;
            gRestoreEvents.push_back({dom, index});
        }
    }
    if (base[off / 4] == index) return true;
    base[off / 4] = index;
    return base[off / 4] == index;
}
static uint64_t gNowNs = 1000000000ULL;
static uint32_t gCpuUser = 10, gCpuIdle = 1000;
static thread_continue_t gWorkerFn = nullptr;
static void *gWorkerArg = nullptr;
static unsigned gStep = 0, gWakeups = 0;
static bool gWaitArmed = false, gWoken = false;
static uint32_t gLastSleepMs = 0;

void IOLog(const char *, ...) {}
thread_t current_thread(void) { return (thread_t)1; }
void thread_set_thread_name(thread_t, const char *) {}
void thread_terminate(thread_t) { throw StopWorker{}; }
void thread_deallocate(thread_t) {}
uint64_t mach_absolute_time(void) { return gNowNs; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
host_t host_self(void) { return (host_t)1; }

IOMemoryMap *IODeviceMemory::map(unsigned opts) {
    if (pa == 0x18590000ULL) return new IOMemoryMap{pa, len, opts, gEpssRegs};
    if (pa == 0x0c263000ULL) return new IOMemoryMap{pa, len, opts, gTsensRegs};
    return nullptr;
}

extern "C" bool PE_parse_boot_argn(const char *k, void *v, int len) {
    if (!strcmp(k, "gkfq") && len == 4) { *(uint32_t *)v = 1u; return true; }
    if (!strcmp(k, "gkfq-split") && len == 4) { *(uint32_t *)v = 0u; return true; }
    return false;
}

kern_return_t kernel_thread_start(thread_continue_t fn, void *arg, thread_t *out) {
    gWorkerFn = fn; gWorkerArg = arg; if (out) *out = (thread_t)2; return KERN_SUCCESS;
}

static void syncObs() {
    static constexpr uint32_t kE[] = {0u, 32u, 42u, 58u, 76u, 87u, 110u, 125u};
    static constexpr uint32_t kP[] = {43u, 49u, 67u, 81u, 91u, 125u, 140u};
    const uint32_t li = gEpssRegs[(0x1000u + 0x320u) / 4u];
    const uint32_t bi = gEpssRegs[(0x2000u + 0x320u) / 4u];
    gEpssRegs[(0x1000u + 0x20u) / 4u] = li < 8u ? kE[li] : 0u;
    gEpssRegs[(0x2000u + 0x20u) / 4u] = bi < 7u ? kP[bi] : 43u;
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

static void stepHook(bool viaWait, uint32_t sleepMs) {
    ++gStep;
    gLastSleepMs = sleepMs;
    uint32_t ek = 0, pk = 0, l3k = 0, eb = 0, pb = 0;
    const bool ok = gaokun_perf_power_telemetry(&ek, &pk, &l3k, &eb, &pb);
    if (gStep == 1) {
        gNowNs += 5000ULL * 1000000ULL;
        gCpuUser += 2; gCpuIdle += 98;
        return;
    }
    if (gStep <= 4) {
        // Decay G4 -> G3 -> G2 -> G1 -> G0
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 2; gCpuIdle += 98;
        return;
    }
    if (gStep == 5) {
        // Reached Gear 0 with P0-A4 ON!
        // Verify L3 vote dropped from UEFI original[0]=5 (1689.6 MHz) -> slot 0 (300 MHz)!
        assert(viaWait);
        assert(sleepMs == 100u);
        assert(ok);
        assert(gEpssRegs[0x90 / 4] == 0u);
        assert(l3k == 300000u);
        assert(gEpssRegs[(0x1000 + 0x320) / 4] == 0u); // 300 MHz Little
        assert(gEpssRegs[(0x2000 + 0x320) / 4] == 0u); // 825.6 MHz Big
        // Now live-toggle P0-A OFF via gaokun_pm_p0_set_mask(0) mid-sleep!
        const unsigned w0 = gWakeups;
        assert(gaokun_pm_p0_set_mask(0u) == 0);
        assert(gWakeups == w0 + 1u); // Immediate wakeup!
        gNowNs += 5ULL * 1000000ULL;
        gCpuUser += 2; gCpuIdle += 98;
        return;
    }
    if (gStep == 6) {
        // Immediately switched to legacy Gear 0 + UEFI L3 floor (slot 5 = 1689.6 MHz) + 50 ms poll!
        assert(viaWait);
        assert(sleepMs == 50u);
        assert(gEpssRegs[0x90 / 4] == 5u);
        assert(l3k == 1689600u);
        assert(gEpssRegs[(0x1000 + 0x320) / 4] == 2u); // 806.4 MHz Little
        assert(gEpssRegs[(0x2000 + 0x320) / 4] == 1u); // 940.8 MHz Big
        // Re-enable P0-A4 live!
        const unsigned w0 = gWakeups;
        assert(gaokun_pm_p0_set_mask(gaokun::power_p0::kPmAllP0) == 0);
        assert(gWakeups == w0 + 1u);
        gNowNs += 5ULL * 1000000ULL;
        gCpuUser += 2; gCpuIdle += 98;
        return;
    }
    if (gStep == 7) {
        // Back to unlocked Gear 0 + L3 slot 0 (300 MHz) + 100 ms poll!
        assert(viaWait);
        assert(sleepMs == 100u);
        assert(gEpssRegs[0x90 / 4] == 0u);
        assert(l3k == 300000u);
        // Now test Fix #783-3: trigger a vote readback failure while L3 is at slot 0 (< original[0]=5)
        // by toggling mask OFF (raises L3/CPU) -> fail Big vote -> wait, first fail while L3 is STILL 0:
        // keep P0-A4 ON, raise CPU busy to jump Gear 0 -> Gear 1 (L3 0->2? No, L3 raises first in apply!).
        // Better: trigger Gear 0 -> Gear 1 with a Big vote failure when L3 was ALREADY lowered or at 0 ->
        // even cleaner: fail Big vote when L3 is at slot 2 (< original[0]=5)!
        // At Gear 1 (quietLadder), L3=2 (960 MHz < original[0]=5 1689.6 MHz)!
        // Inject Big vote failure on Gear 0 -> Gear 1 transition: apply() raises L3 0->2, sets Little,
        // FAILS Big vote -> restoreAll() MUST restore L3 (2 -> 5) BEFORE restoring Little/Big (to 5)!
        gInjectFailOnBigVote = true;
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 28; gCpuIdle += 72; // EWMA (20+280)/2=150 permille -> Gear 3 (quietLadder L3=4 < 5) -> fails Big vote!
        return;
    }
    assert(false);
}

void IOSleep(unsigned ms) { stepHook(false, ms); }
wait_result_t assert_wait_timeout(event_t, int, uint32_t ms, uint32_t) {
    gLastSleepMs = ms;
    gWaitArmed = true; gWoken = false; return THREAD_WAITING;
}
void clear_wait(thread_t, wait_result_t) { gWaitArmed = false; }
void thread_wakeup(event_t) { ++gWakeups; if (gWaitArmed) gWoken = true; }
wait_result_t thread_block(thread_continue_t) {
    stepHook(true, gLastSleepMs);
    const bool w = gWoken; gWaitArmed = false; gWoken = false;
    return w ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}

int main() {
    auto setup = [](uint32_t base, const uint32_t *rows, unsigned n, bool perCore, uint32_t orig) {
        gEpssRegs[(base + 0x00) / 4] = 1u;
        gEpssRegs[(base + 0xb0) / 4] = perCore ? 1u : 0u;
        for (unsigned i = 0; i < n; ++i) gEpssRegs[(base + 0x100 + 4 * i) / 4] = rows[i];
        gEpssRegs[(base + 0x100 + 4 * n) / 4] = rows[n - 1];
        if (perCore) for (unsigned l = 0; l < 4; ++l) gEpssRegs[(base + 0x320 + 4 * l) / 4] = orig;
        else gEpssRegs[(base + 0x90) / 4] = orig;
    };
    const uint32_t l3R[] = {0u, (1u<<30)|34u, (1u<<30)|50u, (1u<<30)|66u, (1u<<30)|78u, (1u<<30)|88u};
    const uint32_t eR[]  = {(4u<<16)|0u, (1u<<30)|(4u<<16)|32u, (1u<<30)|(4u<<16)|42u,
                            (1u<<30)|(4u<<16)|58u, (1u<<30)|(4u<<16)|76u, (1u<<30)|(4u<<16)|87u,
                            (1u<<30)|(4u<<16)|110u, (1u<<30)|(4u<<16)|125u};
    const uint32_t pR[]  = {(1u<<30)|(4u<<16)|43u, (1u<<30)|(4u<<16)|49u, (1u<<30)|(4u<<16)|67u,
                            (1u<<30)|(4u<<16)|81u, (1u<<30)|(4u<<16)|91u, (1u<<30)|(4u<<16)|125u,
                            (1u<<30)|(4u<<16)|140u, (1u<<30)|(1u<<16)|156u};
    setup(0x0000, l3R, 6, false, 5u); // UEFI L3 = 1689.6 MHz
    setup(0x1000, eR, 8, true, 5u);
    setup(0x2000, pR, 8, true, 5u);
    for (unsigned id = 0; id < 16; ++id) gTsensRegs[(0xA0 + 4 * id) / 4] = (1u << 21) | 400u;

    assert(gaokun_pm_p0_mask() == 0x3Fu);
    assert(gaokun_pm_p0_set_mask(0x40u) == EINVAL);
    assert(gaokun_pm_p0_set_usb_idle_ms(1u) == EINVAL);
    assert(gaokun_pm_p0_set_usb_idle_ms(51u) == EINVAL);
    assert(gaokun_pm_p0_set_usb_idle_ms(12u) == 0);
    assert(gaokun_pm_p0_usb_idle_ms() == 12u);
    char info[256]{};
    int n = gaokun_pm_p0_info_read(info, sizeof(info));
    assert(n > 0 && static_cast<size_t>(n) == strlen(info) + 1u);
    assert(strstr(info, "mask=0x3f") && strstr(info, "usb_idle=1(12ms)") &&
           strstr(info, "wifi_fb=2000ms") && strstr(info, "epss_q=1") &&
           strstr(info, "nvme_hud=60s") && strstr(info, "nvme_smart=60s"));

    gaokun_perf_start();
    assert(gWorkerFn != nullptr);
    try { gWorkerFn(gWorkerArg, 0); } catch (const StopWorker &) {}
    assert(gStep == 7u);
    // Verify Fix #783-3: on apply() readback failure while L3 < original[0],
    // restoreAll() MUST raise L3 (dom 0 -> slot 5) STRICTLY BEFORE raising Little (dom 1) / Big (dom 2)!
    assert(gRecordingRestoreOrder && gRestoreEvents.size() >= 3u);
    assert(gRestoreEvents[0].dom == 0u && gRestoreEvents[0].val == 5u);
    assert(gRestoreEvents[1].dom == 1u && gRestoreEvents[1].val == 5u);
    assert(gEpssRegs[0x90 / 4] == 5u);
    assert(gEpssRegs[(0x1000 + 0x320) / 4] == 5u);
    assert(gEpssRegs[(0x2000 + 0x320) / 4] == 5u);
    puts("PASS GaokunPerf + GaokunPower P0-A live toggle, L3 floor unlock & safe rollback order (ASan/UBSan)");
    return 0;
}
""")
            exe = work / "test_power_p0"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", str(work), "-I", str(NATIVE),
                str(work / "GaokunPerfTest.cpp"),
                str(work / "GaokunPowerTest.cpp"),
                str(work / "harness.cpp"),
                "-o", str(exe),
            ], check=True)
            res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
            self.assertIn("PASS GaokunPerf + GaokunPower P0-A live toggle", res.stdout)


if __name__ == "__main__":
    unittest.main()
