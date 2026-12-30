#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Integration and static audit tests for Power P1-A (GaokunRscVoter, relaxed
dcvsBudget, Iris/ScmPas refcounting, GaokunRscSysctl.c, and zero boot-arg growth).

Compiles the real gpu/native/GaokunRsc.cpp (GK3_MAIN=1) against mock DRV2 RSC
MMIO + realistic SC8280XP cmd-db image under ASan+UBSan and TSan when available.
"""
from __future__ import annotations

import json
from pathlib import Path
import struct
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
RSC_CPP = (ROOT / "gpu/native/GaokunRsc.cpp").read_text()
RSC_H = (ROOT / "gpu/native/GaokunRsc.h").read_text()
DESKTOP_CPP = (ROOT / "gpu/native/GaokunDesktop.cpp").read_text()
VIDEO_CPP = (ROOT / "board/gaokun3/native/GaokunVideo.cpp").read_text()
VIDEOBOOT_CPP = (ROOT / "board/gaokun3/native/GaokunVideoBoot.cpp").read_text()
SESSION_CPP = (ROOT / "board/gaokun3/native/GaokunSession.cpp").read_text()
SYSCTL_C = (ROOT / "board/gaokun3/native/GaokunRscSysctl.c").read_text()
DEVICE_PY = (ROOT / "tools/_lib/device.py").read_text()
DEVICE_PKG_PY = (ROOT / "tools/_lib/device_package.py").read_text()
KERNEL_BOARD_PY = (ROOT / "tools/_lib/kernel_board.py").read_text()
PROFILE_DEF = (ROOT / "board/gaokun3/native/GaokunProfile.def").read_text()

# Minimal self-contained Profile.inc / RawDb.inc / QcomRpmh / IOKit stubs so this
# unittest runs even in a clean checkout without .build/ populated.
HARNESS_CPP = r"""
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

#include "GaokunRsc.h"
#include "GaokunRscVoter.h"
#include "GaokunGmuBw.h"
#include "Profile.inc"
#include "GaokunTouchStats.h"

namespace gaokun {
bool verifyCmdDb(const uint8_t *data, size_t bytes) {
    if (!data || bytes < 144) return false;
    uint32_t magic = 0;
    memcpy(&magic, data + 4, 4);
    return magic == QCOM_CMD_DB_MAGIC;
}
} // namespace gaokun

struct MockRsc {
    static constexpr size_t kSize = 65536;
    uint32_t regs[kSize / 4]{};
    std::mutex ioMtx;
    std::atomic<int> injectWaitCmpl{-1};
    std::atomic<int> injectMissingCompl{-1};
    std::atomic<int> injectSendNonIdle{-1};
    std::atomic<int> injectPostMaskDrift{-1};
    std::atomic<unsigned> txCount{0};
    struct Record { uint32_t addr[3]; uint32_t data[3]; };
    std::vector<Record> records;

    MockRsc() {
        regs[0] = 0x20400u;     // DRV_ID v2.4
        regs[3] = 0x800c8104u;  // DRV_PRNT_CHLD_CONFIG
        // TCS0 & TCS1 idle
        const auto l = qcom_rsc_layout(0x20400u);
        for (unsigned t = 0; t < 2; ++t) {
            regs[(0xd00u + t * l.tcs_stride + l.status) / 4u] = 1u;
        }
    }

    static int rd(void *c, size_t off, uint32_t *out) {
        auto &m = *static_cast<MockRsc *>(c);
        std::lock_guard<std::mutex> g(m.ioMtx);
        if ((off & 3u) || off >= kSize) return -1;
        const auto l = qcom_rsc_layout(0x20400u);
        if (off == 0xd00u + l.wait_for_cmpl && m.injectWaitCmpl.load() == 0) {
            m.injectWaitCmpl.store(-1);
            *out = 1u; // stale wait_for_cmpl -> -60
            return 0;
        }
        if (off == 0xd00u) {
            int st = m.injectPostMaskDrift.load();
            if (st == 1) {
                m.injectPostMaskDrift.store(2); // let send() verify=true read succeed
            } else if (st == 2) {
                m.injectPostMaskDrift.store(-1);
                *out = m.regs[0xd00u / 4u] ^ 2u; // drift applyVotesLocked() post-check -> -61
                return 0;
            }
        }
        *out = m.regs[off / 4u];
        return 0;
    }

    static int wr(void *c, size_t off, uint32_t val) {
        auto &m = *static_cast<MockRsc *>(c);
        std::lock_guard<std::mutex> g(m.ioMtx);
        if ((off & 3u) || off >= kSize) return -1;
        const auto l = qcom_rsc_layout(0x20400u);
        if (off == 0xd00u + l.irq_clear) {
            m.regs[(0xd00u + l.irq_status) / 4u] &= ~val;
            return 0;
        }
        m.regs[off / 4u] = val;
        // Trigger on slot 0 (CONTROL_ACTIVE_MODE | CONTROL_TRIGGER)
        if (off == 0xd00u + l.control && val == ((1u << 16) | (1u << 24))) {
            Record r{};
            const bool dropCompl = (m.injectMissingCompl.exchange(-1) == 0);
            for (unsigned i = 0; i < 3; ++i) {
                const size_t cmd = 0xd00u + i * l.cmd_stride;
                r.addr[i] = m.regs[(cmd + l.cmd_addr) / 4u];
                r.data[i] = m.regs[(cmd + l.cmd_data) / 4u];
                m.regs[(cmd + l.cmd_data + 4u) / 4u] = dropCompl ? (1u << 16) : ((1u << 16) | (1u << 8));
            }
            m.records.push_back(r);
            m.txCount.fetch_add(1u, std::memory_order_relaxed);
            m.regs[(0xd00u + l.irq_status) / 4u] |= 1u;
            m.regs[(0xd00u + l.status) / 4u] = 1u;
        }
        if (off == 0xd00u + l.cmd_enable && val == 0u && m.injectSendNonIdle.exchange(-1) == 0) {
            m.regs[(0xd00u + l.status) / 4u] = 0u; // non-idle inside send() -> -55
        }
        if (off == 0xd00u && val == 0u && m.injectPostMaskDrift.load() == 0) {
            m.injectPostMaskDrift.store(1); // arm -61 on post-loop tcsBase read
        }
        return 0;
    }

    static int bar(void *) { return 0; }
};

