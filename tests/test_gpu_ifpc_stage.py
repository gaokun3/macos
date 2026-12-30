#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""ASan/UBSan integration test for A690 GMU IFPC staged components:
  - Real native.patch() NativeAdrenoCpInit.cpp (9-dword 0x2f OFF vs 11-dword 0x16f ON)
  - Real a690-ring.patch NativeAdrenoRing.cpp (6/7-word OFF vs 8/9-word CP_SET_MARKER ON,
    shadow RPTR fence_[0] reads, paired framed-only 0x101/0x100)
  - Real GaokunIrq.cpp (single-shot OFF vs 100x1us irqPollFence ON, KEEPALIVE=0 always)
  - Real platform_a690.port() A690Gmu.c (Phase 5 HYST/CTRL OFF vs ON, OobGpuSet/Clear CM3_FATAL & timeout)
"""

from __future__ import annotations

import os
import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))

HARNESS_RING_CP_IRQ = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "NativeAdrenoCpInit.h"
#include "NativeAdrenoRing.h"
#include "GaokunIrq.h"
#include "GaokunGpuIfpc.h"

extern "C" void gaokun_gpu_note_fault(void) {}
extern "C" void gaokun_frame_trace_fence(uint32_t) {}

namespace {

struct FakeRingHw {
    uint32_t rptr = 0;
    uint32_t wptr = 0;
    uint32_t rptrReads = 0;
    uint32_t sqeLo = 0, sqeHi = 0;
    NativeAdrenoRing *ringPtr = nullptr;
    uint32_t inflightAtWptr = 0;
    uint32_t committedAtWptr = 0;
    bool failWptr = false;
};

int ringWrite(void *c, uint32_t reg, uint32_t v) {
    auto *hw = static_cast<FakeRingHw *>(c);
    if (reg == 0x0807u) {
        if (hw->ringPtr) {
            hw->inflightAtWptr = hw->ringPtr->lastSubmittedAtomic();
            hw->committedAtWptr = hw->ringPtr->lastSubmitted();
        }
        if (hw->failWptr) return -1;
        hw->wptr = v;
    } else if (reg == 0x0830u) hw->sqeLo = v;
    else if (reg == 0x0831u) hw->sqeHi = v;
    return 0;
}

int ringRead(void *c, uint32_t reg, uint32_t *v) {
    auto *hw = static_cast<FakeRingHw *>(c);
    if (reg == 0x0806u) { ++hw->rptrReads; *v = hw->rptr; }
    else if (reg == 0x0830u) *v = hw->sqeLo;
    else if (reg == 0x0831u) *v = hw->sqeHi;
    else *v = 0u;
    return 0;
}

int ringBarrier(void *) { return 0; }
int ringPublish(void *, const volatile uint32_t *, size_t) { return 0; }
int ringAcquire(void *, volatile uint32_t *, size_t) { return 0; }

void testCpInitAndRingOffVsOn() {
    // 1. OFF path (gk-ifpc=0): 9-dword CP_ME_INIT (0x2f), 6-word prologue, 7-word fence, MMIO RPTR read.
    {
        alignas(64) uint32_t ringBuf[2048]{};
        alignas(64) uint32_t fenceBuf[1024]{};
        FakeRingHw hw{};
        NativeAdrenoRingIo io{&hw, ringWrite, ringRead, ringBarrier, nullptr, nullptr};
        NativeAdrenoRingCache cache{nullptr, ringPublish, ringAcquire};
        NativeAdrenoRing ring;
        assert(ring.attach(&io, &cache, ringBuf, sizeof(ringBuf), 0x104000000ULL,
                           fenceBuf, sizeof(fenceBuf), 0x104008000ULL) == kIOReturnSuccess);
        assert(!ring.ifpcEnabled() && !ring.shadowRptrEnabled());

        NativeAdrenoCpInit cpInit;
        const NativeAdrenoCpInitConfig cfg{0x104014000ULL, 0ULL, 0u, 6u};
        uint32_t fence = 0;
        assert(cpInit.run(&io, &ring, &cfg, &fence) == kIOReturnSuccess && fence == 1u);
        // 9-word CP_ME_INIT + 7-word fence = 16 dwords
        assert(hw.wptr == 16u);
        assert(((ringBuf[0] >> 16) & 0x7fu) == 0x48u && (ringBuf[0] & 0x3fffu) == 8u);
        assert(ringBuf[1] == 0x2fu && ringBuf[2] == 3u && ringBuf[3] == 0x20000000u);

        // Framed submission with IFPC OFF: 6-word prologue + 1-word NOP + 7-word fence = 14 dwords, NO CP_SET_MARKER!
        const uint32_t start = hw.wptr;
        const uint32_t nop = 0x70108000u;
        const uint32_t rptrReadsBefore = hw.rptrReads;
        assert(ring.submitFramed(&nop, 1, &fence) == kIOReturnSuccess && fence == 2u);
        assert(hw.wptr - start == 14u);
        assert(hw.rptrReads == rptrReadsBefore + 1u);
        for (uint32_t i = start; i < hw.wptr; ++i) {
            const uint32_t op = (ringBuf[i] >> 16) & 0x7fu;
            const bool isType7 = (ringBuf[i] >> 28) == 7u;
            assert(!(isType7 && op == 0x65u)); // ZERO CP_SET_MARKER when OFF!
        }
    }

    // 2. ON path (gk-ifpc=1): 11-dword CP_ME_INIT (0x16f, lo, hi, 0), shadow RPTR verify,
    //    8-word prologue (0x101) + 9-word framed fence (0x100), 7-word non-framed fence, 0 MMIO RPTR reads.
    {
        alignas(64) uint32_t ringBuf[2048]{};
        alignas(64) uint32_t fenceBuf[1024]{};
        FakeRingHw hw{};
        NativeAdrenoRingIo io{&hw, ringWrite, ringRead, ringBarrier, nullptr, nullptr};
        NativeAdrenoRingCache cache{nullptr, ringPublish, ringAcquire};
        NativeAdrenoRing ring;
        hw.ringPtr = &ring;
        assert(ring.attach(&io, &cache, ringBuf, sizeof(ringBuf), 0x104000000ULL,
                           fenceBuf, sizeof(fenceBuf), 0x104008000ULL) == kIOReturnSuccess);
        assert(ring.lastSubmittedAtomic() == 0u && !ring.poisonedAtomic());

        NativeAdrenoCpInit cpInit;
        const uint64_t pwrupIova = 0x104009000ULL;
        const NativeAdrenoCpInitConfig cfg{0x104014000ULL, pwrupIova, 0u, 6u};
        uint32_t fence = 0;
        assert(cpInit.run(&io, &ring, &cfg, &fence) == kIOReturnSuccess && fence == 1u);
        assert(hw.inflightAtWptr == 1u && hw.committedAtWptr == 0u);
        // 11-word CP_ME_INIT + 7-word fence = 18 dwords
        assert(hw.wptr == 18u);
        assert(((ringBuf[0] >> 16) & 0x7fu) == 0x48u && (ringBuf[0] & 0x3fffu) == 10u);
        assert(ringBuf[1] == 0x16fu && ringBuf[2] == 3u && ringBuf[3] == 0x20000000u);
        assert(ringBuf[4] == 0u && ringBuf[5] == 0u && ringBuf[6] == 0u && ringBuf[7] == 2u);
        assert(ringBuf[8] == uint32_t(pwrupIova));
        assert(ringBuf[9] == uint32_t(pwrupIova >> 32));
        assert(ringBuf[10] == 0u); // MUST be 0 on A6xx (NOT A7xx BIT(31)!)

        // Simulate hardware advancing RPTR & writing shadow fence_[0].
        hw.rptr = hw.wptr;
        fenceBuf[0] = hw.wptr;
        bool matched = false;
        assert(ring.verifyShadowRptr(&matched) == kIOReturnSuccess && matched);
        ring.enableIfpc(matched);
        assert(ring.ifpcEnabled() && ring.shadowRptrEnabled());

        // Framed submission with IFPC ON: 8-word prologue (0x101) + 1-word NOP + 9-word fence (0x100) = 18 dwords,
        // and ZERO MMIO CP_RB_RPTR reads!
        const uint32_t start = hw.wptr;
        const uint32_t rptrReadsBefore = hw.rptrReads;
        const uint32_t nop = 0x70108000u;
        assert(ring.submitFramed(&nop, 1, &fence) == kIOReturnSuccess && fence == 2u);
        // inflight_seqno_ MUST be published BEFORE CP_RB_WPTR write (closes IFPC idle-release TOCTOU).
        assert(hw.inflightAtWptr == 2u && hw.committedAtWptr == 1u);
        assert(ring.lastSubmittedAtomic() == 2u);
        assert(hw.wptr - start == 18u);
        assert(hw.rptrReads == rptrReadsBefore); // read from fence_[0], 0 GX MMIO!
        // Prologue ends with CP_SET_MARKER(0x101) at start+6, start+7
        assert(((ringBuf[start + 6] >> 16) & 0x7fu) == 0x65u && ringBuf[start + 7] == 0x101u);
        // Fence ends with CP_SET_MARKER(0x100) at start+16, start+17
        assert(((ringBuf[start + 16] >> 16) & 0x7fu) == 0x65u && ringBuf[start + 17] == 0x100u);

        // Non-framed kernel submit() must NOT emit unpaired CP_SET_MARKER(0x100)!
        const uint32_t nfStart = hw.wptr;
        assert(ring.submit(&nop, 1, &fence) == kIOReturnSuccess && fence == 3u);
        assert(hw.inflightAtWptr == 3u && hw.committedAtWptr == 2u);
        assert(hw.wptr - nfStart == 8u); // 1 NOP + 7 fence (no 0x100)

        // Failed CP_RB_WPTR write poisons ring atomically and keeps inflight_seqno_ fail-closed (>= 4).
        hw.failWptr = true;
        assert(ring.submitFramed(&nop, 1, &fence) == kIOReturnIOError);
        assert(ring.poisonedAtomic());
        assert(ring.lastSubmittedAtomic() == 4u && ring.lastSubmitted() == 3u);

        // restart(42) clears poison atomically and resets inflight_seqno_ == 42; detach() resets to 0.
        hw.failWptr = false;
        hw.rptr = 0u;
        fenceBuf[0] = 0u;
        assert(ring.restart(42u) == kIOReturnSuccess);
        assert(!ring.poisonedAtomic() && ring.lastSubmittedAtomic() == 42u);
        assert(ring.detach() == kIOReturnSuccess);
        assert(ring.lastSubmittedAtomic() == 0u);
    }
}

struct FakeIrqHw {
    uint32_t fenceNonZeroCount = 0;
    uint32_t fenceReads = 0;
    uint32_t keepaliveVal = 0;
    uint32_t keepaliveWrites = 0;
    uint32_t gpuStatusReads = 0;
    uint32_t gpuStatus = 1u << 20;
    uint32_t cleared = 0;
    uint32_t delays = 0;
    void (*gpuHandler)(void *) = nullptr;
    void *gpuCtx = nullptr;
};

static FakeIrqHw *gIrqHw = nullptr;

int fakeMask(uint32_t, bool) { return 0; }
int fakeAttach(uint32_t intid, bool, void (*fn)(void *), void *ctx, uint32_t *rb, uint64_t *router) {
    *rb = 2u; *router = 0;
    if (intid == gaokun::gicIds[unsigned(gaokun::Line::Gpu)]) {
        gIrqHw->gpuHandler = fn; gIrqHw->gpuCtx = ctx;
    }
    return 0;
}
int gmuRead(void *c, size_t off, uint32_t *v) {
    auto *hw = static_cast<FakeIrqHw *>(c);
    if (off == 0x9310u * 4u) {
        ++hw->fenceReads;
        *v = (hw->fenceReads <= hw->fenceNonZeroCount) ? 1u : 0u;
        return 0;
    }
    *v = 0u;
    return 0;
}
int gmuWrite(void *c, size_t off, uint32_t v) {
    auto *hw = static_cast<FakeIrqHw *>(c);
    if (off == 0x50c3u * 4u) { hw->keepaliveVal = v; ++hw->keepaliveWrites; }
    return 0;
}
int gpuRead(void *c, size_t off, uint32_t *v) {
    auto *hw = static_cast<FakeIrqHw *>(c);
    if (off == 0x201u * 4u) { ++hw->gpuStatusReads; *v = hw->gpuStatus; return 0; }
    *v = 0u;
    return 0;
}
int gpuWrite(void *c, size_t off, uint32_t v) {
    auto *hw = static_cast<FakeIrqHw *>(c);
    if (off == 0x37u * 4u) hw->cleared |= v;
    return 0;
}
void fakeDelayUs(unsigned us) {
    assert(us == 1u);
    ++gIrqHw->delays;
}

void testGaokunIrqPollFence() {
    // 1. pollFence == true: transient non-zero fence (12 reads) clears cleanly without faulting!
    {
        FakeIrqHw hw{};
        hw.fenceNonZeroCount = 12u;
        gIrqHw = &hw;
        gaokun::Events ev{};
        ev.mask = fakeMask; ev.attach = fakeAttach;
        ev.gpu = {&hw, 0x40000, gpuRead, nullptr, gpuWrite, nullptr, ringBarrier};
        ev.gmu = {&hw, 0x26000, gmuRead, nullptr, gmuWrite, nullptr, ringBarrier};
        ev.delayUs = fakeDelayUs;
        ev.pollFence = true;
        assert(gaokun::armEvents(ev, gaokun::Step::Translation) == 0);
        assert(gaokun::armEvents(ev, gaokun::Step::Gmu) == 0);
        assert(gaokun::armEvents(ev, gaokun::Step::CpPrepare) == 0);
        hw.gpuHandler(hw.gpuCtx);
        assert(!gaokun::faulted(ev));
        assert(ev.completed == 1u);
        assert(ev.fencePolls == 12u && ev.fenceTimeouts == 0u);
        assert(hw.delays == 12u && hw.gpuStatusReads == 1u);
        assert(hw.keepaliveVal == 0u && hw.keepaliveWrites == 2u);
        hw.gpuStatus=0;
        hw.cleared=0;
        hw.gpuHandler(hw.gpuCtx);
        assert(!gaokun::faulted(ev) && ev.completed==1 && ev.emptyIrqs==1 && hw.gpuStatusReads==3);
        assert(!hw.cleared && !hw.keepaliveVal);
        hw.gpuStatus=1u<<20;
        hw.gpuHandler(hw.gpuCtx);
        assert(!ev.emptyStreak && ev.completed==2 && !gaokun::faulted(ev));
        hw.gpuStatus=0;
        for (int j=0;j<3;j++) hw.gpuHandler(hw.gpuCtx);
        assert(gaokun::faulted(ev) && ev.completed==2 && !hw.keepaliveVal);
    }

    // 2. pollFence == true: permanently stuck fence times out at 100 polls, NEVER touches GPU 0x201,
    //    and ALWAYS drops KEEPALIVE back to 0!
    {
        FakeIrqHw hw{};
        hw.fenceNonZeroCount = 999u;
        gIrqHw = &hw;
        gaokun::Events ev{};
        ev.mask = fakeMask; ev.attach = fakeAttach;
        ev.gpu = {&hw, 0x40000, gpuRead, nullptr, gpuWrite, nullptr, ringBarrier};
        ev.gmu = {&hw, 0x26000, gmuRead, nullptr, gmuWrite, nullptr, ringBarrier};
        ev.delayUs = fakeDelayUs;
        ev.pollFence = true;
        assert(gaokun::armEvents(ev, gaokun::Step::Translation) == 0);
        assert(gaokun::armEvents(ev, gaokun::Step::Gmu) == 0);
        assert(gaokun::armEvents(ev, gaokun::Step::CpPrepare) == 0);
        hw.gpuHandler(hw.gpuCtx);
        assert(gaokun::faulted(ev));
        assert(ev.fencePolls == 100u && ev.fenceTimeouts == 1u);
        assert(hw.delays == 99u && hw.gpuStatusReads == 0u);
        assert(hw.keepaliveVal == 0u && hw.keepaliveWrites == 2u);
    }

    // 3. pollFence == false (gk-ifpc=0): single non-zero read fails immediately with 0 delays (invariant).
    {
        FakeIrqHw hw{};
        hw.fenceNonZeroCount = 1u;
        gIrqHw = &hw;
        gaokun::Events ev{};
        ev.mask = fakeMask; ev.attach = fakeAttach;
        ev.gpu = {&hw, 0x40000, gpuRead, nullptr, gpuWrite, nullptr, ringBarrier};
        ev.gmu = {&hw, 0x26000, gmuRead, nullptr, gmuWrite, nullptr, ringBarrier};
        ev.delayUs = fakeDelayUs;
        ev.pollFence = false;
        assert(gaokun::armEvents(ev, gaokun::Step::Translation) == 0);
        assert(gaokun::armEvents(ev, gaokun::Step::Gmu) == 0);
        assert(gaokun::armEvents(ev, gaokun::Step::CpPrepare) == 0);
        hw.gpuHandler(hw.gpuCtx);
        assert(gaokun::faulted(ev));
        assert(hw.fenceReads == 1u && hw.delays == 0u && hw.gpuStatusReads == 0u);
        assert(hw.keepaliveVal == 0u);
    }
}

} // namespace

int main() {
    testCpInitAndRingOffVsOn();
    testGaokunIrqPollFence();
    std::puts("PASS staged NativeAdrenoCpInit + NativeAdrenoRing + GaokunIrq IFPC OFF/ON (ASan/UBSan)");
    return 0;
}
"""

