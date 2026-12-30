#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline ASan+UBSan integration tests for Power Stage P1-B:
Adreno 690 (SC8280XP) GMU HFI_H2F_MSG_BW_TABLE + runtime HFI_H2F_MSG_GX_VOTE bw_index.

Verifies:
1. Real platform_a690.port() + AdrenoHfiStartup.c + AdrenoHfiVotes.c + A690Gmu.c +
   GaokunPlan.cpp + GaokunRsc.cpp:
   - Default (gk-gmu-bw=1): exact 4-row SC8280XP table, ddr_wait_mask=0x7, exact
     159-word AdrenoHfiStartupEncode(AdrenoHfiStageBandwidth) wire payload,
     A690GmuBootBwIndex == 1, A690GmuPowerGx() sends {1, 1, 1}, dcvsBudget() passes L1..L6.
   - Kill-switch (gk-gmu-bw=0): exact 1-row off table, ddr_wait_mask=0x1,
     A690GmuBootBwIndex == 0, A690GmuPowerGx() sends {1, 1, 0}, dcvsBudget() passes L1..L6.
2. Real gpu/native/GaokunDcvs.inc under ASan+UBSan:
   - 4-row active scaling (L1/bw=1 -> L4/bw=2 -> L6/bw=3 -> L1/bw=1 -> Quiet idle bw=0
     -> WakeSubmit instant restore bw=1 -> panelOff active compute keeps bw>0 -> panelOff
     idle drops bw=0 immediately -> shutdown retire bw=0) + gaokun_gmu_bw_read() output.
   - 1-row kill-switch (gk-gmu-bw=0): every HFI vote strictly uses bw_index=0.
3. Packaging & 0 B daily boot-args delta: gk-gmu-bw whitelisted in device_package.EXPERIMENTS
   and absent from rework-daily.args / GaokunProfile.def.
"""
from __future__ import annotations

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import device_package  # noqa: E402
import platform_a690  # noqa: E402


PLAN_HARNESS_CPP = r"""
#include "GaokunA690.h"
#include "GaokunRsc.h"
#include "GaokunGmuBw.h"
#include "AdrenoHfiStartup.h"
#include "AdrenoHfiVotes.h"
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static bool gHasBwArg = false;
static unsigned gBwArgVal = 1u;
static uint32_t gLastVote[3] = {0, 0, 0};
static unsigned gVoteCalls = 0u;

extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gk-gmu-bw") && gHasBwArg && out && len >= 4) {
        *static_cast<unsigned *>(out) = gBwArgVal;
        return true;
    }
    return false;
}

// Intercept AdrenoHfiExchange to observe the exact vote sent by real A690GmuPowerGx().
extern "C" AdrenoHfiStatus AdrenoHfiExchange(
    AdrenoHfi *, uint32_t id, const uint32_t *payload, size_t words,
    unsigned, int (*)(void *), uint32_t *, size_t, size_t *outWords, uint32_t *fwErr) {
    assert(id == 30u && words == 3u && payload != nullptr);
    gLastVote[0] = payload[0];
    gLastVote[1] = payload[1];
    gLastVote[2] = payload[2];
    ++gVoteCalls;
    if (outWords) *outWords = 0;
    if (fwErr) *fwErr = 0;
    return AdrenoHfiSuccess;
}
extern "C" AdrenoHfiStatus AdrenoHfiInitializeStopped(AdrenoHfi *, volatile uint32_t *, size_t, uint64_t, void *, int (*)(void *)) {
    return AdrenoHfiSuccess;
}
extern "C" AdrenoHfiStatus AdrenoHfiSend(AdrenoHfi *, uint32_t, const uint32_t *, size_t, uint32_t *) {
    return AdrenoHfiSuccess;
}
extern "C" AdrenoHfiStatus AdrenoHfiPoll(AdrenoHfi *, uint32_t *, size_t, size_t *, uint32_t *) {
    return AdrenoHfiSuccess;
}
extern "C" int AdrenoFirmwarePlanGmu(const void *, size_t, void *) { return 0; }

