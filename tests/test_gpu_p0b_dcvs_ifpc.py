#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""ASan/UBSan integration test for Power P0-B (GPU IFPC default-on, BurstLease
80 ms + 40..100 ms runtime tuning, 200 ms quiet DCVS polling + ReadingWindow
early-wake, and L1 input-floor trim + live sysctl override)."""

from __future__ import annotations

import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

STUBS = {
    "kern/clock.h": "#pragma once\n#include <stdint.h>\nenum { kMillisecondScale = 1000000 };\n",
    "kern/cpu_data.h": (
        "#pragma once\n"
        "inline bool preemption_enabled() { return true; }\n"
        "inline bool ml_get_interrupts_enabled() { return true; }\n"
    ),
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

HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#include "GaokunGpuIfpc.h"

struct StopDcvs {};
static uint64_t gNowUs = 100000ULL;
static int gTempDeciC = 450;
static unsigned gBusyPctMock = 5u;
static bool gRingIdleMock = true;
static uint32_t gLastTimeoutMs = 0u;
static std::vector<uint32_t> gSleepHistory;
static unsigned gWakeupCalls = 0u;
static unsigned gStep = 0u;
static unsigned gOobClears = 0u;
static unsigned gOobSets = 0u;
static gaokun::ifpc::BurstLease gLease{};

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
    if (outCnt) *outCnt = 0;
    if (err) *err = 0;
    return AdrenoHfiSuccess;
}

extern "C" {
uint32_t gk_display_submit = 1u;
bool gaokun_ifpc_active(void) { return true; }
void gaokun_ifpc_idle_tick(bool panelOff) {
    (void)gLease.tryIdleRelease(gNowUs * 1000ULL, panelOff, gRingIdleMock, [&]() {
        ++gOobClears;
        return true;
    });
}
uint32_t gaokun_ifpc_sleep_cap_ms(bool panelOff) {
    return gLease.sleepCapMs(gNowUs * 1000ULL, panelOff);
}
}

namespace gaokun {
static bool dcvsBudget(const Rsc &, const Device &, unsigned lv) { return lv >= 1u && lv <= 6u; }
static void publishPerfStats(unsigned, bool, unsigned, uint64_t, bool) {}
static unsigned gaokun_runtime_hz(void) { return 120u; }
namespace telemetry {
static bool accessible(const Platform &, bool needGx = true) {
    assert(!needGx);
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
    assert(!includeCP);
    const uint64_t dt = gLastReadUs ? (gNowUs - gLastReadUs) : 20000ULL;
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

bool PE_parse_boot_argn(const char *, void *, int) { return false; }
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

static void submitGpuFrame(uint32_t busyPct) {
    gBusyPctMock = busyPct;
    assert(gLease.acquire(gNowUs * 1000ULL, [&]() -> gaokun::ifpc::OobSetOutcome {
        ++gOobSets;
        return {true, true, 50, 5};
    }));
    gLease.releaseRef(gNowUs * 1000ULL + 100000ULL);
    ++gk_display_submit;
    gaokun_dcvs_notify_submit();
}

wait_result_t assert_wait_timeout(event_t, int, uint32_t interval, uint32_t) {
    gLastTimeoutMs = interval;
    gSleepHistory.push_back(interval);
    return THREAD_WAITING;
}

wait_result_t thread_block(thread_continue_t) {
    ++gStep;
    // Phase 1: seed ReadingWindow (step 1 = 20 ms seed, step 2 = active burst at L5/L6 -> 36 ms!).
    if (gStep == 1u) {
        assert(gLastTimeoutMs == 20u);
        gNowUs += gLastTimeoutMs * 1000ULL;
        submitGpuFrame(80u);
        return THREAD_TIMED_OUT;
    }
    if (gStep == 2u) {
        // Active orderedScan + IFPC MUST use 36 ms (NOT 16 ms!).
        assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 5u);
        assert(gLastTimeoutMs == 36u);
        gNowUs += gLastTimeoutMs * 1000ULL;
        submitGpuFrame(80u);
        return THREAD_TIMED_OUT;
    }
    if (gStep == 3u) {
        // Stop submitting; GPU at L6, BurstLease holdoff = 80 ms!
        assert(gaokun::dcvs::get(gaokun::dcvs::st.current) == 6u);
        assert(gLastTimeoutMs == 36u);
        gBusyPctMock = 0u;
        gNowUs += gLastTimeoutMs * 1000ULL;
        return THREAD_TIMED_OUT;
    }
    // Phase 2: let BurstLease expire right around 80 ms and watch OOB_GPU_CLEAR fire,
    // then watch DCVS reach Quiet (idleUs = 350 ms) and relax sleep to 200 ms!
    if (gStep <= 14u) {
        if (gaokun::dcvs::get(gaokun::dcvs::st.reason) == gaokun::dcvs::Quiet &&
            !gLease.oobHeld) {
            // Once Quiet AND OOB released, DCVS MUST sleep 200 ms (5 Hz)!
            assert(gLastTimeoutMs == 200u);
            const auto s = readDcvs();
            assert(s.find("inlv=1 ") != std::string::npos);
            assert(s.find("poll=200") != std::string::npos);
            assert(gOobClears == 1u);
            assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);

            // Phase 3: pure HID input with ZERO submits MUST NOT wake DCVS at inlv=1!
            const unsigned wakesBefore = gWakeupCalls;
            gaokun_dcvs_notify_input();
            assert(gWakeupCalls == wakesBefore);

            // Let one full 200 ms quiet poll complete cleanly, then test WakeSubmit +5 ms early!
            gStep = 20u;
            gNowUs += 200000ULL;
            return THREAD_TIMED_OUT;
        }
        gNowUs += gLastTimeoutMs * 1000ULL;
        return THREAD_TIMED_OUT;
    }
    if (gStep == 21u) {
        // Still Quiet after full 200 ms sleep (0 bad ReadingWindow samples!) -> fire WakeSubmit at +5 ms!
        assert(gLastTimeoutMs == 200u);
        assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);
        const unsigned wakesBefore = gWakeupCalls;
        gNowUs += 5000ULL;
        submitGpuFrame(5u); // light single frame -> wakes GX (sets=1), wakes DCVS immediately!
        assert(gWakeupCalls == wakesBefore + 1u);
        return THREAD_AWAKENED;
    }
    if (gStep == 22u) {
        // Woke cleanly from 200 ms quiet sleep with ZERO ReadingWindow bad samples!
        assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);
        assert(gOobSets == 1u && gLease.oobHeld);
        // Tune BurstLease to 40 ms + notify policy -> WakePolicy fires immediately!
        assert(gLease.setIdleHoldoffMs(40u));
        const unsigned wakesBefore = gWakeupCalls;
        gNowUs += 5000ULL;
        gaokun_dcvs_notify_policy();
        assert(gWakeupCalls == wakesBefore + 1u);
        return THREAD_AWAKENED;
    }
    if (gStep == 23u) {
        // Wait for 40 ms holdoff to clear OOB cleanly.
        assert(gLastTimeoutMs <= 42u);
        gNowUs += gLastTimeoutMs * 1000ULL;
        return THREAD_TIMED_OUT;
    }
    if (gStep == 24u) {
        // OOB cleared promptly at 40 ms!
        assert(gOobClears == 2u && !gLease.oobHeld);
        assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);
        // Test runtime input floor sysctl API (rejects 0/5, accepts 2 -> updates inlv=2).
        assert(!gaokun_dcvs_set_input_floor(0u));
        assert(!gaokun_dcvs_set_input_floor(5u));
        assert(gaokun_dcvs_get_input_floor() == 1u);
        assert(gaokun_dcvs_set_input_floor(2u));
        assert(gaokun_dcvs_get_input_floor() == 2u);
        const auto s = readDcvs();
        assert(s.find("inlv=2 ") != std::string::npos);
        gaokun::dcvs::put(gaokun::dcvs::st.stop, 1u);
        return THREAD_AWAKENED;
    }
    assert(false);
    return THREAD_AWAKENED;
}

int main() {
    (void)&gaokun::dcvs::sample;
    Device dev{};
    dev.gmu.hfi.cookie = &dev.gmu;
    dev.hfi.gpu[1].hz = 270000000ULL;
    Platform plat{};
    plat.device = &dev;

    gLease.arm(gNowUs * 1000ULL);
    gaokun::dcvs::put(gaokun::dcvs::st.current, gaokun::dcvs::floorLevel);
    gaokun::dcvs::put(gaokun::dcvs::st.high, gaokun::dcvs::floorLevel);
    gaokun::dcvs::put(gaokun::dcvs::st.stage, gaokun::dcvs::Running);

    try { gaokun::dcvs::run(&plat, 0); } catch (const StopDcvs &) {}
    assert(gaokun::dcvs::get(gaokun::dcvs::st.error) == 0u);
    assert(gaokun::dcvs::get(gaokun::dcvs::st.bad) == 0u);
    assert(gOobSets == 1u && gOobClears == 2u);
    puts("PASS GaokunDcvs.inc + BurstLease P0-B (80/40 ms holdoff, 200 ms quiet, 0-bad WakeSubmit, L1 input trim)");
    return 0;
}
"""