struct HealthCtx {
    std::atomic<int> bad{0};
    std::atomic<uint64_t> us{1000};
};

static int healthyFn(void *c) { return static_cast<HealthCtx *>(c)->bad.load(); }
static int nowUsFn(void *c, uint64_t *out) {
    *out = static_cast<HealthCtx *>(c)->us.fetch_add(5);
    return 0;
}
static int waitUsFn(void *, unsigned) { return 0; }

// Build a valid cmd-db binary containing mmcx.lvl, CN1, MM1, and 7 cover LDOs.
static std::vector<uint8_t> buildCmdDb() {
    std::vector<uint8_t> db(0x20000u, 0u);
    auto put16 = [&](size_t off, uint16_t v) { memcpy(&db[off], &v, 2); };
    auto put32 = [&](size_t off, uint32_t v) { memcpy(&db[off], &v, 4); };

    put32(0, 1u);
    put32(4, QCOM_CMD_DB_MAGIC);

    // 3 slave sections: slave 3 (ARC: mmcx.lvl), slave 4 (VRM: 7 cover LDOs), slave 5 (BCM: CN1, MM1).
    size_t hdrCursor = 0; // relative to data area at byte 144
    size_t auxCursor = 0x2000;

    auto writeEntry = [&](size_t &hc, const char *name, uint32_t addr, const uint8_t *aux, uint16_t auxLen) {
        size_t base = 144 + hc;
        for (size_t i = 0; i < 8 && name[i]; ++i) db[base + i] = uint8_t(name[i]);
        put32(base + 16, addr);
        put16(base + 20, auxLen);
        put16(base + 22, uint16_t(auxCursor));
        if (aux && auxLen) {
            memcpy(&db[144 + auxCursor], aux, auxLen);
            auxCursor = (auxCursor + auxLen + 7u) & ~size_t(7u);
        }
        hc += 24;
    };

    // Slave record 0: slave_id=3 (ARC), 1 entry (mmcx.lvl)
    put16(8 + 0, 3u);
    put16(8 + 2, uint16_t(hdrCursor));
    put16(8 + 4, 0u);
    put16(8 + 6, 1u);
    const uint16_t mmcxLvls[16] = {0, 16, 64, 128, 192, 256, 384, 416, 0};
    writeEntry(hdrCursor, "mmcx.lvl", 0x30020u, reinterpret_cast<const uint8_t *>(mmcxLvls), 32);

    // Slave record 1: slave_id=4 (VRM), 7 cover LDO entries
    put16(8 + 16 + 0, 4u);
    put16(8 + 16 + 2, uint16_t(hdrCursor));
    put16(8 + 16 + 4, 0u);
    put16(8 + 16 + 6, 7u);
    const char *ldos[7] = {"ldod10", "ldoc8", "ldod2", "ldob1", "ldod8", "ldoc1", "ldod7"};
    for (unsigned i = 0; i < 7; ++i)
        writeEntry(hdrCursor, ldos[i], 0x40100u + i * 0x10u, nullptr, 0);

    // Slave record 2: slave_id=5 (BCM), 2 entries (CN1 vcd=10, MM1 vcd=11)
    put16(8 + 32 + 0, 5u);
    put16(8 + 32 + 2, uint16_t(hdrCursor));
    put16(8 + 32 + 4, 0u);
    put16(8 + 32 + 6, 2u);
    const uint8_t cn1Aux[8] = {0xe0, 0x22, 0x02, 0x00, 0x04, 0x00, 10, 0};
    const uint8_t mm1Aux[8] = {0x40, 0x16, 0x40, 0x00, 0x20, 0x00, 11, 0};
    writeEntry(hdrCursor, "CN1", 0x50040u, cn1Aux, 8);
    writeEntry(hdrCursor, "MM1", 0x50050u, mm1Aux, 8);

    return db;
}