HARNESS_GMU_OOB = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include "A690Gmu.h"

struct FakeGmu {
    uint32_t sptprac;
    uint32_t intrInfo;
    uint32_t hostSet;
    uint32_t intrClr;
    uint64_t nowUs;
    unsigned ackAfterPolls;
    unsigned faultAfterPolls;
    unsigned infoReads;
    unsigned clearGxOnAck;
};

static int gmuRead(void *c, unsigned w, size_t off, uint32_t *v) {
    struct FakeGmu *g = (struct FakeGmu *)c;
    assert(w == A690GmuCore);
    if (off == 0x50d0u * 4u) { *v = g->sptprac; return 0; }
    if (off == 0x5192u * 4u) {
        if (g->hostSet & (1u << 30)) {
            ++g->infoReads;
            if (g->faultAfterPolls && g->infoReads >= g->faultAfterPolls)
                g->intrInfo |= 0x00800000u;
            else if (g->ackAfterPolls && g->infoReads >= g->ackAfterPolls) {
                g->intrInfo |= (1u << 31);
                if (g->clearGxOnAck) g->sptprac &= ~0xc0u;
            }
        }
        *v = g->intrInfo;
        return 0;
    }
    *v = 0;
    return 0;
}

static int gmuWrite(void *c, unsigned w, size_t off, uint32_t v) {
    struct FakeGmu *g = (struct FakeGmu *)c;
    assert(w == A690GmuCore);
    if (off == 0x5194u * 4u) g->hostSet |= v;
    else if (off == 0x5191u * 4u) { g->intrClr |= v; g->intrInfo &= ~v; }
    return 0;
}

