// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host regression test for PR #99 (GET_STATUS / NativeAdrenoStatus):
// exercises the real staged NativeAdrenoStatus.h, NativeAdrenoRing.cpp poison
// transition, and gpu/native/GaokunIrq.cpp normal vs fatal IRQ decode.
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "NativeAdrenoStatus.h"
#include "NativeAdrenoRing.h"
#include "GaokunIrq.h"

static NativeAdrenoStatus gTestStatus;

extern "C" void gaokun_gpu_note_fault(void) {
    gTestStatus.noteFault();
}

extern "C" void gaokun_frame_trace_fence(uint32_t) {}

namespace {

struct FakeIrqHw {
    uint32_t gpuStatus = 0;
    uint32_t cleared = 0;
    uint32_t maskedCount = 0;
    void (*gpuHandler)(void *) = nullptr;
    void *gpuCtx = nullptr;
    void (*smmuHandler)(void *) = nullptr;
    void *smmuCtx = nullptr;
};

static FakeIrqHw *gHw = nullptr;

int fakeMask(uint32_t, bool) {
    ++gHw->maskedCount;
    return 0;
}

int fakeAttach(uint32_t intid, bool, void (*fn)(void *), void *ctx, uint32_t *rb, uint64_t *router) {
    *rb = 2u; // level-high enabled
    *router = 0;
    if (intid == gaokun::gicIds[unsigned(gaokun::Line::Gpu)]) {
        gHw->gpuHandler = fn;
        gHw->gpuCtx = ctx;
    } else if (intid == gaokun::gicIds[unsigned(gaokun::Line::Global0)]) {
        gHw->smmuHandler = fn;
        gHw->smmuCtx = ctx;
    }
    return 0;
}

int gmuRead(void *, size_t, uint32_t *v) { *v = 0; return 0; }
int gmuWrite(void *, size_t, uint32_t) { return 0; }
int okBarrier(void *) { return 0; }

int gpuRead(void *c, size_t off, uint32_t *v) {
    auto *hw = static_cast<FakeIrqHw *>(c);
    *v = (off == 0x201u * 4u) ? hw->gpuStatus : 0u;
    return 0;
}
int gpuWrite(void *c, size_t off, uint32_t v) {
    auto *hw = static_cast<FakeIrqHw *>(c);
    if (off == 0x37u * 4u) hw->cleared |= v;
    return 0;
}

struct FakeRingIo {
    bool failMmio = false;
    uint32_t rptr = 0;
    uint32_t wptr = 0;
};

int ringWrite(void *c, uint32_t reg, uint32_t v) {
    auto *io = static_cast<FakeRingIo *>(c);
    if (io->failMmio) return -1;
    if (reg == 0x0807u) io->wptr = v;
    return 0;
}
int ringRead(void *c, uint32_t reg, uint32_t *v) {
    auto *io = static_cast<FakeRingIo *>(c);
    if (io->failMmio) return -1;
    *v = (reg == 0x0806u) ? io->rptr : 0u;
    return 0;
}
int ringBarrier(void *) { return 0; }
int ringPublish(void *, const volatile uint32_t *, size_t) { return 0; }
int ringAcquire(void *, volatile uint32_t *, size_t) { return 0; }

} // namespace