int main() {
    using namespace gaokun;
    MockRsc hw{};
    HealthCtx health{};
    auto db = buildCmdDb();

    Rsc rsc{};
    rsc.lease.exclusive = true;
    rsc.lease.known = true;
    rsc.lease.tcs = 0u;
    rsc.lease.drvId = 0x20400u;
    rsc.lease.cx = 8u;
    rsc.lease.mx = 9u;
    rsc.lease.gfx = 0u;
    rsc.lease.average[0] = rsc.lease.peak[0] = 0x3fffu;
    rsc.lease.average[1] = rsc.lease.peak[1] = 0x3fffu;
    rsc.lease.peak[2] = 8u;
    rsc.io = {&hw, MockRsc::kSize, MockRsc::rd, nullptr, MockRsc::wr, nullptr, MockRsc::bar};
    rsc.cookie = &health;
    rsc.healthy = healthyFn;
    rsc.nowUs = nowUsFn;
    rsc.waitUs = waitUsFn;

    Device dev{};
    dev.lease.cmdDb = {db.data(), db.size()};
    dev.request.gfx_index = 1u;
    dev.request.cx_index = 2u;
    dev.request.mx_index = 2u;
    dev.request.gpu_hz = 270000000ULL;
    dev.request.gmu_hz = 200000000ULL;
    dev.request.peak_kbps = 1804000u;
    dev.request.bcm[0] = {0x50000u, 3436u};
    dev.request.bcm[1] = {0x50004u, 1603u};
    dev.request.bcm[2] = {0x500acu, 8u};
    dev.hfi.gpu_count = 9u;
    // Use the real table builder and board data for both the rollback and live modes.
    auto bandwidth = [&](bool enabled) {
        assert(gmu_bw::buildTable(dev.hfi, SH0, aux_SH0, MC0, aux_MC0, ACV, gpu_peak, enabled));
    };
    bandwidth(false);
    dev.gmu.startup.completed = 1u;
    dev.start.protocol.acknowledged_stages = 0xc6u;
    // Populate levels 1..6 matching board/a690-live.json corners
    const uint64_t hz[7] = {0, 270000000ULL, 410000000ULL, 500000000ULL, 547000000ULL, 606000000ULL, 640000000ULL};
    const uint32_t lvl[7] = {0, 64, 128, 192, 224, 256, 320};
    const uint32_t pri[7] = {0, 1, 2, 3, 4, 5, 6};
    const uint32_t sec[7] = {0, 2, 2, 3, 4, 5, 6};
    for (unsigned i = 1; i <= 6; ++i) {
        dev.hfi.gpu[i].hz = hz[i];
        dev.hfi.gpu[i].vote = (lvl[i] << 16) | (sec[i] << 8) | pri[i];
    }

    // Boot-time voteRsc (Rails + Bandwidth + SCM PAS)
    assert(voteRsc(rsc, Vote::Rails, dev.request, dev.grant) == 0);
    assert(voteRsc(rsc, Vote::Bandwidth, dev.request, dev.grant) == 0);
    assert(rsc.confirmed == 9u && rsc.stage == Rsc::Ready);
    assert(dcvsBudget(rsc, dev, 1u) && dcvsBudget(rsc, dev, 6u));

    assert(dev.hfi.bandwidth_count == 1);
    bandwidth(true);
    assert(dev.hfi.bandwidth_count == 4 && dcvsBudget(rsc, dev, 6u));
    dev.hfi.ddr_wait_mask = 1;
    assert(!dcvsBudget(rsc, dev, 6u));
    bandwidth(true);

    // Initialize GaokunRscVoter at stepMask=0 (0 extra TCS batches)
    hw.records.clear();
    assert(initRscVoter(rsc, dev, 0u, 120u) == 0);
    assert(hw.records.empty());
    assert(getUncoreStepMask() == 0u);

    // Step 1..4 via setUncoreStepMask: relaxed dcvsBudget MUST stay true at every stage!
    assert(setUncoreStepMask(rsc, dev, rsc::kStepMmcx) == 0);
    assert(hw.records.size() == 1u);
    assert(hw.records[0].addr[0] == 0x50040u && hw.records[0].data[0] == 0x40000000u); // CN1=0
    assert(hw.records[0].addr[1] == 0x50050u && hw.records[0].data[1] == 0x40000000u); // MM1=0
    assert(hw.records[0].addr[2] == 0x30020u && hw.records[0].data[2] == 4u);          // MMCX=SVS_L1
    assert(dcvsBudget(rsc, dev, 1u) && dcvsBudget(rsc, dev, 6u));

    // When Step 2 (kStepMc0Sh0) is OFF, notifyPanelHz updates lastPanelHz with 0 TCS batches.
    hw.records.clear();
    assert(notifyPanelHz(rsc, dev, 120u) == 0);
    assert(notifyPanelHz(rsc, dev, 60u) == 0);
    assert(hw.records.empty());

    rsc::UncoreDemand quiet{};
    quiet.nowUs = 0ULL;
    quiet.panelHz = 60u;
    quiet.perfValid = true;
    quiet.eKHz = 300000u;
    quiet.pKHz = 825600u;
    quiet.l3KHz = 960000u;
    quiet.gpuLevel = 1u;
    quiet.gpuIfpcActive = true;
    quiet.gpuOobHeld = false;
    assert(updateUncoreDemand(rsc, dev, quiet) == 0);
    assert(setUncoreStepMask(rsc, dev, rsc::kStepMmcx | rsc::kStepMc0Sh0 | rsc::kStepCxSn | rsc::kStepMx) == 0);
    assert(dcvsBudget(rsc, dev, 1u) && dcvsBudget(rsc, dev, 6u));

    // Immediate 60 -> 120 -> 60 Hz display refresh notification independent of DCVS ticks:
    // MUST raise MC0 immediately from 3277 (60 Hz) to 5580 (120 Hz), stay pinned across
    // mid-switch stale gaokun_runtime_hz()==60 DCVS polls, drop on notifyPanelHz(60), and
    // unpin cleanly once DCVS observes 120 Hz after switch completion.
    {
        char hzBuf[512]{};
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "mc0=235/3277 ") != nullptr && strstr(hzBuf, "hz=60 ") != nullptr);
        hw.records.clear();
        assert(notifyPanelHz(rsc, dev, 120u) == 0);
        assert(hw.records.size() == 1u && hw.records[0].addr[0] == 0x50000u);
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "mc0=469/5580 ") != nullptr && strstr(hzBuf, "hz=120 ") != nullptr);
        assert(dcvsBudget(rsc, dev, 1u) && dcvsBudget(rsc, dev, 6u));
        // Mid-switch DCVS tick still reads gaokun_runtime_hz() == 60 -> MUST NOT drop MC0!
        hw.records.clear();
        assert(updateUncoreDemand(rsc, dev, quiet) == 0);
        assert(hw.records.empty());
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "mc0=469/5580 ") != nullptr && strstr(hzBuf, "hz=120 ") != nullptr);
        // Explicit 60 Hz completion/rollback clears pin and lowers MC0 to 60 Hz floor.
        hw.records.clear();
        assert(notifyPanelHz(rsc, dev, 60u) == 0);
        assert(hw.records.size() == 1u && hw.records[0].addr[0] == 0x50000u);
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "mc0=235/3277 ") != nullptr && strstr(hzBuf, "hz=60 ") != nullptr);
        // Second 60 -> 120 switch: observing panelHz==120 in updateDemand releases the pin.
        assert(notifyPanelHz(rsc, dev, 120u) == 0);
        rsc::UncoreDemand quiet120 = quiet;
        quiet120.panelHz = 120u;
        hw.records.clear();
        assert(updateUncoreDemand(rsc, dev, quiet120) == 0);
        assert(hw.records.empty());
        // Pin is now released, so a subsequent 60 Hz demand drops cleanly back to 3277.
        hw.records.clear();
        assert(updateUncoreDemand(rsc, dev, quiet) == 0);
        assert(hw.records.size() == 1u && hw.records[0].addr[0] == 0x50000u);
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "mc0=235/3277 ") != nullptr && strstr(hzBuf, "hz=60 ") != nullptr);
    }

    // Revert to Stage 0 (full boot envelope), then jump 0x0 -> 0xf atomically
    // with supplied quiet UncoreDemand (verifies setUncoreStepMask(..., &demand) overload).
    assert(setUncoreStepMask(rsc, dev, 0u) == 0);
    assert(getUncoreStepMask() == 0u);
    hw.records.clear();
    assert(setUncoreStepMask(rsc, dev,
                             rsc::kStepMmcx | rsc::kStepMc0Sh0 | rsc::kStepCxSn | rsc::kStepMx,
                             &quiet) == 0);
    assert(getUncoreStepMask() == 0xfu);
    assert(!hw.records.empty());
    assert(dcvsBudget(rsc, dev, 1u) && dcvsBudget(rsc, dev, 6u));
    {
        char statusBuf[512]{};
        const int len = formatRscStatus(statusBuf, sizeof(statusBuf));
        assert(len > 0 && len < 400);
        assert(strstr(statusBuf, "mask=f ") != nullptr && strstr(statusBuf, "hz=60 ") != nullptr);
    }

    // PR #155 review regression: injected TCS failure (-60) on 60->120 Hz upshift at
    // mask=0xf MUST:
    //   1) return -60 with fault=1, hz=60 (rolled back), mc0=235/3277, pin cleared;
    //   2) cause both runtime (applyRuntimeRate) and first-time (gaokun_refresh_idle)
    //      callers to abort BEFORE any DPU/DSI write, preserve 60 Hz, and finish request;
    //   3) allow clean retry once fault clears -> fault=0, hz=120, mc0=469/5580;
    //   4) retain high bandwidth (469/5580) on unconfirmed downshift (applied==0).
    {
        char hzBuf[512]{};
        // (1) Runtime 60->120 Hz switch with injected wait_for_cmpl failure (-60):
        GaokunRuntimeRate rt{};
        rt.enable();
        assert(rt.hz() == 60u && rt.request(120u));
        const unsigned next = rt.claim(false);
        assert(next == 120u);
        unsigned dpuWrites = 0u;
        hw.injectWaitCmpl.store(0);
        const int rc = notifyPanelHz(rsc, dev, 120u);
        assert(rc == -60);
        if (rc != 0) {
            rt.complete(60u, 7u); // mirrors applyRuntimeRate abort path
        } else {
            ++dpuWrites;
        }
        assert(dpuWrites == 0u);
        assert(rt.hz() == 60u && !rt.pending() && rt.last == 7u);
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "fault=1 ") != nullptr && strstr(hzBuf, "last=-60") != nullptr &&
               strstr(hzBuf, "mc0=235/3277 ") != nullptr && strstr(hzBuf, "hz=60 ") != nullptr);
        assert(!dcvsBudget(rsc, dev, 1u));
        // Prove pre-upshift pin was cleared: quiet 60 Hz demand poll does NOT push 120 Hz!
        hw.records.clear();
        assert(updateUncoreDemand(rsc, dev, quiet) == 0);
        assert(hw.records.empty());
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "mc0=235/3277 ") != nullptr && strstr(hzBuf, "hz=60 ") != nullptr);

        // (2) First-time handoff (gaokun_refresh_idle) with injected failure (-60):
        GaokunPanelHandoff ho{};
        assert(ho.request(true) && ho.claim(0, false));
        hw.injectWaitCmpl.store(0);
        const int rcHo = notifyPanelHz(rsc, dev, 120u);
        assert(rcHo == -60);
        if (rcHo != 0) {
            ho.finish(true); // mirrors gaokun_refresh_idle abort path (0 DPU writes, known 60 Hz)
        } else {
            ++dpuWrites;
        }
        assert(dpuWrites == 0u && ho.done() && ho.verified);
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "fault=1 ") != nullptr && strstr(hzBuf, "mc0=235/3277 ") != nullptr &&
               strstr(hzBuf, "hz=60 ") != nullptr);

        // (3) Clean retry on runtime 60->120 Hz succeeds, clears fault, commits 469/5580:
        assert(rt.request(120u) && rt.claim(false) == 120u);
        hw.records.clear();
        assert(notifyPanelHz(rsc, dev, 120u) == 0);
        ++dpuWrites;
        rt.complete(120u, 0u);
        assert(dpuWrites == 1u && rt.hz() == 120u && !rt.pending());
        assert(hw.records.size() == 1u && hw.records[0].addr[0] == 0x50000u);
        assert(dcvsBudget(rsc, dev, 1u) && dcvsBudget(rsc, dev, 6u));
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "fault=0 ") != nullptr && strstr(hzBuf, "mc0=469/5580 ") != nullptr &&
               strstr(hzBuf, "hz=120 ") != nullptr);

        // (4) Unconfirmed downshift (applied == 0) MUST NOT call notifyPanelHz(60u), retaining 469/5580:
        assert(rt.request(60u) && rt.claim(false) == 60u);
        const unsigned applied = 0u; // unverified rollback
        rt.complete(applied, 3u);
        hw.records.clear();
        if (applied == 60u) assert(notifyPanelHz(rsc, dev, 60u) == 0);
        assert(hw.records.empty());
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "mc0=469/5580 ") != nullptr && strstr(hzBuf, "hz=120 ") != nullptr);

        // Restore clean 60 Hz quiet state for the remaining tests below.
        assert(notifyPanelHz(rsc, dev, 60u) == 0);
        assert(formatRscStatus(hzBuf, sizeof(hzBuf)) > 0);
        assert(strstr(hzBuf, "mc0=235/3277 ") != nullptr && strstr(hzBuf, "hz=60 ") != nullptr);
    }

    // Error-path lock-release proofs: inject -60, -52, -61 and verify ZERO lock leak!
    hw.injectWaitCmpl.store(0);
    assert(acquireVideoRails(rsc, dev) == -60);
    // Failed acquire MUST roll back irisRefCount AND release gDrv2Lock!
    char buf[512]{};
    assert(formatRscStatus(buf, sizeof(buf)) > 0);
    assert(strstr(buf, "iris=0 ") != nullptr);
    assert(!dcvsBudget(rsc, dev, 1u)); // faulted -> fail closed

    // Recover on clean acquire!
    assert(acquireVideoRails(rsc, dev) == 0);
    assert(dcvsBudget(rsc, dev, 1u));
    assert(formatRscStatus(buf, sizeof(buf)) > 0);
    assert(strstr(buf, "iris=1 ") != nullptr && strstr(buf, "mmcx=7 ") != nullptr);

    // Concurrent second Iris acquire (e.g. encode alongside decode): 1 -> 2 -> 1 -> 0
    assert(acquireVideoRails(rsc, dev) == 0);
    assert(formatRscStatus(buf, sizeof(buf)) > 0 && strstr(buf, "iris=2 ") != nullptr);
    assert(releaseVideoRails(rsc, dev) == 0);
    assert(formatRscStatus(buf, sizeof(buf)) > 0 && strstr(buf, "iris=1 ") != nullptr &&
           strstr(buf, "mmcx=7 ") != nullptr);
    assert(releaseVideoRails(rsc, dev) == 0);
    assert(formatRscStatus(buf, sizeof(buf)) > 0 && strstr(buf, "iris=0 ") != nullptr &&
           strstr(buf, "mmcx=4 ") != nullptr);

    auto resetMockIdle = [&]() {
        std::lock_guard<std::mutex> g(hw.ioMtx);
        const auto l = qcom_rsc_layout(0x20400u);
        hw.regs[0xd00u / 4u] = 0u;
        hw.regs[(0xd00u + l.irq_status) / 4u] = 0u;
        for (unsigned t = 0; t < 2; ++t) {
            const size_t b = 0xd00u + t * l.tcs_stride;
            hw.regs[(b + l.status) / 4u] = 1u;
            hw.regs[(b + l.cmd_enable) / 4u] = 0u;
            hw.regs[(b + l.control) / 4u] = 0u;
            hw.regs[(b + l.wait_for_cmpl) / 4u] = 0u;
        }
    };

    // Inject -52 (missing COMPL), -55 (send non-idle), and -61 (post-check mismatch) -> zero lock leak!
    hw.injectMissingCompl.store(0);
    assert(voteCoverRails(rsc, dev.lease.cmdDb) == -52);
    resetMockIdle();
    hw.injectSendNonIdle.store(0);
    assert(voteCoverRails(rsc, dev.lease.cmdDb) == -55);
    resetMockIdle();
    hw.injectPostMaskDrift.store(0);
    assert(acquireVideoRails(rsc, dev) == -61);
    assert(releaseVideoRails(rsc, dev) == -4); // failed acquire rolled back irisRefCount to 0!
    resetMockIdle();
    assert(voteCoverRails(rsc, dev.lease.cmdDb) == 0);
    assert(acquireVideoRails(rsc, dev) == 0);
    assert(releaseVideoRails(rsc, dev) == 0);

    // Multi-threaded contention stress on REAL GaokunRsc.cpp (ZERO -62 contention errors!).
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            for (int i = 0; i < 40; ++i) {
                if (t == 0) {
                    assert(acquireVideoRails(rsc, dev) == 0);
                    assert(releaseVideoRails(rsc, dev) == 0);
                } else if (t == 1) {
                    assert(acquireScmPasRails(rsc, dev) == 0);
                    assert(releaseScmPasRails(rsc, dev) == 0);
                } else if (t == 2) {
                    assert(voteCoverRails(rsc, dev.lease.cmdDb) == 0);
                } else {
                    rsc::UncoreDemand d = quiet;
                    d.nowUs = uint64_t(i + 1) * 600000ULL;
                    d.panelHz = (i & 1) ? 60u : 120u;
                    d.pKHz = (i & 2) ? 2500000u : 825600u;
                    assert(updateUncoreDemand(rsc, dev, d) == 0);
                }
            }
        });
    }
    for (auto &w : workers) w.join();
    assert(formatRscStatus(buf, sizeof(buf)) > 0);
    assert(strstr(buf, "iris=0 pas=0 ") != nullptr && strstr(buf, "fault=0 ") != nullptr);
    printf("PASS real GaokunRsc.cpp integration (%u TCS batches, 0 -62 drops)\n",
           hw.txCount.load());
    return 0;
}
"""


def write_stubs(work: Path) -> None:
    a690 = json.loads((ROOT / "board/a690-live.json").read_text())
    db = a690["cmd_db"]
    g = a690["soc@0/gpu@3d00000"]
    m = a690["soc@0/gmu@3d6a000"]

    lines = ["namespace gaokun {"]
    lines.append("static constexpr uint64_t gpu_hz[] = {0," + ",".join(str(p[0]) for p in g["opp"]) + "};")
    lines.append("static constexpr uint32_t gpu_level[] = {0," + ",".join(str(p[1]) for p in g["opp"]) + "};")
    lines.append("static constexpr uint32_t gpu_peak[] = {0," + ",".join(str(p[2]) for p in g["opp"]) + "};")
    lines.append("static constexpr uint64_t gmu_hz[] = {0," + ",".join(str(p[0]) for p in m["opp"]) + "};")
    for name in ("gfx.lvl", "mx.lvl", "cx.lvl"):
        short = name.split(".")[0]
        aux = bytes.fromhex(db[name]["aux_hex"])
        cnt = next((i for i in range(1, 16) if not any(aux[2 * i :])), 16)
        lines.append(f"static constexpr uint8_t {short}[] = {{{','.join(map(str, aux))}}};")
        lines.append(f"static constexpr unsigned {short}Count={cnt}, {short}Address={db[name]['address']};")
    for name in ("MC0", "SH0", "ACV", "SN0", "SN4", "CE0", "CN0"):
        lines.append(f"static constexpr uint32_t {name}=0x{db[name]['address']:x};")
    for name in ("SH0", "MC0"):
        aux = bytes.fromhex(db[name]["aux_hex"])
        lines.append(f"static constexpr uint8_t aux_{name}[] = {{{','.join(map(str, aux))}}};")
    lines.append("}")
    (work / "Profile.inc").write_text("\n".join(lines) + "\n")

    # Minimal RawDb.inc (matching gpb_cmd_db_find contract used by GaokunRsc.cpp)
    (work / "RawDb.inc").write_text(r"""
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#define GPB_CMD_DB_BYTES 0x20000u
typedef struct {
    uint32_t slave;
    uint32_t address;
    uint16_t aux_bytes;
    uint8_t aux[32];
} gpb_cmd_db_entry;
static inline uint16_t gpb_le16(const uint8_t *p) { return uint16_t(p[0] | (uint16_t(p[1]) << 8)); }
static inline uint32_t gpb_le32(const uint8_t *p) { return uint32_t(gpb_le16(p)) | (uint32_t(gpb_le16(p + 2)) << 16); }
static inline int gpb_cmd_db_find(const uint8_t *db, size_t bytes, const char *name, gpb_cmd_db_entry *out) {
    if (!db || bytes < 144 || !name || !out || gpb_le32(db + 4) != 0x0c0330dbu) return -1;
    char id[8] = {0};
    for (unsigned i = 0; i < 8 && name[i]; ++i) id[i] = name[i];
    for (unsigned s = 0; s < 8; ++s) {
        const uint8_t *sl = db + 8 + 16 * s;
        const uint16_t sid = gpb_le16(sl);
        if (!sid) break;
        const uint16_t hoff = gpb_le16(sl + 2);
        const uint16_t cnt = gpb_le16(sl + 6);
        for (uint16_t i = 0; i < cnt; ++i) {
            const size_t off = 144u + hoff + 24u * i;
            if (off + 24u > bytes) return -1;
            if (!memcmp(db + off, id, 8)) {
                memset(out, 0, sizeof(*out));
                out->slave = sid;
                out->address = gpb_le32(db + off + 16);
                out->aux_bytes = gpb_le16(db + off + 20);
                const uint16_t aoff = gpb_le16(db + off + 22);
                if (out->aux_bytes > 32 || 144u + aoff + out->aux_bytes > bytes) return -1;
                if (out->aux_bytes) memcpy(out->aux, db + 144u + aoff, out->aux_bytes);
                return 0;
            }
        }
    }
    return 1;
}
""")

    # Minimal QcomRpmh.h + QcomRpmh.c matching upstream contract
    (work / "QcomRpmh.h").write_text(r"""