struct FakeGmuMmio {
    uint32_t oobInfo = 0u;
    uint32_t pwrClkStatus = 0u; // bits 6 & 7 clear => GX ON
};
static int gmuRead(void *cookie, unsigned w, size_t at, uint32_t *v) {
    auto *m = static_cast<FakeGmuMmio *>(cookie);
    assert(w == A690GmuCore);
    if (at == 0x50d0u * 4u) *v = m->pwrClkStatus;
    else if (at == 0x5192u * 4u) *v = m->oobInfo;
    else *v = 0u;
    return 0;
}
static int gmuWrite(void *cookie, unsigned w, size_t at, uint32_t v) {
    auto *m = static_cast<FakeGmuMmio *>(cookie);
    assert(w == A690GmuCore);
    if (at == 0x5194u * 4u && (v & (1u << 30))) m->oobInfo |= (1u << 31); // OOB_GPU_SET_ACK
    if (at == 0x5191u * 4u && (v & (1u << 31))) m->oobInfo &= ~(1u << 31); // clear ACK
    return 0;
}
static int gmuBarrier(void *) { return 0; }
static int gmuNowUs(void *, uint64_t *us) { static uint64_t t = 1000; t += 50; *us = t; return 0; }
static int gmuWaitUs(void *, unsigned) { return 0; }
static int rscHealthy(void *) { return 0; }

// Stub out XNU desktop-bank callbacks referenced by GaokunPlan.cpp under GK3_DEVICE.
namespace gaokun {
struct Device;
int attachDesktopBank(Device &, const ArmSmmu4KRange *, unsigned) { return 0; }
int checkDesktopBank(Device &) { return 0; }
} // namespace gaokun
"""

PLAN_WRAPPER_TAIL = r"""
static void setupReadyRscAndDevice(gaokun::Rsc &rsc, gaokun::Device &dev) {
    rsc = {};
    rsc.stage = gaokun::Rsc::Ready;
    rsc.error = 0;
    rsc.drvId = 0x20400u;
    rsc.confirmed = 9u;
    rsc.healthy = rscHealthy;
    rsc.lease.exclusive = 1u;
    rsc.lease.known = 1u;
    rsc.lease.tcs = 0u;
    rsc.lease.gfx = 1u;
    rsc.lease.cx = gaokun::cxCount - 1u;
    rsc.lease.mx = gaokun::mxCount - 1u;
    rsc.lease.average[0] = 0x3fffu;
    rsc.lease.average[1] = 0x3fffu;
    rsc.lease.average[2] = 0u;
    rsc.lease.peak[0] = 0x3fffu;
    rsc.lease.peak[1] = 0x3fffu;
    rsc.lease.peak[2] = 8u;

    dev.grant.cx = gaokun::cxCount - 1u;
    dev.grant.mx = gaokun::mxCount - 1u;
    dev.grant.gfx = dev.request.gfx_index;
    dev.grant.mc0 = 0x3fffu;
    dev.grant.sh0 = 0x3fffu;
    dev.grant.acv = 8u;
    dev.gmu.startup.completed = 1u;
    dev.start.protocol.acknowledged_stages = 0xc6u;
}

static void runPowerGxCheck(unsigned expectedBw) {
    FakeGmuMmio mmio{};
    A690GmuDevice gmu{};
    gmu.io = {&mmio, {A690_GMU_CORE_BYTES, A690_GMU_RSCC_BYTES, A690_GMU_PDC_BYTES},
              gmuRead, gmuWrite, gmuBarrier};
    gmu.services = {&mmio, gmuNowUs, gmuWaitUs};
    gmu.startup.completed = 1u;
    A690GmuGxResult gx{};
    gVoteCalls = 0u;
    const A690GmuStatus st = A690GmuPowerGx(&gmu, 1u, &gx);
    assert(st == A690GmuSuccess);
    assert(gx.gx_on == 1u);
    assert(gVoteCalls == 1u);
    assert(gLastVote[0] == 1u && gLastVote[1] == 1u && gLastVote[2] == expectedBw);
}

