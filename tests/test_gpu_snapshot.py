#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Bound the actual sysctl strings with every optional field enabled."""
import ast
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
SYSCTL = (ROOT / "board/gaokun3/native/GaokunBacklightSysctl.c").read_text()


class SnapshotTest(unittest.TestCase):
    def test_counter_budgets(self):
        for key, file in (("pace", "GaokunDesktop.cpp"), ("cadence", "GaokunDesktop.cpp"),
                          ("dcvs", "GaokunDcvs.inc")):
            with self.subTest(snapshot=key):
                driver = (ROOT / "gpu/native" / file).read_text()
                handler = SYSCTL.split(f"static int gaokun_{key}_sysctl ", 1)[1].split("\n}", 1)[0]
                self.assertIn("gaokun_snapshot_out(", handler)
                self.assertNotIn("EAGAIN", handler)
                capacity = int(re.search(r"char text\[(\d+)\]", handler)[1])
                reader = driver.split(f"int gaokun_{key}_read(char *text,", 1)[1].split("\n}", 1)[0]
                parts = re.findall(r'snprintf\([^,]+,[^,]+,\s*((?:"[^"]+"\s*)+),', reader)
                self.assertTrue(parts)
                self.assertEqual(len(parts), reader.count("snprintf("))
                fmt = "".join(ast.literal_eval("(" + p + ")") for p in parts)
                digits = {"%u": 10, "%x": 8, "%llu": 20}
                longest = re.sub(r"%(?:llu|u|x)", lambda m: "9" * digits[m[0]], fmt)
                self.assertNotIn("%", longest, "review the width of the new format specifier")
                self.assertGreaterEqual(capacity, len(longest.encode()) + 1)

    def test_agx_accelerator_publishes_ioclass_and_iogpu_userclient_abi(self):
        desktop = (ROOT / "gpu/native/GaokunDesktop.cpp").read_text()
        self.assertIn('!acc->setProperty("IOClass","AGXAccelerator")', desktop)
        self.assertIn('OSKextLoadKextWithIdentifier("com.apple.iokit.IOGPUFamily")', desktop)
        self.assertIn('ucBase->getClassSize()!=304 || native_adreno_userclient_base_size()!=304', desktop)
        # Preserve PR #73 zero-fabrication rule: never synthesize unmeasured Apple-only keys.
        self.assertNotIn("Renderer Utilization %", desktop)
        self.assertNotIn("Tiler Utilization %", desktop)
        self.assertNotIn("gpu-core-count", desktop)

        abi = (ROOT / "tools/_lib/device_abi.py").read_text()
        self.assertIn("__ZN21IOGPUDeviceUserClient10gMetaClassE", abi)
        self.assertIn("__ZN21IOGPUDeviceUserClientC2EPK11OSMetaClass", abi)
        self.assertIn("__ZN21IOGPUDeviceUserClientD2Ev", abi)

    def test_gpu_perf_stats_window_averaging_under_asan(self):
        """Verify GaokunGpuPerfStats.h time-weights non-overlapping hardware XOCLK_0
        counter intervals across each 500 ms publish window (2x200ms@0% + 3x36ms@100% -> 21%,
        early-wakeup ref==prev non-double-counting, burst-then-idle 26%, 1% floor, expiry),
        and verify real GaokunDcvs.inc snapshots [ref, sample] before window.record()."""
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            exe = work / "gaokun_gpu_perf_stats_host"
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    str(ROOT / "tests/gaokun_gpu_perf_stats_host.cpp"),
                    "-o", str(exe),
                ],
                check=True,
            )
            out = subprocess.check_output([str(exe)], text=True)
            self.assertIn("PASS gaokun_gpu_perf_stats_host", out)

            # End-to-end integration test: compile the REAL gpu/native/GaokunDcvs.inc
            # wired directly to perfstats::Tracker and prove BOTH variable-cadence
            # weighting (2x200ms@0% + 3x36ms@100% -> 21%) AND ReadingWindow::reference()
            # falling back to &prev on an early wakeup never double-counts or drops ticks.
            for d in ("kern", "mach", "pexpert"):
                (work / d).mkdir(parents=True, exist_ok=True)
            (work / "kern/clock.h").write_text("#pragma once\n")
            (work / "kern/thread.h").write_text("#pragma once\n")
            (work / "kern/cpu_data.h").write_text("#pragma once\n")
            (work / "pexpert/pexpert.h").write_text(
                "#pragma once\n#include <stddef.h>\n"
                "static inline int PE_parse_boot_argn(const char *, void *, int) { return 0; }\n"
            )
            harness = work / "dcvs_perfstats_e2e.cpp"
            harness.write_text(r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

using wait_result_t = int;
using event_t = void *;
using thread_t = void *;
constexpr int THREAD_UNINT = 0;
constexpr int THREAD_WAITING = 1;
constexpr int THREAD_AWAKENED = 2;
constexpr int kMillisecondScale = 1;
constexpr int KERN_SUCCESS = 0;
#define THREAD_CONTINUE_NULL nullptr

static uint64_t gNowUs = 1000000ULL;
static inline uint64_t mach_absolute_time() { return gNowUs; }
static inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * 1000ULL; }
static inline thread_t current_thread() { return nullptr; }
static inline void thread_set_thread_name(thread_t, const char *) {}
static inline void thread_wakeup(event_t) {}
static inline void clear_wait(thread_t, int) {}
static inline int assert_wait_timeout(event_t, int, unsigned, int) { return THREAD_WAITING; }
static inline int kernel_thread_start(void (*)(void *, wait_result_t), void *, thread_t *) { return KERN_SUCCESS; }
static inline void thread_deallocate(thread_t) {}
static inline void thread_terminate(thread_t) {}
static inline bool preemption_enabled() { return false; }
static inline bool ml_get_interrupts_enabled() { return false; }
static inline void IOSleep(unsigned) {}