#pragma once
#include <stddef.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
#define QCOM_CMD_DB_MAGIC 0x0c0330dbu
#define QCOM_RPMH_MAX_LEVELS 16u
typedef struct { uint32_t address; uint16_t levels[QCOM_RPMH_MAX_LEVELS]; unsigned level_count; } QcomRpmhResource;
typedef struct { uint32_t offset, value; } QcomRpmhWrite;
typedef struct { uint32_t tcs_stride, cmd_stride, irq_status, irq_clear, wait_for_cmpl, control, status, cmd_enable, cmd_msgid, cmd_addr, cmd_data; } QcomRscLayout;
int qcom_cmd_db_find(const uint8_t *db, size_t bytes, const char *name, QcomRpmhResource *out);
int qcom_rpmh_level_index(const QcomRpmhResource *r, uint32_t level, uint32_t *index);
QcomRscLayout qcom_rsc_layout(uint32_t drv_id);
unsigned qcom_rpmh_active_request(const QcomRscLayout *l, unsigned tcs, const uint32_t *addresses, const uint32_t *values, unsigned count, QcomRpmhWrite *writes, unsigned capacity);
unsigned qcom_rpmh_finish(const QcomRscLayout *l, unsigned tcs, QcomRpmhWrite *writes, unsigned capacity);
#ifdef __cplusplus
}
#endif
""")

    (work / "QcomRpmh.c").write_text(r"""