int main() {
    // 1. Initial state is {0, 0} and repeated reads stay {0, 0}.
    auto c0 = gTestStatus.counts();
    assert(c0.faults == 0 && c0.suspends == 0);
    auto c0b = gTestStatus.counts();
    assert(c0b.faults == 0 && c0b.suspends == 0);

    // 2. Wire GaokunIrq Events -> NativeAdrenoStatus.
    FakeIrqHw hw{};
    gHw = &hw;
    gaokun::Events ev{};
    ev.mask = fakeMask;
    ev.attach = fakeAttach;
    ev.gpu = {&hw, 0x40000, gpuRead, nullptr, gpuWrite, nullptr, okBarrier};
    ev.gmu = {&hw, 0x26000, gmuRead, nullptr, gmuWrite, nullptr, okBarrier};
    ev.onFault = [](void *ctx) { static_cast<NativeAdrenoStatus *>(ctx)->noteFault(); };
    ev.onFaultCtx = &gTestStatus;

    assert(gaokun::armEvents(ev, gaokun::Step::Translation) == 0);
    assert(gaokun::armEvents(ev, gaokun::Step::Gmu) == 0);
    assert(gaokun::armEvents(ev, gaokun::Step::CpPrepare) == 0);
    assert(hw.gpuHandler != nullptr && hw.smmuHandler != nullptr);

    // 3. Ordinary flush completion IRQ (bit 20) must NOT increment faults or suspends.
    hw.gpuStatus = (1u << 20);
    hw.gpuHandler(hw.gpuCtx);
    assert(ev.completed == 1u);
    assert(!gaokun::faulted(ev));
    assert(gTestStatus.faults() == 0 && gTestStatus.suspends() == 0);

    // 4. Fatal GPU IRQ (bit 1 = AHB_ERROR) must increment faults 0 -> 1.
    hw.gpuStatus = (1u << 1);
    hw.gpuHandler(hw.gpuCtx);
    assert(gaokun::faulted(ev));
    auto c1 = gTestStatus.counts();
    assert(c1.faults == 1 && c1.suspends == 0);
    // Repeated reads stay stable (never clear), and subsequent IRQ on faulted Events does not double-count.
    hw.smmuHandler(hw.smmuCtx);
    auto c1b = gTestStatus.counts();
    assert(c1b.faults == 1 && c1b.suspends == 0);

    // 5. NativeAdrenoRing ordinary fence completion must NOT increment faults,
    //    while fatal poison transition must increment faults once (1 -> 2).
    alignas(64) uint32_t ringBuf[2048]{}; // 8 KiB
    alignas(64) uint32_t scratchBuf[64]{};
    FakeRingIo rio{};
    NativeAdrenoRingIo io{&rio, ringWrite, ringRead, ringBarrier, nullptr, nullptr};
    NativeAdrenoRingCache cache{nullptr, ringPublish, ringAcquire};
    NativeAdrenoRing ring;
    assert(ring.setGeneration(6) == kIOReturnSuccess);
    assert(ring.attach(&io, &cache, ringBuf, sizeof(ringBuf), 0x100000ULL,
                       scratchBuf, sizeof(scratchBuf), 0x200000ULL) == kIOReturnSuccess);

    // Submit a NOP packet, simulate normal fence completion: faults must remain 1.
    const uint32_t nopWord = 0x70100000u; // TYPE7 CP_NOP count=0
    uint32_t fence = 0;
    assert(ring.submit(&nopWord, 1, &fence) == kIOReturnSuccess);
    assert(fence == 1u);
    scratchBuf[1] = 1u; // +4 completed timestamp
    assert(ring.observeFence(1u, nullptr, 0, nullptr) == NativeAdrenoRingFenceComplete);
    assert(!ring.poisoned());
    assert(gTestStatus.faults() == 1 && gTestStatus.suspends() == 0);

    // Trigger a fatal ring poison (MMIO failure on kick): faults must jump 1 -> 2.
    rio.failMmio = true;
    assert(ring.kick() == kIOReturnIOError);
    assert(ring.poisoned());
    assert(gTestStatus.faults() == 2 && gTestStatus.suspends() == 0);

    // Calling kick/observeFence after already poisoned must NOT increment again.
    assert(ring.kick() == kIOReturnNotReady);
    auto c2 = gTestStatus.counts();
    auto c2b = gTestStatus.counts();
    assert(c2.faults == 2 && c2b.faults == 2 && c2.suspends == 0);

    printf("[pr99-status] PASS: normal IRQ/fence delta=0, fatal IRQ + ring poison delta=+2, repeated reads stable (ASan/UBSan)\n");
    return 0;
}