enum { AdrenoHfiSuccess = 0 };
struct HfiState { bool poisoned = false; unsigned pending_header = 0; void *cookie = nullptr; };
struct A690GmuDevice {
    bool poisoned = false;
    struct { unsigned completed = 1; } startup{};
    HfiState hfi{};
};
struct Rsc {};
struct Device {
    A690GmuDevice gmu{};
    struct { unsigned gx_on = 1, vote_status = 0, vote_error = 0; } gx{};
    struct {
        unsigned gpu_count = 9;
        unsigned bandwidth_count = 1;
        struct { uint64_t hz = 270000000ULL; } gpu[10];
        uint32_t ddr_data[16][8]{};
    } hfi{};
};
struct Platform { Rsc rsc{}; Device *device = nullptr; unsigned io[4]{}; };
struct LivePanel { bool orderedScan = false; bool timed = false; };
static LivePanel *livePanel = nullptr;

static int AdrenoHfiExchange(HfiState *, unsigned, const uint32_t *, size_t, unsigned,
                             int (*)(void *), uint32_t *, size_t, size_t *, uint32_t *) {
    return AdrenoHfiSuccess;
}

extern "C" {
uint32_t gk_display_submit = 1u;
bool gaokun_ifpc_active(void) { return false; }
void gaokun_ifpc_idle_tick(bool) {}
bool gaokun_rotation_active(void) { return true; }
unsigned gaokun_gpuss_temperature(int *peak) { *peak = 450; return 255u; }
}

#include "GaokunGpuPerfStats.h"
#include "GaokunDcvs.h"

namespace gaokun {
static bool dcvsBudget(const Rsc &, const Device &, unsigned lv) { return lv >= 1u && lv <= 6u; }
static unsigned gaokun_runtime_hz(void) { return 120u; }

static perfstats::Tracker gTracker{};
static std::vector<uint32_t> gPublishedPct;
static unsigned gIntervalCalls = 0u;
static void publishPerfStats(const perfstats::Interval &iv, bool valid, uint32_t rec,
                             uint64_t nowUs, bool force) {
    ++gIntervalCalls;
    perfstats::Snapshot snap{};
    if (gTracker.observe(iv, valid, nowUs, 64u, 512ULL << 20, rec, snap, force)) {
        if (snap.utilValid) gPublishedPct.push_back(snap.deviceUtilPct);
    }
}

namespace telemetry {
static bool accessible(const Platform &, bool = true) { return true; }
static bool word(unsigned, unsigned off, uint32_t &out) {
    out = (off == 0x5180) ? 1u : (off == 0x50e8 ? 0xf11u : 0u);
    return true;
}
struct Step { uint64_t dtUs; unsigned busyPct; };
static const Step *gSteps = nullptr;
static size_t gStepCount = 0;
static size_t gStepIdx = 0;
static uint64_t gXo = 1920000ULL, gBusy = 1000000ULL, gCp = 5000000ULL;

static unsigned readCounters(const Platform &, Counters &c, bool) {
    c.xo = gXo; c.busy = gBusy; c.cp = gCp; c.table = 0; c.done = 10; c.skew = 10;
    return 0u;
}
} // namespace telemetry
} // namespace gaokun