#include "QcomRpmh.h"
#include <string.h>
static uint16_t le16(const uint8_t *p) { return (uint16_t)(p[0] | ((uint16_t)p[1] << 8)); }
static uint32_t le32(const uint8_t *p) { return (uint32_t)le16(p) | ((uint32_t)le16(p + 2) << 16); }
int qcom_cmd_db_find(const uint8_t *db, size_t bytes, const char *name, QcomRpmhResource *out) {
    if (!db || bytes < 144 || !name || !out || le32(db + 4) != QCOM_CMD_DB_MAGIC) return -1;
    char id[8] = {0};
    for (unsigned i = 0; i < 8 && name[i]; ++i) id[i] = name[i];
    for (unsigned s = 0; s < 8; ++s) {
        const uint8_t *sl = db + 8 + 16 * s;
        if (!le16(sl)) break;
        const uint16_t hoff = le16(sl + 2), cnt = le16(sl + 6);
        for (uint16_t i = 0; i < cnt; ++i) {
            const size_t off = 144u + hoff + 24u * i;
            if (off + 24u > bytes) return -1;
            if (!memcmp(db + off, id, 8)) {
                memset(out, 0, sizeof(*out));
                out->address = le32(db + off + 16);
                const uint16_t alen = le16(db + off + 20), aoff = le16(db + off + 22);
                for (unsigned k = 0; k < QCOM_RPMH_MAX_LEVELS && 2 * k + 2 <= alen; ++k) {
                    const uint16_t lv = le16(db + 144u + aoff + 2 * k);
                    if (k > 0 && lv == 0) break;
                    out->levels[out->level_count++] = lv;
                }
                return 0;
            }
        }
    }
    return -2;
}
int qcom_rpmh_level_index(const QcomRpmhResource *r, uint32_t level, uint32_t *index) {
    if (!r || !index || !r->level_count) return -5;
    if (!level) { *index = 0; return 0; }
    for (unsigned i = 0; i < r->level_count; ++i)
        if (r->levels[i] >= level) { *index = i; return 0; }
    *index = r->level_count - 1u;
    return 0;
}
QcomRscLayout qcom_rsc_layout(uint32_t drv_id) {
    if (((drv_id >> 16) & 0xff) >= 3)
        return (QcomRscLayout){672, 24, 0x04, 0x08, 0x20, 0x24, 0x28, 0x2c, 0x34, 0x38, 0x3c};
    return (QcomRscLayout){672, 20, 0x04, 0x08, 0x10, 0x14, 0x18, 0x1c, 0x30, 0x34, 0x38};
}
unsigned qcom_rpmh_active_request(const QcomRscLayout *l, unsigned tcs, const uint32_t *addresses, const uint32_t *values, unsigned count, QcomRpmhWrite *w, unsigned capacity) {
    if (!count || count > 4 || capacity < 3 * count + 6) return 0;
    const uint32_t base = l->tcs_stride * tcs;
    unsigned n = 0;
    w[n++] = (QcomRpmhWrite){base + l->control, 0};
    w[n++] = (QcomRpmhWrite){l->irq_clear, 1u << tcs};
    for (unsigned c = 0; c < count; ++c) {
        const uint32_t cmd = base + l->cmd_stride * c;
        w[n++] = (QcomRpmhWrite){cmd + l->cmd_msgid, 8u | (1u << 8) | (1u << 16)};
        w[n++] = (QcomRpmhWrite){cmd + l->cmd_addr, addresses[c]};
        w[n++] = (QcomRpmhWrite){cmd + l->cmd_data, values[c]};
    }
    const uint32_t mask = (1u << count) - 1u;
    w[n++] = (QcomRpmhWrite){base + l->wait_for_cmpl, mask};
    w[n++] = (QcomRpmhWrite){base + l->cmd_enable, mask};
    w[n++] = (QcomRpmhWrite){base + l->control, 1u << 16};
    w[n++] = (QcomRpmhWrite){base + l->control, (1u << 16) | (1u << 24)};
    return n;
}
unsigned qcom_rpmh_finish(const QcomRscLayout *l, unsigned tcs, QcomRpmhWrite *w, unsigned capacity) {
    if (capacity < 3) return 0;
    const uint32_t base = l->tcs_stride * tcs;
    w[0] = (QcomRpmhWrite){l->irq_clear, 1u << tcs};
    w[1] = (QcomRpmhWrite){base + l->control, 0};
    w[2] = (QcomRpmhWrite){base + l->cmd_enable, 0};
    return 3;
}
""")

    # Minimal stubs for A690Gmu.h / ArmSmmu4K* / QcomMdt.h / IOKit headers
    (work / "A690Gmu.h").write_text(r"""