int main() {
    // 1. Default (no gk-gmu-bw boot-arg -> default ON on GK3_DEVICE && GK3_MAIN).
    gHasBwArg = false;
    gaokun::Device dev{};
    assert(gaokun::powerPlan(dev));
    assert(dev.hfi.bandwidth_count == 4u);
    assert(dev.hfi.ddr_count == 3u);
    assert(dev.hfi.ddr_wait_mask == 0x7u);
    assert(A690GmuBootBwIndex == 1u);

    uint32_t id = 0u, payload[159]{};
    size_t words = 0u;
    assert(AdrenoHfiStartupEncode(&dev.hfi, AdrenoHfiStageBandwidth, &id, payload, 159, &words) ==
           AdrenoHfiStartupSuccess);
    assert(id == 3u && words == 159u);
    assert(payload[0] == 4u && payload[1] == 1u && payload[2] == 3u &&
           payload[3] == 1u && payload[4] == 7u);
    assert(payload[23] == 0x50004u && payload[24] == 0x50000u && payload[25] == 0x500acu);
    // Row 0..3 packed at payload[31 + 8*r + c]:
    assert(payload[31 + 0] == 0x40000000u && payload[31 + 1] == 0x40000000u && payload[31 + 2] == 0x40000000u);
    assert(payload[31 + 8] == 0x60000643u && payload[31 + 9] == 0x60000d6cu && payload[31 + 10] == 0x60000008u);
    assert(payload[31 + 16] == 0x60001598u && payload[31 + 17] == 0x60002e47u && payload[31 + 18] == 0x60000008u);
    assert(payload[31 + 24] == 0x60002600u && payload[31 + 25] == 0x60003fffu && payload[31 + 26] == 0x60000008u);
    for (unsigned idx = 63u; idx < 159u; ++idx) assert(payload[idx] == 0u);

    runPowerGxCheck(1u);

    gaokun::Rsc rsc{};
    setupReadyRscAndDevice(rsc, dev);
    for (unsigned lv = 1u; lv <= 6u; ++lv) assert(gaokun::dcvsBudget(rsc, dev, lv));
    // Corrupting ddr_wait_mask must cause dcvsBudget() to fail closed!
    dev.hfi.ddr_wait_mask = 0x1u;
    assert(!gaokun::dcvsBudget(rsc, dev, 1u));
    dev.hfi.ddr_wait_mask = 0x7u;
    assert(gaokun::dcvsBudget(rsc, dev, 1u));

    // 2. Kill-switch (gk-gmu-bw=0): exact 1-row off fallback.
    gHasBwArg = true;
    gBwArgVal = 0u;
    gaokun::Device devOff{};
    assert(gaokun::powerPlan(devOff));
    assert(devOff.hfi.bandwidth_count == 1u);
    assert(devOff.hfi.ddr_count == 3u);
    assert(devOff.hfi.ddr_wait_mask == 0x1u);
    assert(A690GmuBootBwIndex == 0u);

    memset(payload, 0xa5, sizeof(payload));
    assert(AdrenoHfiStartupEncode(&devOff.hfi, AdrenoHfiStageBandwidth, &id, payload, 159, &words) ==
           AdrenoHfiStartupSuccess);
    assert(id == 3u && words == 159u);
    assert(payload[0] == 1u && payload[1] == 1u && payload[2] == 3u &&
           payload[3] == 1u && payload[4] == 1u);
    assert(payload[31 + 0] == 0x40000000u && payload[31 + 1] == 0x40000000u && payload[31 + 2] == 0x40000000u);
    for (unsigned idx = 39u; idx < 159u; ++idx) assert(payload[idx] == 0u);

    runPowerGxCheck(0u);

    setupReadyRscAndDevice(rsc, devOff);
    for (unsigned lv = 1u; lv <= 6u; ++lv) assert(gaokun::dcvsBudget(rsc, devOff, lv));

    printf("PASS real GaokunPlan + AdrenoHfiStartupEncode + A690GmuPowerGx + GaokunRsc dcvsBudget\n");
    return 0;
}
"""


DCVS_STUB_HEADERS = {
    "IOKit/IOLib.h": "#pragma once\n#include <stdint.h>\n#include <stdio.h>\nvoid IOSleep(unsigned);\n",
    "kern/clock.h": "#pragma once\n#include <stdint.h>\nenum { kMillisecondScale = 1000000 };\nuint64_t mach_absolute_time(void);\nvoid absolutetime_to_nanoseconds(uint64_t, uint64_t *);\n",
    "kern/thread.h": """#pragma once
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
kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *);
void thread_deallocate(thread_t);
void thread_terminate(thread_t);
wait_result_t assert_wait_timeout(event_t, int, uint32_t, uint32_t);
void clear_wait(thread_t, wait_result_t);
wait_result_t thread_block(thread_continue_t);
void thread_wakeup(event_t);
""",
    "kern/cpu_data.h": "#pragma once\nbool preemption_enabled(void);\nbool ml_get_interrupts_enabled(void);\n",
    "pexpert/pexpert.h": "#pragma once\n#include <stdint.h>\nbool PE_parse_boot_argn(const char *, void *, int);\n",
    "sys/sysctl.h": """#pragma once