static int gmuBarrier(void *c) { (void)c; return 0; }
static int gmuNowUs(void *c, uint64_t *v) { *v = ((struct FakeGmu *)c)->nowUs; return 0; }
static int gmuWaitUs(void *c, unsigned us) {
    struct FakeGmu *g = (struct FakeGmu *)c;
    assert(us >= 1u && us <= 100u);
    g->nowUs += us;
    return 0;
}

static void initDev(A690GmuDevice *d, struct FakeGmu *g) {
    memset(d, 0, sizeof(*d));
    d->startup.completed = 1;
    d->io.cookie = g;
    d->io.bytes[A690GmuCore] = A690_GMU_CORE_BYTES;
    d->io.bytes[A690GmuRscc] = A690_GMU_RSCC_BYTES;
    d->io.bytes[A690GmuPdc] = A690_GMU_PDC_BYTES;
    d->io.read32 = gmuRead;
    d->io.write32 = gmuWrite;
    d->io.barrier = gmuBarrier;
    d->services.cookie = g;
    d->services.now_us = gmuNowUs;
    d->services.wait_us = gmuWaitUs;
}

int main(void) {
    A690GmuDevice d;
    struct FakeGmu g;
    uint32_t wasOff = 0, polls = 0;

    // 1. Happy path: GX was off, ACK arrives on poll 4, GX comes up.
    memset(&g, 0, sizeof(g));
    g.sptprac = 0xc0u;
    g.ackAfterPolls = 4u;
    g.clearGxOnAck = 1u;
    initDev(&d, &g);
    assert(A690GmuOobGpuSet(&d, &wasOff, &polls) == A690GmuSuccess);
    assert(wasOff == 1u && polls == 4u);
    assert((g.hostSet & (1u << 30)) && (g.intrClr & (1u << 31)));

    // 2. OOB_GPU_CLEAR succeeds and writes bit 31.
    g.hostSet = 0;
    assert(A690GmuOobGpuClear(&d) == A690GmuSuccess);
    assert(g.hostSet == (1u << 31));

    // 3. CM3_FATAL mid-poll -> A690GmuFault immediately!
    memset(&g, 0, sizeof(g));
    g.sptprac = 0xc0u;
    g.faultAfterPolls = 3u;
    initDev(&d, &g);
    assert(A690GmuOobGpuSet(&d, &wasOff, &polls) == A690GmuFault);
    assert(polls == 3u);
    // Clear also refuses when CM3_FATAL is set.
    assert(A690GmuOobGpuClear(&d) == A690GmuFault);

    // 4. Timeout after 10 ms -> A690GmuTimeout!
    memset(&g, 0, sizeof(g));
    g.sptprac = 0xc0u;
    initDev(&d, &g);
    assert(A690GmuOobGpuSet(&d, &wasOff, &polls) == A690GmuTimeout);
    assert(g.nowUs >= 10000ULL);

    // 5. ACK arrived but GX remained off -> A690GmuStateMismatch!
    memset(&g, 0, sizeof(g));
    g.sptprac = 0xc0u;
    g.ackAfterPolls = 2u;
    g.clearGxOnAck = 0u;
    initDev(&d, &g);
    assert(A690GmuOobGpuSet(&d, &wasOff, &polls) == A690GmuStateMismatch);

    // 6. Poisoned / unstarted guards.
    d.poisoned = 1;
    assert(A690GmuOobGpuSet(&d, &wasOff, &polls) == A690GmuPoisoned);
    assert(A690GmuOobGpuClear(&d) == A690GmuPoisoned);
    puts("PASS staged A690Gmu.c OobGpuSet/OobGpuClear (ASan/UBSan)");
    return 0;
}
"""


class TestGpuIfpcStage(unittest.TestCase):
    def test_staged_cp_init_ring_irq_and_gmu_oob_under_asan(self) -> None:
        adreno740 = ROOT / ".build/src/Adreno740"
        adreno650 = ROOT / ".build/src/Adreno650"
        pm4_dir = ROOT / ".build/src/UniXNU/kits/AdrenoPM4"
        fw_kit = ROOT / ".build/kits/AdrenoFirmware"
        if not (adreno740.is_dir() and adreno650.is_dir() and pm4_dir.is_dir() and fw_kit.is_dir()):
            self.skipTest("Adreno740/Adreno650/kits source cache not present")

        import native
        import platform_a690 as a690

        with tempfile.TemporaryDirectory(prefix="ifpc-stage-") as td:
            tmp = Path(td)
            ring = tmp / "ring"
            gen = tmp / "gen"
            stub = tmp / "stub"
            gen.mkdir()
            stub.mkdir()

            native.patch(ring)
            a690.port(gen)

            # Minimal IOKit stubs for host compilation of NativeAdrenoRing + NativeAdrenoCpInit.
            (stub / "IOKit").mkdir()
            (stub / "IOKit/IOTypes.h").write_text(
                "#pragma once\n#include <stdint.h>\n#include <stddef.h>\n"
                "typedef int IOReturn;\n"
                "enum {\n"
                "    kIOReturnSuccess = 0,\n"
                "    kIOReturnIOError = -536870212,\n"
                "    kIOReturnNoResources = -536870204,\n"
                "    kIOReturnBadArgument = -536870206,\n"
                "    kIOReturnUnsupported = -536870201,\n"
                "    kIOReturnNotReady = -536870184,\n"
                "    kIOReturnTimeout = -536870186,\n"
                "    kIOReturnBusy = -536870187,\n"
                "};\n"
            )
            (stub / "IOKit/IOLib.h").write_text(
                "#pragma once\n#include <IOKit/IOTypes.h>\n#include <string.h>\n"
                "static inline void IODelay(unsigned) {}\n"
            )

            pm4_dir = ROOT / ".build/src/UniXNU/kits/AdrenoPM4"
            flags = [
                "-O1", "-g", "-Wall", "-Wextra", "-Werror", "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
            ]
            pm4_o = tmp / "AdrenoPM4.o"
            subprocess.run(
                ["xcrun", "clang", "-std=c11", *flags, "-I", str(pm4_dir),
                 "-c", str(pm4_dir / "AdrenoPM4.c"), "-o", str(pm4_o)],
                check=True,
            )

            # 1) Compile & run NativeAdrenoCpInit + NativeAdrenoRing + GaokunIrq harness.
            h1 = tmp / "ring_cp_irq_host.cpp"
            h1.write_text(HARNESS_RING_CP_IRQ)
            exe1 = tmp / "ring_cp_irq_host"
            subprocess.run(
                [
                    "xcrun", "clang++", "-std=c++20", *flags,
                    "-I", str(stub), "-I", str(ring), "-I", str(gen),
                    "-I", str(pm4_dir), "-I", str(ROOT / "gpu/native"),
                    "-I", str(a690.KIT), "-I", str(a690.MMU), "-I", str(a690.QCOM),
                    str(h1),
                    str(ring / "NativeAdrenoCpInit.cpp"),
                    str(ring / "NativeAdrenoRing.cpp"),
                    str(ring / "NativeAdrenoPreempt.cpp"),
                    str(ROOT / "gpu/native/GaokunIrq.cpp"),
                    str(pm4_o),
                    "-o", str(exe1),
                ],
                check=True,
            )
            res1 = subprocess.run([str(exe1)], capture_output=True, text=True, check=True)
            self.assertIn("PASS staged NativeAdrenoCpInit + NativeAdrenoRing + GaokunIrq", res1.stdout)

            # 2) Compile & run A690Gmu.c OOB harness (with AdrenoFirmware/Hfi objects).
            c_objs = []
            for name in ("AdrenoFirmware", "AdrenoHfi", "AdrenoHfiStartup", "AdrenoHfiVotes"):
                obj = tmp / f"{name}.o"
                subprocess.run(
                    ["xcrun", "clang", "-std=c11", *flags, "-I", str(a690.KIT),
                     "-c", str(a690.KIT / f"{name}.c"), "-o", str(obj)],
                    check=True,
                )
                c_objs.append(str(obj))
            gmu_o = tmp / "A690Gmu.o"
            subprocess.run(
                ["xcrun", "clang", "-std=c11", *flags, "-I", str(gen), "-I", str(a690.KIT),
                 "-c", str(gen / "A690Gmu.c"), "-o", str(gmu_o)],
                check=True,
            )
            h2 = tmp / "gmu_oob_host.c"
            h2.write_text(HARNESS_GMU_OOB)
            exe2 = tmp / "gmu_oob_host"
            subprocess.run(
                ["xcrun", "clang", "-std=c11", *flags, "-I", str(gen), "-I", str(a690.KIT),
                 str(h2), str(gmu_o), *c_objs, "-o", str(exe2)],
                check=True,
            )
            res2 = subprocess.run([str(exe2)], capture_output=True, text=True, check=True)
            self.assertIn("PASS staged A690Gmu.c OobGpuSet/OobGpuClear", res2.stdout)

            # 3) Guard against git-apply --no-index silently skipping patches with
            #    "diff --git" headers when staged inside a subdirectory of a git repo
            #    (matching kernel_board.py staging inside .build/gaokun3/...).
            patch_text = (ROOT / "gpu/native/a690-ring.patch").read_text()
            self.assertFalse(
                any(line.startswith(("diff --git ", "index ")) for line in patch_text.splitlines()),
                "a690-ring.patch must use plain unified headers (no diff --git/index lines)",
            )
            fake_repo = tmp / "fake_git_repo"
            fake_repo.mkdir()
            subprocess.run(["git", "init", "-q"], cwd=fake_repo, check=True)
            in_repo_ring = fake_repo / ".build/gaokun3/gen/Adreno690"
            native.patch(in_repo_ring)
            patched_h = (in_repo_ring / "NativeAdrenoRing.h").read_text()
            patched_cpp = (in_repo_ring / "NativeAdrenoRing.cpp").read_text()
            for sym in ("counterProgress", "enableIfpc", "verifyShadowRptr", "inflight_seqno_", "poisonedAtomic"):
                self.assertIn(sym, patched_h)
            self.assertIn("verifyShadowRptr", patched_cpp)
            self.assertIn("inflight_seqno_", patched_cpp)


if __name__ == "__main__":
    unittest.main()