#pragma once
#include <stdint.h>
typedef struct { uint64_t hz; uint32_t vote; } AdrenoHfiGpuEntry;
typedef struct {
    uint32_t gpu_count, bandwidth_count;
    AdrenoHfiGpuEntry gpu[16];
    uint32_t ddr_count, ddr_wait_mask, ddr_addresses[8], ddr_data[16][8];
} AdrenoHfiStartupConfig;
typedef struct { uint32_t dummy; } A690GmuConfig;
typedef struct { struct { uint32_t completed; } startup; } A690GmuDevice;
typedef struct { struct { uint32_t acknowledged_stages; } protocol; } A690GmuStartupResult;
typedef struct { uint32_t gx_on; } A690GmuGxResult;
""")
    (work / "ArmSmmu4KStreams.h").write_text(r"""
#pragma once
#include <stddef.h>
#include <stdint.h>
typedef struct {
    void *cookie;
    size_t register_bytes;
    int (*read32)(void *, size_t, uint32_t *);
    int (*read64)(void *, size_t, uint64_t *);
    int (*write32)(void *, size_t, uint32_t);
    int (*write64)(void *, size_t, uint64_t);
    int (*barrier)(void *);
} ArmSmmu4KIo;
typedef struct { uint32_t dummy; } ArmSmmu4KConfig;
typedef struct { uint32_t dummy; } ArmSmmu4KResult;
typedef struct { uint32_t dummy; } ArmSmmu4KAuditResult;
typedef struct { uint32_t dummy; } ArmSmmu4KContextConfig;
typedef struct { uint32_t dummy; } ArmSmmu4KProgramResult;
typedef struct { uint32_t dummy; } ArmSmmu4KStream;
typedef struct { uint32_t dummy; } ArmSmmu4KStreamState;
typedef struct { uint32_t dummy; } ArmSmmu4KStreamResult;
""")
    (work / "ArmSmmu4KTableMemory.h").write_text("#pragma once\n")
    (work / "QcomMdt.h").write_text("#pragma once\ntypedef struct { unsigned count; } QcomMdtImage;\n")

    write_iokit_stubs(work)


def write_iokit_stubs(work: Path) -> None:
    iokit = work / "IOKit"
    iokit.mkdir(parents=True, exist_ok=True)
    (iokit / "IOLib.h").write_text("#pragma once\n#include <stdio.h>\n#include <stdint.h>\n#include <stddef.h>\n")
    (iokit / "IOLocks.h").write_text(r"""