#include <stddef.h>
#include <string.h>
struct sysctl_oid { const char *name; int (*handler)(struct sysctl_oid *, void *, int, struct sysctl_req *); };
struct sysctl_req { char *buf; size_t cap; size_t out_len; };
#define OID_AUTO 0
#define CTLTYPE_STRING 1
#define CTLFLAG_RD 2
#define CTLFLAG_LOCKED 4
static inline int SYSCTL_OUT(struct sysctl_req *req, const void *src, size_t n) {
    if (!req || !req->buf || n > req->cap) return 12;
    memcpy(req->buf, src, n);
    req->out_len = n;
    return 0;
}
#define SYSCTL_PROC(p, o, n, f, a1, a2, fn, fmt, d) \\
    static struct sysctl_oid sysctl_##p##_##n = {#n, fn}; \\
    struct sysctl_oid *gRegisteredBwOid = &sysctl_##p##_##n
""",
}

DCVS_HARNESS_CPP = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <string>
#include <utility>
#include <vector>

#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/cpu_data.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>

struct StopWorker {};
static uint64_t gNowUs = 1000000ULL;
static unsigned gBusyPctMock = 0u;
static int gTempDeciC = 450;
static std::vector<std::pair<unsigned, unsigned>> gVotes; // (perf_index, bw_index)
static unsigned gPollCount = 0u;
static void (*gOnSleep)(unsigned pollIdx, unsigned ms, unsigned wakeMask) = nullptr;

uint64_t mach_absolute_time(void) { return gNowUs; }
void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t * 1000ULL; }
bool preemption_enabled(void) { return true; }
bool ml_get_interrupts_enabled(void) { return true; }
void IOSleep(unsigned ms) { gNowUs += uint64_t(ms) * 1000ULL; }
bool PE_parse_boot_argn(const char *, void *, int) { return false; }
thread_t current_thread(void) { return nullptr; }
void thread_set_thread_name(thread_t, const char *) {}
kern_return_t kernel_thread_start(thread_continue_t, void *, thread_t *) { return KERN_SUCCESS; }
void thread_deallocate(thread_t) {}
void thread_terminate(thread_t) { throw StopWorker{}; }
void clear_wait(thread_t, wait_result_t) {}
void thread_wakeup(event_t) {}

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
struct HfiTable {
    unsigned gpu_count = 9u;
    unsigned bandwidth_count = 1u;
    unsigned ddr_count = 3u;
    uint32_t ddr_wait_mask = 1u;
    uint32_t ddr_addresses[8]{};
    HfiGpuEntry gpu[9]{};
    uint32_t ddr_data[16][8]{};
};
struct Device { A690GmuDevice gmu{}; GxState gx{}; HfiTable hfi{}; };
struct Rsc {};
struct Platform { Device *device = nullptr; Rsc rsc{}; unsigned io[8]{}; };

enum { AdrenoHfiSuccess = 0 };
static int AdrenoHfiExchange(A690GmuHfi *, unsigned cmd, const uint32_t *req, size_t n,
                             unsigned, int (*)(void *), uint32_t *, size_t, size_t *outCnt, uint32_t *err) {
    assert(cmd == 30u && n == 3u && req[0] == 1u);
    assert(req[1] >= 1u && req[1] <= 6u);
    gVotes.emplace_back(req[1], req[2]);
    if (outCnt) *outCnt = 0;
    if (err) *err = 0;
    return AdrenoHfiSuccess;
}

extern "C" {
uint32_t gk_display_submit = 1u;
bool gaokun_ifpc_active(void) { return true; }
void gaokun_ifpc_idle_tick(bool) {}
uint32_t gaokun_ifpc_sleep_cap_ms(bool) { return 0u; }
}

namespace gaokun {
static bool dcvsBudget(const Rsc &, const Device &, unsigned lv) { return lv >= 1u && lv <= 6u; }
static void publishPerfStats(unsigned, bool, unsigned, uint64_t, bool) {}
static unsigned gaokun_runtime_hz(void) { return 120u; }
namespace telemetry {
static bool accessible(const Platform &, bool = true) { return true; }
static bool word(unsigned, unsigned off, uint32_t &out) {
    if (off == 0x5000) { out = 0u; return true; }
    if (off == 0x5180) { out = 1u; return true; }
    if (off == 0x5192) { out = 0u; return true; }
    if (off == 0x50e8) { out = 0xf11u; return true; }
    out = 0u;
    return true;
}
static uint64_t gXo = 1920000ULL, gCp = 10000000ULL, gBusy = 1000000ULL, gLastReadUs = 0ULL;
} // namespace telemetry
} // namespace gaokun

#include "GaokunDcvs.h"
namespace gaokun::telemetry {
static unsigned readCounters(const Platform &, Counters &c, bool) {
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

static unsigned gLastWaitMs = 0u;
wait_result_t assert_wait_timeout(event_t, int, uint32_t ms, uint32_t) {
    gLastWaitMs = ms;
    return THREAD_WAITING;
}
wait_result_t thread_block(thread_continue_t) {
    ++gPollCount;
    gNowUs += uint64_t(gLastWaitMs ? gLastWaitMs : 36u) * 1000ULL;
    if (gOnSleep) gOnSleep(gPollCount, gLastWaitMs, 0u);
    return THREAD_TIMED_OUT;
}

using namespace gaokun;
#define GK3_DEVICE 1
#define GK3_MAIN 1
#include "GaokunDcvs.inc"

static std::string readBwSysctl() {
    char buf[160]{};
    sysctl_req req{buf, sizeof(buf), 0};
    assert(gRegisteredBwOid && gRegisteredBwOid->handler(gRegisteredBwOid, nullptr, 0, &req) == 0);
    return std::string(buf);
}

static void populateTable(HfiTable &t, bool enabled) {
    const uint8_t auxSh0[8] = {0x40, 0x54, 0x89, 0x00, 0x80, 0x00, 0x01, 0x00};
    const uint8_t auxMc0[8] = {0x40, 0x16, 0x40, 0x00, 0x20, 0x00, 0x00, 0x00};
    const uint32_t peak[9] = {0, 1804000, 6220000, 6220000, 6220000, 10944000, 10944000, 10944000, 10944000};
    assert(gaokun::gmu_bw::buildTable(t, 0x50004u, auxSh0, 0x50000u, auxMc0, 0x500acu, peak, enabled));
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const std::string mode = argv[1];
    Device dev{};
    dev.gmu.hfi.cookie = &dev.gmu;
    dev.hfi.gpu[1].hz = 270000000ULL;
    Platform plat{&dev};

    if (mode == "active_4row") {
        populateTable(dev.hfi, true);
        // Exercise real sample() entry which calls initBwTelemetry() before qualification completes.
        char rowsOut[2][96]{};
        gaokun::telemetry::Counters c0{};
        assert(gaokun::dcvs::sample(plat, rowsOut, 0u, 255u, 450, c0, gNowUs) == 2u);
        const std::string initStr = readBwSysctl();
        assert(initStr == "rows=4 cur=1 high=1 votes=0 drops=0 sh0=643/1598/2600 mc0=d6c/2e47/3fff acv=8");
        gaokun::dcvs::put(gaokun::dcvs::st.current, 1u);
        gaokun::dcvs::put(gaokun::dcvs::st.high, 1u);
        gaokun::dcvs::put(gaokun::dcvs::st.stage, gaokun::dcvs::Running);

        // Scripted workload:
        //  1..80:    95% busy + submit -> climbs through L2..L4 (bw=2) up to L6 (bw=3)
        //  81..360:  0% busy, no demand -> decays back to L1 (bw=1), then >3s Quiet drops bw -> 0!
        //  361..368: submit wakeup at L1 -> restores bw -> 1!
        //  369..390: panelOff=true while 70% busy + submit -> MUST NOT drop bw to 0!
        //  391..480: panelOff=true, 0% busy, no demand -> drops to floor & immediately bw -> 0!
        //  481..486: panelOff=false + submit -> restores bw -> 1, then st.stop=1 -> shutdown sends (1, 0)!
        static bool sawBw2 = false, sawBw3 = false, sawQuietDrop = false, sawWakeRestore = false;
        static bool sawPanelOffActiveKeptBw = false, sawPanelOffIdleDrop = false;
        gOnSleep = [](unsigned p, unsigned, unsigned) {
            if (p <= 80u) {
                gBusyPctMock = 95u;
                ++gk_display_submit;
            } else if (p <= 360u) {
                gBusyPctMock = 0u;
                if (gaokun::dcvs::get(gaokun::dcvs::gBwCurrent) == 0u &&
                    gaokun::dcvs::get(gaokun::dcvs::st.reason) == gaokun::dcvs::Quiet) {
                    sawQuietDrop = true;
                }
            } else if (p == 361u) {
                assert(sawQuietDrop);
                gBusyPctMock = 10u;
                ++gk_display_submit;
            } else if (p <= 368u) {
                if (gaokun::dcvs::get(gaokun::dcvs::gBwCurrent) >= 1u) sawWakeRestore = true;
                gBusyPctMock = 10u;
                ++gk_display_submit;
            } else if (p <= 390u) {
                gaokun_dcvs_set_panel_off(true);
                gBusyPctMock = 70u;
                ++gk_display_submit;
                if (p >= 375u && gaokun::dcvs::get(gaokun::dcvs::gBwCurrent) >= 1u)
                    sawPanelOffActiveKeptBw = true;
            } else if (p <= 480u) {
                gBusyPctMock = 0u;
                if (gaokun::dcvs::get(gaokun::dcvs::st.current) == 1u &&
                    gaokun::dcvs::get(gaokun::dcvs::gBwCurrent) == 0u) {
                    sawPanelOffIdleDrop = true;
                }
            } else if (p <= 486u) {
                assert(sawPanelOffActiveKeptBw && sawPanelOffIdleDrop);
                gaokun_dcvs_set_panel_off(false);
                gBusyPctMock = 15u;
                ++gk_display_submit;
            } else {
                gaokun::dcvs::put(gaokun::dcvs::st.stop, 1u);
            }
            for (const auto &v : gVotes) {
                if (v.second == 2u) sawBw2 = true;
                if (v.second == 3u) sawBw3 = true;
            }
        };

        try {
            gaokun::dcvs::run(&plat, THREAD_AWAKENED);
        } catch (const StopWorker &) {
        }
        assert(sawBw2 && sawBw3 && sawQuietDrop && sawWakeRestore);
        assert(sawPanelOffActiveKeptBw && sawPanelOffIdleDrop);
        // Shutdown MUST end at (floorLevel=1, bw_index=0)!
        assert(!gVotes.empty() && gVotes.back().first == 1u && gVotes.back().second == 0u);
        const std::string endStr = readBwSysctl();
        assert(endStr.find("rows=4 cur=0 high=3") != std::string::npos);
        assert(endStr.find("sh0=643/1598/2600 mc0=d6c/2e47/3fff acv=8") != std::string::npos);
        assert(gaokun::dcvs::get(gaokun::dcvs::gBwIdleDrops) >= 3u);
        printf("PASS GaokunDcvs.inc active_4row: %s\n", endStr.c_str());
        return 0;
    }

    if (mode == "killswitch_1row") {
        populateTable(dev.hfi, false);
        gaokun::dcvs::initBwTelemetry(plat);
        assert(readBwSysctl() == "rows=1 cur=0 high=0 votes=0 drops=0");
        gaokun::dcvs::put(gaokun::dcvs::st.current, 1u);
        gaokun::dcvs::put(gaokun::dcvs::st.high, 1u);
        gaokun::dcvs::put(gaokun::dcvs::st.stage, gaokun::dcvs::Running);
        gOnSleep = [](unsigned p, unsigned, unsigned) {
            if (p <= 12u) { gBusyPctMock = 95u; ++gk_display_submit; }
            else if (p <= 80u) { gBusyPctMock = 0u; }
            else { gaokun::dcvs::put(gaokun::dcvs::st.stop, 1u); }
        };
        try {
            gaokun::dcvs::run(&plat, THREAD_AWAKENED);
        } catch (const StopWorker &) {
        }
        assert(!gVotes.empty());
        for (const auto &v : gVotes) assert(v.second == 0u);
        assert(readBwSysctl() == "rows=1 cur=0 high=0 votes=0 drops=0");
        printf("PASS GaokunDcvs.inc killswitch_1row (all %zu votes had bw_index=0)\n", gVotes.size());
        return 0;
    }

    return 2;
}
"""