static int thread_block(void *);
#include "GaokunDcvs.inc"

static int thread_block(void *) {
    using namespace gaokun::telemetry;
    if (gStepIdx >= gStepCount) {
        gaokun::dcvs::put(gaokun::dcvs::st.stop, 1u);
        return THREAD_AWAKENED;
    }
    const auto s = gSteps[gStepIdx++];
    gNowUs += s.dtUs;
    const uint64_t dXo = (s.dtUs * 192ULL) / 10ULL;
    gXo += dXo;
    gBusy += (dXo * s.busyPct) / 100ULL;
    gCp += dXo * 20ULL;
    return THREAD_AWAKENED;
}

static void runScenario(const gaokun::telemetry::Step *steps, size_t n) {
    using namespace gaokun;
    gTracker = {};
    gPublishedPct.clear();
    gIntervalCalls = 0u;
    gNowUs = 1000000ULL;
    telemetry::gXo = 1920000ULL;
    telemetry::gBusy = 1000000ULL;
    telemetry::gCp = 5000000ULL;
    telemetry::gSteps = steps;
    telemetry::gStepCount = n;
    telemetry::gStepIdx = 0;
    dcvs::st = {};
    dcvs::st.current = 1u;
    dcvs::st.stage = dcvs::Running;
    // Seed initial publish at t=1000000us (like startDesktop()).
    publishPerfStats({}, false, 0u, gNowUs, true);
    Device dev{};
    dev.gmu.hfi.cookie = &dev.gmu;
    Platform p{};
    p.device = &dev;
    dcvs::run(&p, 0);
}

int main() {
    (void)&gaokun::dcvs::sample;
    using gaokun::telemetry::Step;
    // Scenario A: 2x200 ms @ 0% + 3x36 ms @ 100% (508 ms) -> exact 21% (NOT 60%).
    const Step scenA[] = {
        {200000ULL, 0u}, {200000ULL, 0u},
        {36000ULL, 100u}, {36000ULL, 100u}, {36000ULL, 100u},
    };
    runScenario(scenA, sizeof(scenA) / sizeof(scenA[0]));
    assert(gaokun::gIntervalCalls >= 5u);
    assert(gaokun::gPublishedPct.size() == 1u && gaokun::gPublishedPct[0] == 21u);

    // Scenario B: Early wakeup triggering ReadingWindow::reference() == &prev!
    // checkCp=false -> minDt=10 ms. After 200 ms @ 0% + 200 ms @ 0%, wake early at +5 ms @ 100%
    // (dt=5 ms < 10 ms -> ref falls back to prev @ 200 ms!), then +36 ms @ 100%, +67 ms @ 100%
    // (total = 400 ms @ 0% + 108 ms @ 100% = 508 ms -> MUST publish exact 21%!).
    const Step scenB[] = {
        {200000ULL, 0u}, {200000ULL, 0u},
        {5000ULL, 100u}, // early wake: ref == &prev!
        {36000ULL, 100u}, {67000ULL, 100u},
    };
    runScenario(scenB, sizeof(scenB) / sizeof(scenB[0]));
    assert(gaokun::gPublishedPct.size() == 1u && gaokun::gPublishedPct[0] == 21u);

    puts("PASS GaokunDcvs.inc + GaokunGpuPerfStats.h E2E (ASan/UBSan)");
    return 0;
}
""")
            e2e_exe = work / "dcvs_perfstats_e2e"
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(work), "-I", str(ROOT / "gpu/native"),
                    str(harness), "-o", str(e2e_exe),
                ],
                check=True,
            )
            e2e_out = subprocess.check_output([str(e2e_exe)], text=True)
            self.assertIn("PASS GaokunDcvs.inc + GaokunGpuPerfStats.h E2E", e2e_out)


if __name__ == "__main__":
    unittest.main()