PLAN_HARNESS = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static bool gHasBootArg = false;
static unsigned gBootArgVal = 0u;
extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gk-ifpc") && gHasBootArg && out && len >= 4) {
        *(unsigned *)out = gBootArgVal;
        return true;
    }
    return false;
}
unsigned A690GmuEnableIfpc = 0u;

static unsigned evalPlanIfpcArg() {
    A690GmuEnableIfpc = 0u;
#if GK3_DEVICE && GK3_MAIN
    {
        unsigned ifpcArg = 1u;
        PE_parse_boot_argn("gk-ifpc", &ifpcArg, sizeof(ifpcArg));
        A690GmuEnableIfpc = (ifpcArg != 0u) ? 1u : 0u;
    }
#endif
    return A690GmuEnableIfpc;
}

int main() {
    // 1. Default (absent gk-ifpc boot-arg): IFPC ON (0 B daily boot-args!).
    gHasBootArg = false;
    assert(evalPlanIfpcArg() == 1u);
    // 2. Explicit emergency kill-switch gk-ifpc=0: IFPC OFF!
    gHasBootArg = true;
    gBootArgVal = 0u;
    assert(evalPlanIfpcArg() == 0u);
    // 3. Explicit gk-ifpc=1: IFPC ON!
    gBootArgVal = 1u;
    assert(evalPlanIfpcArg() == 1u);
    puts("PASS GaokunPlan gk-ifpc default-on + gk-ifpc=0 kill-switch");
    return 0;
}
"""


class TestGpuP0bDcvsIfpc(unittest.TestCase):
    def test_gaokun_plan_default_ifpc_and_kill_switch_source_contract(self) -> None:
        plan_src = (ROOT / "gpu/native/GaokunPlan.cpp").read_text()
        self.assertIn("unsigned ifpcArg = 1u;", plan_src)
        self.assertIn('PE_parse_boot_argn("gk-ifpc", &ifpcArg, sizeof(ifpcArg));', plan_src)
        self.assertIn("A690GmuEnableIfpc = (ifpcArg != 0u) ? 1u : 0u;", plan_src)
        # Daily rework-daily.args MUST stay 0 B delta (no gk-ifpc added).
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text()
        self.assertNotIn("gk-ifpc", daily)

        with tempfile.TemporaryDirectory(prefix="p0b-plan-") as td:
            work = Path(td)
            src = work / "plan_ifpc.cpp"
            exe = work / "plan_ifpc"
            src.write_text(PLAN_HARNESS)
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-DGK3_DEVICE=1", "-DGK3_MAIN=1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                src, "-o", exe,
            ], check=True)
            res = subprocess.run([exe], capture_output=True, text=True, check=True)
            self.assertIn("PASS GaokunPlan gk-ifpc default-on", res.stdout)

    def test_dcvs_inc_and_burst_lease_p0b_integration_under_asan(self) -> None:
        with tempfile.TemporaryDirectory(prefix="p0b-dcvs-") as td:
            work = Path(td)
            stubs = work / "stubs"
            for rel, text in STUBS.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)
            src = work / "p0b_dcvs_host.cpp"
            exe = work / "p0b_dcvs_host"
            src.write_text(HARNESS)
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "gpu/native",
                src, "-o", exe,
            ], check=True)
            res = subprocess.run([exe], capture_output=True, text=True, check=True)
            self.assertIn("PASS GaokunDcvs.inc + BurstLease P0-B", res.stdout)


if __name__ == "__main__":
    unittest.main()