class GpuP1bGmuBwTest(unittest.TestCase):
    def test_real_plan_hfi_powergx_rsc_under_asan_ubsan(self):
        if not (platform_a690.KIT / "AdrenoHfiStartup.c").is_file():
            self.skipTest(".build/src not present")
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            gen = td / "gen"
            gen.mkdir()
            platform_a690.port(gen)

            # Build a harness TU that directly includes GaokunPlan.cpp with GK3_DEVICE=1 GK3_MAIN=1
            # so we test the exact static powerPlan() + AdrenoHfiStartupEncode + A690GmuPowerGx + dcvsBudget!
            plan_src = (ROOT / "gpu/native/GaokunPlan.cpp").read_text()
            # Replace #include "GaokunDesktop.h" (XNU-only) with nothing in host test, keeping GK3_DEVICE & GK3_MAIN.
            plan_src_host = plan_src.replace('#include "GaokunDesktop.h"\n', "").replace(
                "static bool powerPlan(Device &d)", "bool powerPlan(Device &d)"
            )
            wrapper = td / "plan_harness.cpp"
            wrapper.write_text(
                PLAN_HARNESS_CPP
                + "\n// --- Real GaokunPlan.cpp ---\n"
                + plan_src_host
                + "\n// --- Test assertions ---\n"
                + PLAN_WRAPPER_TAIL
            )

            # The DRV2 voter shares GaokunRsc.cpp with the GMU bandwidth check.
            # Only mock the kernel locks; keep the real HFI and RPMh definitions.
            sys.path.insert(0, str(ROOT / "tests"))
            try:
                from test_rsc_voter_integration import write_iokit_stubs
            finally:
                sys.path.pop(0)
            write_iokit_stubs(gen)
            kit = platform_a690.KIT
            mmu = platform_a690.MMU
            qcom = platform_a690.QCOM
            adreno740 = platform_a690.SRC / "Adreno740"
            gpu = ROOT / "gpu/native"

            c_sources = [
                kit / "AdrenoHfiStartup.c",
                kit / "AdrenoHfiVotes.c",
                mmu / "ArmSmmu4K.c",
                mmu / "ArmSmmu4KContext.c",
                mmu / "ArmSmmu4KProgram.c",
                mmu / "ArmSmmu4KStreams.c",
                mmu / "ArmSmmu4KAudit.c",
                mmu / "ArmSmmu4KTableMemory.c",
                qcom / "QcomMdt.c",
                qcom / "QcomRpmh.c",
                gen / "A690Gmu.c",
            ]
            cpp_sources = [
                adreno740 / "NativeAdrenoSha256.cpp",
                gpu / "GaokunRsc.cpp",
                wrapper,
            ]
            incs = [
                "-I", str(gen), "-I", str(gpu), "-I", str(kit),
                "-I", str(mmu), "-I", str(qcom), "-I", str(adreno740),
            ]
            san = [
                "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            ]
            objs = []
            for s in c_sources:
                o = td / (s.stem + ".o")
                subprocess.run(["clang", "-std=c11", *san, *incs, "-c", str(s), "-o", str(o)], check=True)
                objs.append(str(o))
            for s in cpp_sources:
                o = td / (s.stem + ".o")
                subprocess.run(
                    ["clang++", "-std=c++23", "-DGK3_DEVICE=1", "-DGK3_MAIN=1", *san, *incs, "-c", str(s), "-o", str(o)],
                    check=True,
                )
                objs.append(str(o))
            exe = td / "plan_bw_test"
            subprocess.run(["clang++", *san, *objs, "-o", str(exe)], check=True)
            res = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
            self.assertIn("PASS real GaokunPlan", res.stdout)

    def test_real_dcvs_inc_runtime_bw_scaling_and_killswitch(self):
        with tempfile.TemporaryDirectory() as tmp:
            td = Path(tmp)
            inc = td / "inc"
            for rel, content in DCVS_STUB_HEADERS.items():
                p = inc / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(content)
            harness = td / "dcvs_bw_harness.cpp"
            harness.write_text(DCVS_HARNESS_CPP)
            exe = td / "dcvs_bw_test"
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-O1", "-g",
                    "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(inc),
                    "-I", str(ROOT / "gpu/native"),
                    "-I", str(ROOT / "board/gaokun3/native"),
                    str(harness), "-o", str(exe),
                ],
                check=True,
            )
            for mode in ("active_4row", "killswitch_1row"):
                res = subprocess.run([str(exe), mode], capture_output=True, text=True, check=True)
                self.assertIn(f"PASS GaokunDcvs.inc {mode}", res.stdout)

    def test_boot_arg_whitelist_and_zero_daily_budget_delta(self):
        self.assertIn("gk-gmu-bw", device_package.EXPERIMENTS)
        self.assertEqual(device_package.options("gk-gmu-bw=0"), {"gk-gmu-bw": "0"})
        self.assertEqual(device_package.options("gk-gmu-bw=1"), {"gk-gmu-bw": "1"})
        for bad in ("gk-gmu-bw=2", "gk-gmu-bw=yes", "gk-gmu-bw=0 gk-gmu-bw=1"):
            with self.assertRaises(ValueError):
                device_package.options(bad)
        with tempfile.TemporaryDirectory() as tmp:
            old_kern = Path(tmp) / "old.macho"
            old_kern.write_bytes(b"plain-kernel-without-bw-table")
            new_kern = Path(tmp) / "new.macho"
            new_kern.write_bytes(b"\x00gk-gmu-bw\x00gaokun_gmu_bw\x00")
            # Omitted flag must not fail on older kernels.
            device_package.validate_gpu_options({}, old_kern)
            # Explicit gk-gmu-bw=0 or 1 must reject kernels missing markers and accept capable ones.
            for val in ("0", "1"):
                with self.assertRaises(ValueError):
                    device_package.validate_gpu_options({"gk-gmu-bw": val}, old_kern)
                device_package.validate_gpu_options({"gk-gmu-bw": val}, new_kern)
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text()
        self.assertNotIn("gk-gmu-bw", daily)
        profile = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()
        self.assertNotIn("gk-gmu-bw", profile)


if __name__ == "__main__":
    unittest.main()
