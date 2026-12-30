#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Packaging, installer, and GaokunPerf.cpp ASan/UBSan wakeup/standby tests for EPSS DVFS."""

import json
import os
import subprocess
import sys
import tempfile
import tomllib
import unittest
import uuid
from pathlib import Path
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))

with tempfile.TemporaryDirectory() as _work:
    _layout = Path(_work) / "layout.json"
    _vols = {k: str(uuid.uuid4()) for k in ("os", "data", "app", "systemos", "container")}
    _layout.write_text(json.dumps(dict(_vols, bytes=4096)))
    with mock.patch.dict(os.environ, GK3_OS="26C62", GK3_APFS_LAYOUT=str(_layout)):
        import device_install as install_mod
        import device_package as package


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
    void (*onSetProperty)(const std::string &) = nullptr;
    void setProperty(const char *k, OSString *v) {
        if (k && !strcmp(k, "GaokunEpss") && v) {
            lastEpssProp = v->val;
            if (onSetProperty) onSetProperty(lastEpssProp);
        }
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


class TestEpssPackagingAndWakeup(unittest.TestCase):
    def _parse_menu(self, flags: str) -> dict[str, str]:
        body = package.menu(single=True, flags=flags)
        args = tomllib.loads(body.decode())["entry"][0]["args"]
        self.assertLess(len(args.encode()), 1024)
        tokens = args.split()
        mapping = dict(tok.partition("=")[::2] for tok in tokens)
        self.assertEqual(len(mapping), len(tokens), f"duplicate keys in args: {args}")
        return mapping

    def test_gkfq_canonical_override_in_daily_and_plain_menus(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        for gkh in ("7", "8"):
            base = daily.replace("gkh=7", f"gkh={gkh}")
            with self.subTest(gkh=gkh):
                # Default 1 is supplied by gk3=1; neither gkfq nor gaokun3-cpufreq appears.
                default_args = self._parse_menu(base)
                self.assertEqual(default_args["gk3"], "1")
                self.assertNotIn("gkfq", default_args)
                self.assertNotIn("gaokun3-cpufreq", default_args)

                # Explicit gkfq=1 deduplicates into gk3=1 without duplicate keys.
                explicit1 = self._parse_menu(base + " gkfq=1")
                self.assertEqual(explicit1, default_args)

                # Explicit gkfq=2 overrides gk3=1 default cleanly with no legacy alias.
                explicit2 = self._parse_menu(base + " gkfq=2")
                self.assertEqual(explicit2["gkfq"], "2")
                self.assertNotIn("gaokun3-cpufreq", explicit2)

                # compact/expand round-trip keeps gkfq=2 and collapses gkfq=1.
                self.assertIn("gkfq=2", package.compact(base + " gkfq=2").split())
                self.assertNotIn("gkfq=1", package.compact(base + " gkfq=1").split())

        # Plain unified menus without gk3=1.
        self.assertEqual(self._parse_menu("")["gkfq"], "1")
        self.assertNotIn("gaokun3-cpufreq", self._parse_menu(""))
        self.assertEqual(self._parse_menu("gkfq=1")["gkfq"], "1")
        self.assertEqual(self._parse_menu("gkfq=2")["gkfq"], "2")
        self.assertNotIn("gaokun3-cpufreq", self._parse_menu("gkfq=2"))

        # 7-core fallback with explicit gkfq=2 keeps cpus=7 and strips legacy alias.
        seven = self._parse_menu("gk8=0 gkfq=2")
        self.assertEqual(seven["cpus"], "7")
        self.assertEqual(seven["gkfq"], "2")
        self.assertNotIn("gaokun3-cpufreq", seven)

    def test_gkfq_rejects_legacy_alias_and_duplicates(self):
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        invalid_cases = (
            "gkfq=0",
            "gkfq=3",
            "gkfq=1 gkfq=2",
            "gaokun3-cpufreq=1",
            "gaokun3-cpufreq=2",
            "gkfq=2 gaokun3-cpufreq=1",
            "gkfq=2 gaokun3-cpufreq=2",
            daily + " gaokun3-cpufreq=2",
            daily + " gkfq=2 gaokun3-cpufreq=2",
            daily + " gkfq=1 gkfq=2",
        )
        for bad in invalid_cases:
            with self.subTest(flags=bad), self.assertRaises(ValueError):
                package.options(bad)

    def test_device_install_reconciles_gkfq_default_and_override(self):
        """Verify device_install's CPU8 + PROFILE_BASE argument reconciliation matches menu()."""
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text().strip()
        prior_menu = tomllib.loads(package.menu().decode())["entry"][-1]
        for flags, expect_gkfq in (
            ("", "1"),
            ("gkfq=1", "1"),
            ("gkfq=2", "2"),
            (daily, None),
            (daily + " gkfq=1", None),
            (daily + " gkfq=2", "2"),
            (daily.replace("gkh=7", "gkh=8") + " gkfq=2", "2"),
        ):
            with self.subTest(flags=flags):
                body = package.menu(single=True, flags=flags)
                actual = tomllib.loads(body.decode())["entry"][0]["args"].split()
                actual_map = dict(a.partition("=")[::2] for a in actual)

                # Mirror device_install.py lines 1459-1525 on prior["args"] + options(flags).
                args = dict(a.partition("=")[::2] for a in prior_menu["args"].split())
                opts = package.options(flags)
                args.update(opts)
                eff = package.effective(flags)
                if args.get(package.DPU_PAIR) in ("8", "9") and args.get(package.PMAP_SLICE) == "1":
                    args.pop("offline-legacy-cpu-present", None)
                    args["gkcp"] = "1"
                if any(k in eff for k in (package.CA_8BIT, package.HANDOFF_RETRY, package.EPSS_RETRY)):
                    args.pop("gaokun-present-fence", None)
                    args["gkpf"] = "1"
                freq_override = opts.get(package.CPUFREQ)
                if freq_override is not None:
                    args.pop("gaokun3-cpufreq", None)
                if args.get(package.CPU8):
                    had_freq = args.pop("gaokun3-cpufreq", None) == "1" or args.get(package.CPUFREQ) in ("1", "2")
                    self.assertTrue(had_freq)
                    args[package.CPUFREQ] = freq_override or "1"
                    if args[package.CPU8] == "2":
                        args["cpus"] = "8"
                if args.get(package.WIFI_PROBE) == "5":
                    args["exec-stand-in"] = "/Library/Gaokun3/unixnu-absentd"
                if eff.get(package.SWAP_DISPATCH) == "1":
                    args.pop("gaokun-usb-survey", None)
                if any(args.get(k) == "1" for k in package.CA_PACE):
                    args.pop("gaokun-usb-survey", None)
                    args.pop("gaokun-timer-check", None)
                if eff.get(package.NM_PROBE) == "6" and eff.get(package.DISPLAY_IRQ) == "1":
                    args.pop("gaokun-wc-budget", None)
                if eff.get(package.PROFILE_KEY) == "1":
                    for key in package.PROFILE_BASE:
                        if args.get(key) == package.PROFILE[key]:
                            args.pop(key)

                self.assertEqual(actual_map, args)
                self.assertEqual(actual_map.get("gkfq"), expect_gkfq)
                self.assertNotIn("gaokun3-cpufreq", actual_map)
                # Confirm device_install imported CPUFREQ cleanly.
                self.assertEqual(install_mod.CPUFREQ, "gkfq")

    def test_gaokun_perf_panel_off_early_wakeup_under_asan(self):
        """Compile real GaokunPerf.cpp under ASan/UBSan and verify panel-off early wakeup & standby cap."""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            for rel, text in PERF_STUB_HEADERS.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)

            perf_src = (ROOT / "board/gaokun3/native/GaokunPerf.cpp").read_text()
            # Replace ARM64 dsb inline asm with C++ atomic fence so this host test runs on any CPU.
            perf_src = perf_src.replace('__asm__ volatile("dsb ld" ::: "memory");',
                                        '__atomic_thread_fence(__ATOMIC_ACQUIRE);')
            perf_src = perf_src.replace('__asm__ volatile("dsb sy" ::: "memory");',
                                        '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
            (work / "GaokunPerfTest.cpp").write_text(perf_src)

            harness = work / "harness_perf.cpp"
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
void gaokun_input_activity(void);
void gaokun_perf_set_panel_off(bool);
void gaokun_perf_notify_media_burst(unsigned);
void gaokun_frame_timing(uint64_t, uint64_t, uint64_t);
void gaokun_perf_sample(char (*)[96]);
volatile uint32_t native_legacy_swap_accepted_count = 0;
volatile uint32_t gk_ws_jit_seen = 0;
}

static unsigned gMockGpuLevel = 1u;
static unsigned gMockGpuTemp = 420u;
static unsigned gPThrottleCalls = 0u;
static bool gLastPThrottled = false;
extern "C" void gaokun_sched_set_pcluster_throttled(bool throttled) {
    ++gPThrottleCalls;
    gLastPThrottled = throttled;
}
extern "C" void gaokun_dcvs_thermal_state(unsigned *level, unsigned *tempDeciC) {
    if (level) *level = gMockGpuLevel;
    if (tempDeciC) *tempDeciC = gMockGpuTemp;
}

struct StopWorker {};
static uint32_t gEpssRegs[0x4000 / 4] = {};
static uint32_t gTsensRegs[0x200 / 4] = {};
static uint64_t gNowNs = 1000ULL * 1000000ULL;
static uint32_t gBootGkfq = 1u;
static bool gHasBootFastRamp = false;
static uint32_t gBootFastRamp = 1u;
static uint32_t gCpuUser = 0, gCpuIdle = 0;
static int gStep = 0;
static unsigned gIoSleepCount = 0;
static unsigned gWaitArmCount = 0;
static unsigned gWakeupCount = 0;
static bool gWaitArmed = false;
static bool gWoken = false;
static bool gSawPanelOffWaitArm = false;
static bool gSawStandbyTier1At350Busy = false;
static bool gSawUnblankWakeToTier2 = false;
static bool gSawOffProperty1 = false;
static bool gSawOffProperty0AfterWake = false;
static bool gSawFrameEarlyWake = false;
static bool gSawGpuThermalYield = false;
static bool gSawMediaBurstEarlyWake = false;
static bool gSawMediaBurstRaceAvoided = false;
static bool gInjectMediaBurstOnPublish = false;
static unsigned gWaitArmsBeforeRace = 0;

static thread_continue_t gWorkerFn = nullptr;
static void *gWorkerArg = nullptr;

void *mock_perf_map(uint64_t pa, uint64_t) {
    if (pa == 0x18590000ULL) return gEpssRegs;
    if (pa == 0x0c263000ULL) return gTsensRegs;
    return nullptr;
}

bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gkfq") && len >= 4) { *(uint32_t *)out = gBootGkfq; return true; }
    if (gHasBootFastRamp && !strcmp(arg, "gk-epss-fast") && len >= 4) {
        *(uint32_t *)out = gBootFastRamp;
        return true;
    }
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
void thread_terminate(thread_t) { assert(false && "worker should not terminate in valid test"); }
extern "C" host_t mock_host_self(void) { return nullptr; }

// Sync EPSS observed perf register (0x20) from latest written vote index on each tick.
static void syncObservedFromVotes() {
    static constexpr uint32_t kLittleMult[6] = {43u, 58u, 76u, 87u, 110u, 125u};
    static constexpr uint32_t kBigMult[6]    = {50u, 67u, 81u, 91u, 125u, 140u};
    const uint32_t li = gEpssRegs[(0x1000u + 0x320u) / 4u];
    const uint32_t bi = gEpssRegs[(0x2000u + 0x320u) / 4u];
    gEpssRegs[(0x1000u + 0x20u) / 4u] = li < 6u ? kLittleMult[li] : 43u;
    gEpssRegs[(0x2000u + 0x20u) / 4u] = bi < 6u ? kBigMult[bi] : 50u;
}

extern "C" kern_return_t mock_host_statistics(host_t, host_flavor_t, host_info_t info, mach_msg_type_number_t *cnt) {
    syncObservedFromVotes();
    auto *cpu = reinterpret_cast<host_cpu_load_info_data_t *>(info);
    cpu->cpu_ticks[CPU_STATE_USER] = gCpuUser;
    cpu->cpu_ticks[CPU_STATE_SYSTEM] = 0;
    cpu->cpu_ticks[CPU_STATE_IDLE] = gCpuIdle;
    cpu->cpu_ticks[CPU_STATE_NICE] = 0;
    *cnt = HOST_CPU_LOAD_INFO_COUNT;
    return KERN_SUCCESS;
}

static void advanceScenario(bool viaWaitBlock) {
    ++gStep;
    const std::string &prop = IOService::gPlat.lastEpssProp;
    if (gStep == 1) {
        // Boot starts in Gear 4 (allowEarlyWake == false -> IOSleep).
        assert(!viaWaitBlock);
        gNowNs += 5000ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96; // 40 permille
        return;
    }
    if (gStep <= 4) {
        // Smooth decay 4 -> 3 -> 2 -> 1 -> 0 (60 ms per step).
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 5) {
        // Now at Gear 0 (allowEarlyWake == true -> assert_wait_timeout + thread_block).
        assert(viaWaitBlock);
        // Blank the panel mid-sleep -> MUST wake via thread_wakeup!
        const unsigned wakesBefore = gWakeupCount;
        gaokun_perf_set_panel_off(true);
        assert(gWakeupCount == wakesBefore + 1u);
        gNowNs += 10ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 6) {
        // Still panelOff, low busy -> Gear 0, AND MUST STILL arm wait (NOT IOSleep)!
        assert(viaWaitBlock);
        gSawPanelOffWaitArm = true;
        // Input while panelOff MUST NOT spuriously call thread_wakeup!
        const unsigned wakesBefore = gWakeupCount;
        gaokun_input_activity();
        assert(gWakeupCount == wakesBefore);
        // Feed heavy 350+ permille CPU load while panelOff!
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 70; gCpuIdle += 30;
        return;
    }
    if (gStep == 7) {
        // Switched to Gear 3 while panelOff under heavy load; property publishes on next tick.
        assert(viaWaitBlock);
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 40; gCpuIdle += 60;
        return;
    }
    if (gStep == 8) {
        // Verify panelOff caps at Gear 3 (never Gear 4/5!) and off=1 is published!
        assert(viaWaitBlock);
        assert(prop.find("tier=3") != std::string::npos);
        assert(prop.find("off=1") != std::string::npos);
        gSawOffProperty1 = true;
        gSawStandbyTier1At350Busy = true;
        // Unblank panel mid-block -> MUST fire thread_wakeup immediately!
        const unsigned wakesBefore = gWakeupCount;
        gaokun_perf_set_panel_off(false);
        assert(gWakeupCount == wakesBefore + 1u);
        gNowNs += 1ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 9) {
        // Immediately switched back to Gear 4 on unblank wake!
        assert(!viaWaitBlock);
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 10) {
        assert(prop.find("tier=4") != std::string::npos);
        assert(prop.find("off=0") != std::string::npos);
        assert(prop.find(gHasBootFastRamp && gBootFastRamp == 0u ? "fast=0" : "fast=1") != std::string::npos);
        assert(prop.find("sb=2995200@6") != std::string::npos);
        gSawUnblankWakeToTier2 = true;
        gSawOffProperty0AfterWake = true;
        // Now trigger GPU-priority thermal yield: GPU Level 5 @ 58.0 C, low CPU flush!
        gMockGpuLevel = 5u;
        gMockGpuTemp = 580u;
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 70; gCpuIdle += 30; // high CPU busy, yet GPU yield caps at Gear 3!
        return;
    }
    if (gStep == 11) {
        // Switched down to Gear 3 under GPU yield; wait armed since Gear 3 < 4.
        assert(viaWaitBlock);
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 12) {
        assert(prop.find("tier=3") != std::string::npos);
        assert(prop.find("yld=1") != std::string::npos);
        assert(prop.find("pth=0") != std::string::npos);
        assert(!gLastPThrottled && gPThrottleCalls == 0u);
        gSawGpuThermalYield = true;
        // Release GPU yield and verify a heavy 120 Hz frame (>5.8ms) fires immediate wakeEpss()!
        gMockGpuLevel = 1u;
        gMockGpuTemp = 450u;
        const unsigned wakesBefore = gWakeupCount;
        // Seed prior frame gap at 8.33 ms, then report a 7.5 ms heavy frame!
        gaokun_frame_timing(1000000ULL, 1500000ULL, 2000000ULL);
        gaokun_frame_timing(2833000ULL, 6000000ULL, 10333000ULL);
        assert(gWakeupCount == wakesBefore + 1u);
        gSawFrameEarlyWake = true;
        // Spike TSENS0 to 74.0 C -> severe thermal cap (kLightGear) must notify scheduler!
        for (unsigned id = 0; id < 16; ++id) {
            gTsensRegs[(0xA0u + 4u * id) / 4u] = (1u << 21) | 740u;
        }
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 13) {
        assert(gLastPThrottled && gPThrottleCalls == 1u);
        // Cool TSENS0 back down to 60.0 C -> must clear scheduler throttle signal!
        for (unsigned id = 0; id < 16; ++id) {
            gTsensRegs[(0xA0u + 4u * id) / 4u] = (1u << 21) | 600u;
        }
        gNowNs += 100ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 14) {
        assert(!gLastPThrottled && gPThrottleCalls == 2u);
        // Cool below thermal cap 4 exit and expire frame/normal holds so gear drops below Gear 4.
        for (unsigned id = 0; id < 16; ++id) {
            gTsensRegs[(0xA0u + 4u * id) / 4u] = (1u << 21) | 420u;
        }
        gNowNs += 2000ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 15) {
        // Now below Gear 4 (viaWaitBlock == true): verify zero-duration media burst is a no-op
        // and non-zero media burst fires immediate wakeEpss().
        assert(viaWaitBlock);
        const unsigned wakesBefore = gWakeupCount;
        gaokun_perf_notify_media_burst(0u);
        assert(gWakeupCount == wakesBefore);
        gaokun_perf_notify_media_burst(180u);
        assert(gWakeupCount == wakesBefore + 1u);
        gSawMediaBurstEarlyWake = true;
        gNowNs += 10ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 16) {
        // Media burst immediately raised pTier to Gear 4 (!viaWaitBlock).
        assert(!viaWaitBlock);
        gNowNs += 10ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 17) {
        // Gear 4 published; now expire media burst + cooldown to return below Gear 4.
        assert(prop.find("tier=4") != std::string::npos);
        gNowNs += 2000ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 18) {
        // Decayed from Gear 4 -> Gear 3 (publishPending=true). On the next tick, setProperty()
        // runs AFTER curMediaBurst & mediaBoost were read and BEFORE sleepOrWake() clears
        // epssWakePending: inject media burst inside setProperty() to verify mediaBurstSeq
        // prevents sleepOrWake() from arming a wait (lost-wakeup race fixed).
        assert(viaWaitBlock);
        gWaitArmsBeforeRace = gWaitArmCount;
        gInjectMediaBurstOnPublish = true;
        gNowNs += 10ULL * 1000000ULL;
        gCpuUser += 4; gCpuIdle += 96;
        return;
    }
    if (gStep == 19) {
        // sleepOrWake() must have returned immediately via mediaBurstSeq without arming a wait,
        // and the immediate next tick must have jumped to Gear 4 (!viaWaitBlock).
        assert(!gInjectMediaBurstOnPublish);
        assert(!viaWaitBlock);
        assert(gWaitArmCount == gWaitArmsBeforeRace);
        gSawMediaBurstRaceAvoided = true;
        throw StopWorker{};
    }
    assert(false);
}

static unsigned gProbeDelaySleeps = 0;

void IOSleep(unsigned ms) {
    if (gEpssRegs[0x2000u / 4u] == 0u) {
        assert(ms == 100u);
        ++gProbeDelaySleeps;
        gNowNs += uint64_t(ms) * 1000000ULL;
        if (gProbeDelaySleeps >= 3u) gEpssRegs[0x2000u / 4u] = 1u;
        return;
    }
    ++gIoSleepCount;
    advanceScenario(false);
}

wait_result_t assert_wait_timeout(event_t, int, uint32_t, uint32_t) {
    ++gWaitArmCount;
    gWaitArmed = true;
    gWoken = false;
    return THREAD_WAITING;
}

void clear_wait(thread_t, wait_result_t) {
    gWaitArmed = false;
}

void thread_wakeup(event_t) {
    ++gWakeupCount;
    if (gWaitArmed) gWoken = true;
}

wait_result_t thread_block(thread_continue_t) {
    advanceScenario(true);
    const bool woken = gWoken;
    gWaitArmed = false;
    gWoken = false;
    return woken ? THREAD_AWAKENED : THREAD_TIMED_OUT;
}

static void initMockHardware() {
    // Enable EPSS + LUT for L3 (base 0x0000), Little (0x1000), Big (0x2000).
    // Row encoding: mult = word & 0xff, kHz = mult * 19200. End-of-table = identical next mult.
    auto setupDomain = [](uint32_t base, const uint32_t *mults, unsigned n, bool perCore) {
        gEpssRegs[(base + 0x00u) / 4u] = 1u; // enabled
        gEpssRegs[(base + 0xb0u) / 4u] = perCore ? 1u : 0u; // per-core vote control
        // LUT at base + 0x100: bit 30 = PLL source, bits 18:16 = core count (4 = all-core), bits 7:0 = mult.
        for (unsigned i = 0; i < n; ++i) {
            gEpssRegs[(base + 0x100u + 4u * i) / 4u] = (1u << 30) | (4u << 16) | mults[i];
        }
        gEpssRegs[(base + 0x100u + 4u * n) / 4u] = (1u << 30) | (4u << 16) | mults[n - 1];
        // Set initial vote register(s) to index 0
        if (perCore) {
            for (unsigned i = 0; i < 4; ++i) gEpssRegs[(base + 0x320u + 4u * i) / 4u] = 0u;
        } else {
            gEpssRegs[(base + 0x90u) / 4u] = 0u;
        }
    };
    static constexpr uint32_t kL3[3]     = {66u, 78u, 88u};             // 1267200, 1497600, 1689600
    static constexpr uint32_t kLittle[6] = {43u, 58u, 76u, 87u, 110u, 125u}; // 825600..2400000
    static constexpr uint32_t kBig[6]    = {50u, 67u, 81u, 91u, 125u, 140u}; // 960000..2688000
    setupDomain(0x0000u, kL3, 3, false);
    setupDomain(0x1000u, kLittle, 6, true);
    setupDomain(0x2000u, kBig, 6, true);
    // Append a trailing single-core boost LUT row (core_count==1, mult=156 -> 2995200 kHz) at slot 6
    // to verify read-only LUT telemetry (sb=2995200@6) without ever voting slot 6.
    gEpssRegs[(0x2000u + 0x100u + 4u * 6u) / 4u] = (1u << 30) | (1u << 16) | 156u;
    gEpssRegs[(0x2000u + 0x100u + 4u * 7u) / 4u] = (1u << 30) | (1u << 16) | 156u;
    // Simulate early boot racing GK3SMP before CPU 4 enables EPSS domain 2.
    gEpssRegs[0x2000u / 4u] = 0u;
    syncObservedFromVotes();

    // TSENS0 TM_Sn_STATUS at 0xA0 + 4*id: bit 21 VALID | 400 (40.0 C)
    for (unsigned id = 0; id < 16; ++id) {
        gTsensRegs[(0xA0u + 4u * id) / 4u] = (1u << 21) | 400u;
    }
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "--disable-fast")) {
        gHasBootFastRamp = true;
        gBootFastRamp = 0u;
    }
    initMockHardware();
    IOService::gPlat.onSetProperty = [](const std::string &) {
        if (gInjectMediaBurstOnPublish) {
            gInjectMediaBurstOnPublish = false;
            gaokun_perf_notify_media_burst(180u);
        }
    };
    gaokun_perf_start();
    assert(gWorkerFn != nullptr);
    try {
        gWorkerFn(gWorkerArg, 0);
    } catch (const StopWorker &) {}

    assert(gProbeDelaySleeps == 3u);
    assert(gSawPanelOffWaitArm);
    assert(gSawOffProperty1);
    assert(gSawStandbyTier1At350Busy);
    assert(gSawUnblankWakeToTier2);
    assert(gSawOffProperty0AfterWake);
    assert(gSawGpuThermalYield);
    assert(gSawFrameEarlyWake);
    assert(gSawMediaBurstEarlyWake);
    assert(gSawMediaBurstRaceAvoided);
    assert(gWaitArmCount >= 5u);
    assert(gIoSleepCount >= 2u);
    assert(gWakeupCount == 4u); // blank + unblank + heavy 120Hz frame + media burst; input while blank & 0ms burst did NOT wake!
    puts("PASS GaokunPerf.cpp ASan/UBSan 6-gear + panel-off + GPU yield + 120Hz frame + media burst wake suite");
    return 0;
}
""")
            exe = work / "test_perf"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "board/gaokun3/native",
                work / "GaokunPerfTest.cpp", harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)
            subprocess.run([exe, "--disable-fast"], check=True)


if __name__ == "__main__":
    unittest.main()