#pragma once
#include <mutex>
struct IOLock { std::mutex m; };
inline IOLock *IOLockAlloc() { return new IOLock{}; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { l->m.lock(); }
inline void IOLockUnlock(IOLock *l) { l->m.unlock(); }
""")


class TestRscVoterIntegration(unittest.TestCase):
    def test_static_wiring_and_safety_invariants(self) -> None:
        # 1. GaokunRscSysctl.c wired in device.py & kernel_board.py and anchored in GaokunVideo.cpp.
        self.assertIn('compile_obj(SOURCE / "GaokunRscSysctl.c")', DEVICE_PY)
        self.assertIn('"GaokunRscSysctl.c"', KERNEL_BOARD_PY)
        self.assertIn("gaokun_rsc_sysctl_anchor()", VIDEO_CPP)
        code_lines = "\n".join(
            ln for ln in SYSCTL_C.splitlines() if not ln.lstrip().startswith("//")
        )
        self.assertNotIn("EAGAIN", code_lines)
        self.assertIn("kauth_cred_getuid", SYSCTL_C)

        # 2. Old non-blocking __atomic_exchange_n(-62) eliminated from GaokunRsc.cpp.
        self.assertNotIn("__atomic_exchange_n(&locked", RSC_CPP)
        self.assertIn("Drv2LockGuard", RSC_CPP)
        self.assertIn("IOLockLock", RSC_CPP)
        self.assertIn("IOLockUnlock", RSC_CPP)

        # 3. 9f19aa3 kVideoBudgetHold / prePowerHold preserved and release strictly after trial.finish.
        self.assertIn("gaokun_video_supply_acquire()", VIDEO_CPP)
        self.assertIn("if (supply==kVideoBudgetHold && prePowerHold) *prePowerHold=true;", VIDEO_CPP)
        self.assertIn("gaokun_video_supply_release()", VIDEO_CPP)
        finish_idx = VIDEO_CPP.index("!trial.finish(io)")
        release_idx = VIDEO_CPP.index("gaokun_video_supply_release()")
        self.assertLess(finish_idx, release_idx)
        self.assertIn("if (supplyHeld && !uncertain)", VIDEO_CPP)

        # 4. Runtime SCM PAS guarded in GaokunVideoBoot.cpp.
        self.assertIn("gaokun_scm_pas_acquire", VIDEOBOOT_CPP)
        self.assertIn("gaokun_scm_pas_release", VIDEOBOOT_CPP)

        # 5. Zero daily boot-args growth in GaokunProfile.def, clean public comments,
        #    forbidden GDSC pages absent, refresh-switch hook order, and gkpw whitelist.
        self.assertNotIn("gkpw", PROFILE_DEF)
        gdsc_h = (ROOT / "board/gaokun3/native/GaokunOrphanGdsc.h").read_text()
        voter_h = (ROOT / "board/gaokun3/native/GaokunRscVoter.h").read_text()
        self.assertNotIn("power/0", gdsc_h)
        self.assertNotIn("power/0", voter_h)
        self.assertIn("static_assert(candidatesSafe(),", gdsc_h)
        for name in ("ufs_card", "ufs_phy", "emac_0", "emac_1"):
            self.assertIn(f'"{name}"', gdsc_h)
        self.assertNotIn("0x40000004", gdsc_h)
        self.assertNotIn("0x40000004", DESKTOP_CPP)
        for oid in ("gaokun_rsc", "gaokun_uncore_mask", "gaokun_gdsc"):
            self.assertIn(f"OID_AUTO, {oid},", SYSCTL_C)

        # 6. 60 -> 120 Hz MC0 raise returns int, aborts BEFORE any DPU/DSI write on error in BOTH
        #    applyRuntimeRate and gaokun_refresh_idle, and 60 Hz drop strictly follows confirmed 60 Hz.
        self.assertIn("extern \"C\" int gaokun_rsc_notify_panel_hz(unsigned hz)", DESKTOP_CPP)
        self.assertIn("return gaokun::notifyPanelHz(s->platform->rsc,*s->device,hz);", DESKTOP_CPP)
        self.assertIn("kStepMc0Sh0)) ? -90 : 0;", DESKTOP_CPP)
        self.assertIn("extern \"C\" __attribute__((weak)) int gaokun_rsc_notify_panel_hz(unsigned hz)", SESSION_CPP)
        fn_body = SESSION_CPP.split("static bool applyRuntimeRate(", 1)[1].split("void gaokun_refresh_idle(", 1)[0]
        self.assertLess(fn_body.index("gaokun_rsc_notify_panel_hz(120u)"), fn_body.index("gaokun_panel_lease(true)"))
        self.assertLess(fn_body.index("gRuntimeRate.complete(60u,7u);"), fn_body.index("gaokun_panel_lease(true)"))
        self.assertLess(fn_body.index("gaokun_rsc_notify_panel_hz(120u)"), fn_body.index("switchTo120Hz("))
        self.assertLess(fn_body.index("gRuntimeRate.complete(applied,code)"), fn_body.index("if(applied==60)(void)gaokun_rsc_notify_panel_hz(60u)"))
        idle_body = SESSION_CPP.split("void gaokun_refresh_idle(", 1)[1].split("bool gaokun_refresh_lost_touch()", 1)[0]
        self.assertLess(idle_body.index("gaokun_rsc_notify_panel_hz(120u)"), idle_body.index("switchTo120Hz("))
        self.assertLess(idle_body.index("gPanelHandoff.finish(true);"), idle_body.index("switchTo120Hz("))
        self.assertIn("end=rsc-floor", idle_body)
        self.assertIn('UNCORE_POWER = "gkpw"', DEVICE_PKG_PY)
        self.assertIn("UNCORE_POWER", DEVICE_PKG_PY.split("EXPERIMENTS = (", 1)[1].split(")", 1)[0])
        self.assertIn("key not in (WIFI_JOIN, UNCORE_POWER)", DEVICE_PKG_PY)
        self.assertIn('b"gkpw\\0" in image and b"RscVoter init rc=%d mask=%x" in image', DEVICE_PKG_PY)

    def test_gkpw_options_and_kernel_capability_gate(self) -> None:
        import os, sys
        lib_dir = str(ROOT / "tools/_lib")
        if lib_dir not in sys.path:
            sys.path.insert(0, lib_dir)
        # device_package imports release_apfs which reads .build/26C62/layout.json;
        # skip only when running outside a checkout that has .build/26C62.
        layout = ROOT / ".build/26C62/layout.json"
        if not layout.is_file():
            alt = Path(os.environ.get("GK3_BUILD_DIR", "")) / "26C62/layout.json"
            if not alt.is_file():
                self.skipTest("no .build/26C62/layout.json in worktree")
            import paths, stack
            paths.BUILD = alt.parents[1]
            stack.X = paths.BUILD
        import device_package as dp

        for ok_tok in ("gkpw=0", "gkpw=0x0", "gkpw=0x10", "gkpw=0x30", "gkpw=0x70", "gkpw=0xf0"):
            opts = dp.options(ok_tok)
            self.assertIn("gkpw", opts)
        for bad_tok in ("gkpw=1", "gkpw=0x01", "gkpw=0x100", "gkpw=2", "gkpw=bogus"):
            with self.assertRaises(ValueError, msg=f"should reject {bad_tok}"):
                dp.options(bad_tok)

        with tempfile.TemporaryDirectory() as td:
            old_k = Path(td) / "old.macho"
            old_k.write_bytes(b"old kernel without uncore voter")
            with self.assertRaises(ValueError):
                dp.validate_gpu_options({"gkpw": "0x30"}, old_k)
            new_k = Path(td) / "new.macho"
            new_k.write_bytes(b"header gkpw\0 middle RscVoter init rc=%d mask=%x tail")
            dp.validate_gpu_options({"gkpw": "0x30"}, new_k)
            dp.validate_gpu_options({"gkpw": "0"}, new_k)

    def test_real_gaokun_rsc_asan_and_tsan(self) -> None:
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            write_stubs(work)
            (work / "harness.cpp").write_text(HARNESS_CPP)
            for san_name, san_flags in (
                ("asan", ["-fsanitize=address,undefined", "-fno-sanitize-recover=all"]),
                ("tsan", ["-fsanitize=thread"]),
            ):
                rpmh_o = work / f"QcomRpmh_{san_name}.o"
                rsc_o = work / f"GaokunRsc_{san_name}.o"
                exe = work / f"rsc_integ_{san_name}"
                inc = [
                    "-I", str(work),
                    "-I", str(ROOT / "gpu/native"),
                    "-I", str(ROOT / "board/gaokun3/native"),
                ]
                subprocess.run(
                    ["clang", "-std=c11", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                     *san_flags, *inc, "-c", str(work / "QcomRpmh.c"), "-o", str(rpmh_o)],
                    check=True,
                )
                subprocess.run(
                    ["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                     "-DGK3_MAIN=1", *san_flags, *inc,
                     "-c", str(ROOT / "gpu/native/GaokunRsc.cpp"), "-o", str(rsc_o)],
                    check=True,
                )
                subprocess.run(
                    ["clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                     "-DGK3_MAIN=1", *san_flags, *inc,
                     str(work / "harness.cpp"), str(rsc_o), str(rpmh_o),
                     "-o", str(exe)],
                    check=True,
                )
                res = subprocess.run([str(exe)], check=True, capture_output=True, text=True)
                self.assertIn("PASS real GaokunRsc.cpp integration", res.stdout)


if __name__ == "__main__":
    unittest.main()
