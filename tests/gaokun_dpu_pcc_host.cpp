// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for SC8280XP DPU 8.0 DSPP_0/DSPP_1 PCC v4 encoder & controller.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <vector>

#include "GaokunDpuPcc.h"

namespace {
using namespace gaokun::dpu_pcc;

struct MockMdss {
    uint32_t hwVer = 0x80000000U;
    uint32_t read(uint32_t off) const { return off == 0U ? hwVer : UINT32_MAX; }
};

struct MockDpu {
    std::map<uint32_t, uint32_t> regs;
    std::vector<std::pair<uint32_t, uint32_t>> writes;
    unsigned barriers = 0U;
    unsigned sleeps = 0U;
    unsigned clearFlushAfterPolls = 1U;
    unsigned flushPolls = 0U;
    bool stickyBit29 = false;
    bool stickySubFlush = false;
    bool corruptReadback = false;
    uint32_t dropWriteAddr = UINT32_MAX;
    uint32_t readReservedBits = 0U;
    uint32_t faultReadAddr = UINT32_MAX;

    MockDpu() {
        regs[kCtl0Base + kCtlIntfActiveOff] = kExpectedIntfActive;
        regs[kCtl0Base + kCtlDscActiveOff]  = kExpectedDscActive;
        regs[kCtl0Base + kCtlFetchPipeOff]  = kExpectedFetchPipe;
        regs[kCtl0Base + kCtlLayer0Off]     = 0x00000001U;
        regs[kCtl0Base + kCtlLayer1Off]     = 0x00000002U;
        regs[kCtl0Base + kCtlFlushOff]      = 0U;
        for (unsigned i = 0U; i < 4U; ++i) regs[ctlDsppFlushReg(i)] = 0U;
        for (unsigned i = 0U; i < kDsppCount; ++i) {
            const uint32_t b = dsppPccBase(i);
            for (unsigned n = 0U; n < kPccRegCount; ++n) regs[b + n * 4U] = 0U;
        }
    }

    void advanceFlushState() const {
        auto *self = const_cast<MockDpu *>(this);
        const bool subPending =
            (self->regs[ctlDsppFlushReg(0U)] & kDsppFlushPccBit) != 0U ||
            (self->regs[ctlDsppFlushReg(1U)] & kDsppFlushPccBit) != 0U;
        const bool bit29Pending = (self->regs[kCtl0Base + kCtlFlushOff] & kCtlFlushDsppBit) != 0U;
        if (!subPending && !bit29Pending) return;
        ++self->flushPolls;
        if (self->flushPolls > clearFlushAfterPolls) {
            if (!stickySubFlush) {
                for (unsigned i = 0U; i < kDsppCount; ++i)
                    self->regs[ctlDsppFlushReg(i)] &= ~kDsppFlushPccBit;
            }
            if (!stickyBit29)
                self->regs[kCtl0Base + kCtlFlushOff] &= ~kCtlFlushDsppBit;
        }
    }

    uint32_t read(uint32_t off) const {
        if (off == faultReadAddr) return UINT32_MAX;
        if (off == kCtl0Base + kCtlFlushOff) {
            advanceFlushState();
            auto it = regs.find(off);
            return (it != regs.end()) ? it->second : 0U;
        }
        if (off == ctlDsppFlushReg(0U) || off == ctlDsppFlushReg(1U)) {
            auto it = regs.find(off);
            return (it != regs.end()) ? it->second : 0U;
        }
        if (corruptReadback && (off == dsppPccBase(0U) || off == dsppPccBase(1U)))
            return 0U;
        auto it = regs.find(off);
        const uint32_t v = (it != regs.end()) ? it->second : 0U;
        if (readReservedBits != 0U) {
            for (unsigned i = 0U; i < kDsppCount; ++i) {
                const uint32_t b = dsppPccBase(i);
                if (off > b && off < b + kPccLinearEnd * 4U)
                    return v | readReservedBits;
            }
        }
        return v;
    }

    void write(uint32_t off, uint32_t val) {
        assert(pccWriteAllowed(off, val));
        writes.push_back({off, val});
        if (off == dropWriteAddr) return; // simulate dropped register write
        if (off == kCtl0Base + kCtlFlushOff) {
            regs[off] |= val; // W1S hardware semantics
            flushPolls = 0U;
        } else {
            regs[off] = val;
        }
    }

    void barrier() { ++barriers; }
};

void testS315EncodingAndBounds() {
    assert(validCoeff(0));
    assert(validCoeff(kQ32One));
    assert(validCoeff(-kQ32One));
    assert(validCoeff(-4LL * kQ32One));
    assert(validCoeff(4LL * kQ32One - (1LL << 17)));
    // Reject values outside [-4.0, +4.0 - 2^-15] (prevents 18-bit wrap to -4.0!).
    assert(!validCoeff(4LL * kQ32One - (1LL << 16)));
    assert(!validCoeff(4LL * kQ32One));
    assert(!validCoeff(-4LL * kQ32One - 1LL));
    assert(!validCoeff(INT64_MIN));
    assert(!validCoeff(INT64_MAX));

    assert(encodeS315(0) == 0x00000U);
    assert(encodeS315(kQ32One) == 0x08000U);          // +1.0 (S3.15, NOT 0x40000!)
    assert(encodeS315(kQ32One / 2) == 0x04000U);      // +0.5
    assert(encodeS315(-kQ32One) == 0x38000U);         // -1.0
    assert(encodeS315(-kQ32One / 2) == 0x3c000U);     // -0.5
    assert(encodeS315(-4LL * kQ32One) == 0x20000U);   // -4.0 (min 18-bit signed)
    assert(encodeS315(4LL * kQ32One - (1LL << 17)) == 0x1ffffU); // max 18-bit signed
    // Round-to-nearest checks
    assert(encodeS315(1LL << 16) == 0x00001U);        // +0.5 LSB -> +1
    assert(encodeS315((1LL << 16) - 1) == 0x00000U);  // <0.5 LSB -> 0
    assert(encodeS315(-(1LL << 16)) == 0x3ffffU);     // -0.5 LSB -> -1
    assert(encodeS315(-1) == 0x00000U);               // tiny neg -> 0
}

void testWriteAllowlist() {
    // Allowed targets
    assert(pccWriteAllowed(dsppPccBase(0U), 1U));
    assert(pccWriteAllowed(dsppPccBase(0U) + 0x84U, 0x3ffffU));
    assert(pccWriteAllowed(dsppPccBase(1U), 0U));
    assert(pccWriteAllowed(dsppPccBase(1U) + 0x84U, 0U));
    assert(pccWriteAllowed(ctlDsppFlushReg(0U), kDsppFlushPccBit));
    assert(pccWriteAllowed(ctlDsppFlushReg(1U), kDsppFlushPccBit));
    assert(pccWriteAllowed(kCtl0Base + kCtlFlushOff, kCtlFlushDsppBit));

    // Rejected targets: unaligned, out-of-range, SSPP, INTF, DSC, LM, wrong flush bits, DSPP2/3
    assert(!pccWriteAllowed(dsppPccBase(0U) + 1U, 0U));
    assert(!pccWriteAllowed(dsppPccBase(0U) + kPccRegCount * 4U, 0U));
    assert(!pccWriteAllowed(dsppPccBase(2U), 1U));               // DSPP_2 out of range
    assert(!pccWriteAllowed(ctlDsppFlushReg(0U), 1U << 5));      // GC bit forbidden
    assert(!pccWriteAllowed(ctlDsppFlushReg(2U), kDsppFlushPccBit));
    assert(!pccWriteAllowed(kCtl0Base + kCtlFlushOff, 3U));      // VIG flush forbidden
    assert(!pccWriteAllowed(kCtl0Base + kCtlFlushOff, 1U << 31));// INTF flush forbidden
    assert(!pccWriteAllowed(kCtl0Base + kCtlFlushOff, 1U << 13));// legacy DSPP0 bit forbidden
    assert(!pccWriteAllowed(0x04014U, 0U));                      // VIG0 SRC0_ADDR forbidden
    assert(!pccWriteAllowed(0x3500cU, 0U));                      // INTF1 VSYNC forbidden
    assert(!pccWriteAllowed(kDpu0PccLen, 0U));
}

void testAffineFoldingAndColumnMajorEncoding() {
    // 1. Unity bypass
    uint32_t regs[kPccRegCount]{};
    encodePccRegs(kUnityAffine, regs);
    assert(regs[0] == 0U);
    assert(regs[4] == 0x08000U && regs[8] == 0x08000U && regs[12] == 0x08000U);

    // 2. Night Shift warm diagonal: R=1.0, G=0.875, B=0.625
    SwapMatrix warm{};
    warm.transform.q[0] = kQ32One;
    warm.transform.q[4] = (kQ32One * 7) / 8;
    warm.transform.q[8] = (kQ32One * 5) / 8;
    AffineMatrix aff{};
    assert(swapToAffine(warm, aff));
    assert(!isUnityAffine(aff) && !hasOffDiagOrOffset(aff));
    encodePccRegs(aff, regs);
    assert(regs[0] == kPccEnBit);
    assert(regs[1] == 0U && regs[2] == 0U && regs[3] == 0U);
    assert(regs[4] == 0x08000U && regs[8] == 0x07000U && regs[12] == 0x05000U);
    for (unsigned i = 13U; i < kPccRegCount; ++i) assert(regs[i] == 0U);

    // 3. Accessibility Invert Colors: y = -I * (x - 1) = -I * x + 1
    SwapMatrix invert{};
    invert.pre[0] = invert.pre[1] = invert.pre[2] = -kQ32One;
    invert.transform.q[0] = invert.transform.q[4] = invert.transform.q[8] = -kQ32One;
    assert(swapToAffine(invert, aff));
    assert(aff.offset[0] == kQ32One && aff.offset[1] == kQ32One && aff.offset[2] == kQ32One);
    encodePccRegs(aff, regs);
    assert(regs[0] == kPccEnBit);
    assert(regs[1] == 0x08000U && regs[2] == 0x08000U && regs[3] == 0x08000U);
    assert(regs[4] == 0x38000U && regs[8] == 0x38000U && regs[12] == 0x38000U);

    // 4. Asymmetric off-diagonal matrix: verify column-major PCC v4 register placement!
    //    R_out = 0.5*R + 0.25*G + 0.125*B + 0.0625
    //    G_out = -0.25*R + 1.0*G + 0.0*B  + 0.0
    //    B_out = 0.0*R   + 0.5*G + 0.75*B - 0.125
    SwapMatrix asym{};
    asym.transform = {{
        kQ32One / 2,   kQ32One / 4,  kQ32One / 8,
        -kQ32One / 4,  kQ32One,      0,
        0,             kQ32One / 2,  (kQ32One * 3) / 4,
    }};
    asym.post[0] = kQ32One / 16;
    asym.post[1] = 0;
    asym.post[2] = -kQ32One / 8;
    assert(swapToAffine(asym, aff));
    assert(hasOffDiagOrOffset(aff));
    encodePccRegs(aff, regs);
    // Constant terms (+0x04/+0x08/+0x0c)
    assert(regs[1] == 0x00800U && regs[2] == 0x00000U && regs[3] == 0x3f000U);
    // R_in column (+0x10/+0x14/+0x18): R_out=0.5, G_out=-0.25, B_out=0
    assert(regs[4] == 0x04000U && regs[5] == 0x3e000U && regs[6] == 0x00000U);
    // G_in column (+0x1c/+0x20/+0x24): R_out=0.25, G_out=1.0, B_out=0.5
    assert(regs[7] == 0x02000U && regs[8] == 0x08000U && regs[9] == 0x04000U);
    // B_in column (+0x28/+0x2c/+0x30): R_out=0.125, G_out=0, B_out=0.75
    assert(regs[10] == 0x01000U && regs[11] == 0x00000U && regs[12] == 0x06000U);

    // 5. Overflow in M*pre + post rejected cleanly
    SwapMatrix ovf{};
    ovf.transform.q[0] = 2LL * kQ32One;
    ovf.pre[0] = 2LL * kQ32One;
    ovf.post[0] = kQ32One; // 2*2 + 1 = +5.0 > +4.0!
    assert(!swapToAffine(ovf, aff));
}

void testControllerLifecycleSaveRestoreAndErrors() {
    MockMdss mdss{};
    MockDpu dpu{};

    // Seed non-zero UEFI factory PCC state on DSPP_0/1 to prove save & exact restore!
    dpu.regs[dsppPccBase(0U)] = 1U;
    dpu.regs[dsppPccBase(0U) + 0x10U] = 0x07f00U;
    dpu.regs[dsppPccBase(1U)] = 1U;
    dpu.regs[dsppPccBase(1U) + 0x10U] = 0x07f00U;

    ProbeSnapshot snap{};
    assert(probeHardware(mdss, dpu, snap));
    assert(snap.valid && snap.topologyOk && snap.mdssHwVer == 0x80000000U);
    assert(snap.dsppPccOp[0] == 1U && snap.dsppPccDiag[0][0] == 0x07f00U);

    Controller ctrl{};
    auto sleep = [&](unsigned ms) { dpu.sleeps += ms; };

    // 1. Apply Night Shift warm matrix
    SwapMatrix warm{};
    warm.transform.q[0] = kQ32One;
    warm.transform.q[4] = (kQ32One * 3) / 4;
    warm.transform.q[8] = kQ32One / 2;
    assert(ctrl.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::Ok);
    assert(ctrl.saved && ctrl.active && !ctrl.dirty && ctrl.flushed == 1U);
    // Verify BOTH DSPP_0 & DSPP_1 programmed identically + sub-flush + BIT(29)
    assert(dpu.regs[dsppPccBase(0U)] == 1U && dpu.regs[dsppPccBase(1U)] == 1U);
    assert(dpu.regs[dsppPccBase(0U) + 0x20U] == 0x06000U);
    assert(dpu.regs[dsppPccBase(1U) + 0x30U] == 0x04000U);
    assert(dpu.barriers == 3U);
    // Last 3 writes must be CTL_DSPP_0_FLUSH=0x10, CTL_DSPP_1_FLUSH=0x10, CTL_FLUSH=BIT(29)!
    const size_t nw = dpu.writes.size();
    assert(nw == kDsppCount * kPccRegCount + 3U);
    assert(dpu.writes[nw - 3U] == std::make_pair(ctlDsppFlushReg(0U), kDsppFlushPccBit));
    assert(dpu.writes[nw - 2U] == std::make_pair(ctlDsppFlushReg(1U), kDsppFlushPccBit));
    assert(dpu.writes[nw - 1U] == std::make_pair(kCtl0Base + kCtlFlushOff, kCtlFlushDsppBit));

    // 2. Deduplication: identical matrix emits 0 MMIO writes!
    assert(ctrl.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::NoOp);
    assert(dpu.writes.size() == nw && ctrl.flushed == 1U);

    // 3. Reset to unity via nullptr -> restores exact saved UEFI PCC registers!
    assert(ctrl.apply(dpu, sleep, nullptr, 0U, 0U) == ApplyStatus::Ok);
    assert(!ctrl.active && !ctrl.dirty && ctrl.flushed == 2U);
    assert(dpu.regs[dsppPccBase(0U)] == 1U && dpu.regs[dsppPccBase(0U) + 0x10U] == 0x07f00U);
    assert(dpu.regs[dsppPccBase(1U)] == 1U && dpu.regs[dsppPccBase(1U) + 0x10U] == 0x07f00U);

    // 4. Real gaokun3 UEFI resident BIT(29) (0x20000000U) while CTL_DSPP_0/1_FLUSH
    //    PCC bits clear cleanly: MUST SUCCEED with zero timeout!
    dpu.regs[kCtl0Base + kCtlFlushOff] = kCtlFlushDsppBit;
    dpu.stickyBit29 = true;
    assert(ctrl.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::Ok);
    assert(ctrl.lastBit29Resident && ctrl.active && !ctrl.dirty && ctrl.timeouts == 0U);
    assert(ctrl.apply(dpu, sleep, nullptr, 0U, 0U) == ApplyStatus::Ok);
    assert(!ctrl.active && ctrl.timeouts == 0U);

    // 5. Sticky per-pipe PCC sub-flush timeout -> ZERO PCC writes, dirty=true;
    //    2nd consecutive HW fault latches faultLatched -> O(1) zero-sleep short-circuit!
    dpu.stickyBit29 = false;
    dpu.regs[kCtl0Base + kCtlFlushOff] = 0U;
    dpu.regs[ctlDsppFlushReg(0U)] = kDsppFlushPccBit;
    dpu.stickySubFlush = true;
    const size_t beforeTo = dpu.writes.size();
    assert(ctrl.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::Timeout);
    assert(dpu.writes.size() == beforeTo && ctrl.timeouts == 1U && ctrl.dirty && !ctrl.faultLatched);
    assert(ctrl.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::Timeout);
    assert(dpu.writes.size() == beforeTo && ctrl.timeouts == 2U && ctrl.faultLatched);
    const unsigned sleepsAfterLatch = dpu.sleeps;
    assert(ctrl.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::FaultLatched);
    assert(dpu.sleeps == sleepsAfterLatch && dpu.writes.size() == beforeTo);

    // 6. Fresh controller: readback error + clean retry clears consecutiveFaults.
    Controller ctrl2{};
    dpu.stickySubFlush = false;
    dpu.regs[ctlDsppFlushReg(0U)] = 0U;
    dpu.regs[ctlDsppFlushReg(1U)] = 0U;
    dpu.corruptReadback = true;
    assert(ctrl2.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::ReadbackError);
    assert(ctrl2.readbackErrors == 1U && ctrl2.dirty && !ctrl2.faultLatched);
    dpu.corruptReadback = false;
    assert(ctrl2.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::Ok);
    assert(!ctrl2.dirty && ctrl2.active && ctrl2.consecutiveFaults == 0U && ctrl2.flushed == 1U);

    // 7. ensureSaved() UINT32_MAX read fault MUST reject without poisoning originalPcc!
    dpu.regs[dsppPccBase(0U)] = 1U;
    dpu.regs[dsppPccBase(0U) + 0x10U] = 0x07f00U;
    dpu.regs[dsppPccBase(1U)] = 1U;
    dpu.regs[dsppPccBase(1U) + 0x10U] = 0x07f00U;
    Controller ctrl3{};
    dpu.faultReadAddr = dsppPccBase(1U) + 0x10U;
    const size_t beforeFaultRead = dpu.writes.size();
    assert(ctrl3.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::NotReady);
    assert(!ctrl3.saved && dpu.writes.size() == beforeFaultRead);
    assert(ctrl3.originalPcc[0][0] == 0U && ctrl3.originalPcc[1][4] == 0U);
    dpu.faultReadAddr = UINT32_MAX;
    assert(ctrl3.apply(dpu, sleep, &warm, 0U, 0U) == ApplyStatus::Ok);
    assert(ctrl3.saved && ctrl3.originalPcc[0][4] == 0x07f00U && ctrl3.originalPcc[1][4] == 0x07f00U);

    // 8. Bad function/index and out-of-range coefficients rejected with 0 MMIO writes
    const size_t beforeBad = dpu.writes.size();
    assert(ctrl2.apply(dpu, sleep, &warm, 4U, 0U) == ApplyStatus::BadArgument);
    SwapMatrix bad{};
    bad.transform.q[0] = 8LL * kQ32One;
    assert(ctrl2.apply(dpu, sleep, &bad, 0U, 0U) == ApplyStatus::Unsupported);
    assert(dpu.writes.size() == beforeBad && ctrl2.denied == 2U);

    // 9. Topology mismatch refuses writes safely
    dpu.regs[kCtl0Base + kCtlFetchPipeOff] = 0U;
    assert(ctrl2.apply(dpu, sleep, nullptr, 0U, 0U) == ApplyStatus::NotReady);
    assert(dpu.writes.size() == beforeBad && ctrl2.dirty);
}

void testNightShiftBootRefBlankingAndDualComposition() {
    MockDpu dpu{};
    // Seed UEFI factory PCC state to verify exact save/restore across dual sources
    dpu.regs[dsppPccBase(0U)] = 1U;
    dpu.regs[dsppPccBase(0U) + 0x10U] = 0x07e00U;
    dpu.regs[dsppPccBase(1U)] = 1U;
    dpu.regs[dsppPccBase(1U) + 0x10U] = 0x07e00U;

    // 1. Matrix inverse edge cases
    Matrix inv{};
    assert(invertMatrixQ32(kUnityMatrix, inv));
    for (unsigned i = 0U; i < 9U; ++i) assert(inv.q[i] == kUnityMatrix.q[i]);

    Matrix diagHalf{{kQ32One / 2, 0, 0, 0, kQ32One / 2, 0, 0, 0, kQ32One / 2}};
    assert(invertMatrixQ32(diagHalf, inv));
    assert(inv.q[0] == 2LL * kQ32One && inv.q[4] == 2LL * kQ32One && inv.q[8] == 2LL * kQ32One);

    Matrix singular{{kQ32One, 0, 0, 0, kQ32One, 0, 0, 0, 0}};
    assert(!invertMatrixQ32(singular, inv));

    Matrix tinyDiag{{kQ32One, 0, 0, 0, kQ32One, 0, 0, 0, kQ32One / 10}}; // inverse=10.0 > 4.0
    assert(!invertMatrixQ32(tinyDiag, inv));

    // 2. Real macOS 27.3 location=9 fixtures (non-identity boot adaptation -> warm -> off)
    const Matrix boot{{
        0x00000000e93ec600LL, 0x00000000135d7980LL, 0x000000000363c088LL,
        -0x0000000000eb6c4bLL, 0x00000000d904d800LL, 0x000000000071a262LL,
        -0x0000000001d75250LL, -0x0000000006b20000LL, 0x00000000b74e0000LL,
    }};
    const Matrix warm{{
        0x00000000a69c0000LL, 0x000000004fa80000LL, 0x0000000009bc0000LL,
        -0x0000000003d60000LL, 0x0000000061be0000LL, 0x0000000000ce0000LL,
        -0x0000000004a00000LL, -0x000000000e7c0000LL, 0x0000000022540000LL,
    }};
    const Matrix blank{};
    assert(isZeroMatrix(blank) && !isZeroMatrix(boot));

    Controller ctrl{};
    auto sleep = [&](unsigned ms) { dpu.sleeps += ms; };

    // Non-loc=9 and nullptr rejected safely with 0 MMIO writes
    assert(ctrl.applyDisplayMatrix(dpu, sleep, 0U, &boot) == ApplyStatus::Unsupported);
    assert(ctrl.nsOtherLocCalls == 1U && !ctrl.nsRefValid && dpu.writes.empty());
    assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, nullptr) == ApplyStatus::BadArgument);
    assert(ctrl.denied == 1U && !ctrl.nsRefValid && dpu.writes.empty());

    // All-zero blanking matrix before boot ref must be ignored (never sets nsRefValid or writes MMIO)
    assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &blank) == ApplyStatus::NoOp);
    assert(ctrl.nsBlankCalls == 1U && !ctrl.nsRefValid && dpu.writes.empty());

    // Singular boot matrix rejected without consuming nsRefValid
    assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &singular) == ApplyStatus::Unsupported);
    assert(!ctrl.nsRefValid && dpu.writes.empty());

    // Boot adaptation baseline captured -> nsRel = identity -> NoOp with 0 MMIO writes!
    assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &boot) == ApplyStatus::NoOp);
    assert(ctrl.nsRefValid && !ctrl.active && dpu.writes.empty());
    assert(ctrl.composedDiag[0] == 0x08000U && ctrl.composedDiag[1] == 0x08000U && ctrl.composedDiag[2] == 0x08000U);

    // Night Shift ON (warm) -> warm relative PCC programmed to both DSPPs!
    assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &warm) == ApplyStatus::Ok);
    assert(ctrl.active && ctrl.flushed == 1U);
    assert(dpu.regs[dsppPccBase(0U)] == 1U && dpu.regs[dsppPccBase(1U)] == 1U);
    // Warm tint: red gain > green gain > blue gain > 0
    assert(ctrl.composedDiag[0] > ctrl.composedDiag[1] && ctrl.composedDiag[1] > ctrl.composedDiag[2]);
    assert(ctrl.composedDiag[2] > 0U && ctrl.composedDiag[2] < 0x04000U);
    const uint32_t warmDspp0B = dpu.regs[dsppPccBase(0U) + 0x30U];

    // Display blanking while Night Shift active MUST keep warm PCC untouched (no blackout!)
    const size_t writesAfterWarm = dpu.writes.size();
    assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &blank) == ApplyStatus::NoOp);
    assert(ctrl.nsBlankCalls == 2U && ctrl.active && dpu.writes.size() == writesAfterWarm);
    assert(dpu.regs[dsppPccBase(0U) + 0x30U] == warmDspp0B);

    // Accessibility Color Filter (0.5x red scale + 0.125 post offset) composed ON TOP of Night Shift:
    //   y = M_ax * (M_ns_rel * x) + o_ax
    SwapMatrix ax{};
    ax.transform = {{kQ32One / 2, 0, 0, 0, kQ32One, 0, 0, 0, kQ32One}};
    ax.post[0] = kQ32One / 8;
    assert(ctrl.apply(dpu, sleep, &ax, 2U, 0U) == ApplyStatus::Ok);
    assert(ctrl.active && ctrl.flushed == 2U);
    assert(dpu.regs[dsppPccBase(0U) + 0x04U] == 0x01000U); // C_R = +0.125 preserved
    assert(dpu.regs[dsppPccBase(0U) + 0x10U] < 0x06000U);  // R_R halved by M_ax!
    assert(dpu.regs[dsppPccBase(0U) + 0x30U] == warmDspp0B); // B_B unchanged by R-only M_ax

    // Overflow during composition (2.5x AX on top of 2.5x NS = 6.25 > 4.0) rejected cleanly
    {
        AffineMatrix ax25 = kUnityAffine;
        ax25.m.q[0] = (kQ32One * 5) / 2;
        Matrix ns25 = kUnityMatrix;
        ns25.q[0] = (kQ32One * 5) / 2;
        AffineMatrix ovfOut{};
        assert(!combineAffine(ax25, ns25, ovfOut));
    }
    // Also verify controller rejects composition overflow with 0 MMIO writes & preserved state
    {
        Controller ctrlOvf{};
        MockDpu dpuOvf{};
        auto sleepOvf = [&](unsigned ms) { dpuOvf.sleeps += ms; };
        Matrix nsBase = kUnityMatrix;
        assert(ctrlOvf.applyDisplayMatrix(dpuOvf, sleepOvf, kNightShiftLocation, &nsBase) == ApplyStatus::NoOp);
        Matrix nsBoost = kUnityMatrix;
        nsBoost.q[0] = (kQ32One * 5) / 2; // 2.5x
        assert(ctrlOvf.applyDisplayMatrix(dpuOvf, sleepOvf, kNightShiftLocation, &nsBoost) == ApplyStatus::Ok);
        SwapMatrix axHuge{};
        axHuge.transform = {{(kQ32One * 5) / 2, 0, 0, 0, kQ32One, 0, 0, 0, kQ32One}}; // 2.5 * 2.5 = 6.25 > 4.0
        const size_t writesBeforeOvf = dpuOvf.writes.size();
        assert(ctrlOvf.apply(dpuOvf, sleepOvf, &axHuge, 2U, 0U) == ApplyStatus::Unsupported);
        assert(dpuOvf.writes.size() == writesBeforeOvf && ctrlOvf.denied == 1U);
    }

    // Night Shift turned OFF (returns to boot ref) while Accessibility still ON -> keeps AX only!
    assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &boot) == ApplyStatus::Ok);
    assert(ctrl.active && ctrl.flushed == 3U);
    assert(dpu.regs[dsppPccBase(0U) + 0x10U] == 0x04000U); // pure AX R_R = 0.5
    assert(dpu.regs[dsppPccBase(0U) + 0x30U] == 0x08000U); // B_B back to 1.0

    // Accessibility turned OFF (nullptr) -> BOTH neutral -> restores exact saved UEFI PCC!
    assert(ctrl.apply(dpu, sleep, nullptr, 2U, 0U) == ApplyStatus::Ok);
    assert(!ctrl.active && ctrl.flushed == 4U);
    assert(dpu.regs[dsppPccBase(0U)] == 1U && dpu.regs[dsppPccBase(0U) + 0x10U] == 0x07e00U);
    assert(dpu.regs[dsppPccBase(1U)] == 1U && dpu.regs[dsppPccBase(1U) + 0x10U] == 0x07e00U);

    // Sub-LSB delta around boot ref (quantizes to exact S3.15 unity) stays NoOp!
    Matrix nearBoot = boot;
    nearBoot.q[0] += 1000LL; // ~2.3e-7 << 1 S3.15 LSB
    const size_t writesBeforeNear = dpu.writes.size();
    assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &nearBoot) == ApplyStatus::NoOp);
    assert(!ctrl.active && dpu.writes.size() == writesBeforeNear);
}

void testZeroOutputBlackScreenGuardsAndCoeffReadback() {
    // 1. Sub-LSB Q32.32 loc=9 matrix {1, 1, 1} quantizes to all-zero S3.15:
    //    must be rejected BEFORE establishing nsRefValid and AFTER establishing unity nsRef,
    //    even while Invert Colors (+1 offset) is active, with 0 MMIO writes and state intact!
    {
        MockDpu dpu{};
        Controller ctrl{};
        auto sleep = [&](unsigned ms) { dpu.sleeps += ms; };
        const Matrix subLsb{{1LL, 0, 0, 0, 1LL, 0, 0, 0, 1LL}};

        // Before nsRefValid: ignored cleanly, does not establish nsRefValid
        assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &subLsb) == ApplyStatus::NoOp);
        assert(!ctrl.nsRefValid && ctrl.nsBlankCalls == 1U && ctrl.denied == 1U && dpu.writes.empty());

        // Establish unity nsRef, then apply valid warm matrix
        assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &kUnityMatrix) == ApplyStatus::NoOp);
        assert(ctrl.nsRefValid && dpu.writes.empty());
        Matrix warmNs{{kQ32One, 0, 0, 0, (kQ32One * 3) / 4, 0, 0, 0, kQ32One / 2}};
        assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &warmNs) == ApplyStatus::Ok);
        assert(ctrl.active && ctrl.flushed == 1U);
        const size_t writesAfterWarm = dpu.writes.size();

        // Replay sub-LSB {1, 1, 1} on loc=9 -> 0 MMIO writes, warm state preserved!
        assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &subLsb) == ApplyStatus::NoOp);
        assert(dpu.writes.size() == writesAfterWarm && ctrl.active);
        assert(ctrl.nsBlankCalls == 2U && ctrl.denied == 2U);
        assert(ctrl.composedDiag[0] == 0x08000U && ctrl.composedDiag[1] == 0x06000U && ctrl.composedDiag[2] == 0x04000U);

        // Even with Invert Colors (offset=+1) active, sub-LSB loc=9 MUST NOT produce a whiteout!
        SwapMatrix invert{};
        invert.pre[0] = invert.pre[1] = invert.pre[2] = -kQ32One;
        invert.transform.q[0] = invert.transform.q[4] = invert.transform.q[8] = -kQ32One;
        assert(ctrl.apply(dpu, sleep, &invert, 2U, 0U) == ApplyStatus::Ok);
        const size_t writesAfterInv = dpu.writes.size();
        assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &subLsb) == ApplyStatus::NoOp);
        assert(dpu.writes.size() == writesAfterInv && ctrl.denied == 3U);

        // Subsequent valid warm matrix still applies cleanly
        Matrix warmerNs{{kQ32One, 0, 0, 0, (kQ32One * 5) / 8, 0, 0, 0, kQ32One / 4}};
        assert(ctrl.applyDisplayMatrix(dpu, sleep, kNightShiftLocation, &warmerNs) == ApplyStatus::Ok);
        assert(ctrl.active && ctrl.flushed == 3U);
    }

    // 2. Slot 343 SwapMatrix all-zero & sub-LSB black-screen replays:
    //    0 MMIO writes, previous state preserved, subsequent Grayscale applies cleanly!
    {
        MockDpu dpu{};
        Controller ctrl{};
        auto sleep = [&](unsigned ms) { dpu.sleeps += ms; };
        SwapMatrix warmAx{};
        warmAx.transform = {{kQ32One, 0, 0, 0, (kQ32One * 3) / 4, 0, 0, 0, kQ32One / 2}};
        assert(ctrl.apply(dpu, sleep, &warmAx, 2U, 0U) == ApplyStatus::Ok);
        const size_t writesBeforeZero = dpu.writes.size();

        const SwapMatrix zeroSwap{};
        assert(ctrl.apply(dpu, sleep, &zeroSwap, 2U, 0U) == ApplyStatus::Unsupported);
        assert(dpu.writes.size() == writesBeforeZero && ctrl.denied == 1U && ctrl.active);
        assert(ctrl.composedDiag[0] == 0x08000U && ctrl.composedDiag[1] == 0x06000U && ctrl.composedDiag[2] == 0x04000U);

        SwapMatrix subLsbSwap{};
        subLsbSwap.transform = {{1LL, 0, 0, 0, 1LL, 0, 0, 0, 1LL}};
        assert(ctrl.apply(dpu, sleep, &subLsbSwap, 2U, 0U) == ApplyStatus::Unsupported);
        assert(dpu.writes.size() == writesBeforeZero && ctrl.denied == 2U && ctrl.active);

        // Direct defensive guard inside commitComposed()
        AffineMatrix zeroAff{};
        assert(ctrl.commitComposed(dpu, sleep, zeroAff) == ApplyStatus::Unsupported);
        assert(dpu.writes.size() == writesBeforeZero && ctrl.denied == 3U);

        // Subsequent valid Grayscale SwapMatrix applies cleanly
        SwapMatrix gray{};
        const int64_t rW = (kQ32One * 3) / 10, gW = (kQ32One * 6) / 10, bW = kQ32One / 10;
        gray.transform = {{rW, gW, bW, rW, gW, bW, rW, gW, bW}};
        assert(ctrl.apply(dpu, sleep, &gray, 2U, 0U) == ApplyStatus::Ok);
        assert(ctrl.active && ctrl.flushed == 2U);
    }

    // 3. Dropped coefficient write to DSPP_1 + 0x30 (blue diag = 0 while PCC_OP = 1):
    //    detected as ReadbackError, dirty stays true, appliedRegs NOT poisoned,
    //    identical retry rewrites both pipes & recovers cleanly!
    //    Also verifies reserved upper bits [31:18] on readback are masked by 0x3ffffU.
    {
        MockDpu dpu{};
        Controller ctrl{};
        auto sleep = [&](unsigned ms) { dpu.sleeps += ms; };
        SwapMatrix warm{};
        warm.transform = {{kQ32One, 0, 0, 0, (kQ32One * 3) / 4, 0, 0, 0, kQ32One / 2}};

        dpu.dropWriteAddr = dsppPccBase(1U) + 0x30U;
        assert(ctrl.apply(dpu, sleep, &warm, 2U, 0U) == ApplyStatus::ReadbackError);
        assert(ctrl.readbackErrors == 1U && ctrl.dirty && !ctrl.active && !ctrl.faultLatched);
        assert(ctrl.flushed == 0U && ctrl.appliedRegs[12] == 0U);
        assert(dpu.regs[dsppPccBase(1U)] == 1U && dpu.regs[dsppPccBase(1U) + 0x30U] == 0U);

        // Identical retry with write restored + upper reserved bits set in hardware readback
        dpu.dropWriteAddr = UINT32_MAX;
        dpu.readReservedBits = 0xfffc0000U;
        assert(ctrl.apply(dpu, sleep, &warm, 2U, 0U) == ApplyStatus::Ok);
        assert(!ctrl.dirty && ctrl.active && ctrl.consecutiveFaults == 0U && ctrl.flushed == 1U);
        assert(dpu.regs[dsppPccBase(1U) + 0x30U] == 0x04000U);
        assert(ctrl.appliedRegs[12] == 0x04000U);

        // Read fault (UINT32_MAX) on a coefficient register during readback MUST fail even if expected == 0x3ffffU
        SwapMatrix negLsb{};
        negLsb.transform = {{kQ32One, 0, 0, 0, kQ32One, 0, 0, 0, -(1LL << 17)}}; // B_B = 0x3ffffU
        dpu.readReservedBits = 0U;
        dpu.faultReadAddr = dsppPccBase(1U) + 0x30U;
        assert(ctrl.apply(dpu, sleep, &negLsb, 2U, 0U) == ApplyStatus::ReadbackError);
        assert(ctrl.readbackErrors == 2U && ctrl.dirty && ctrl.consecutiveFaults == 1U);
        dpu.faultReadAddr = UINT32_MAX;
        assert(ctrl.apply(dpu, sleep, &negLsb, 2U, 0U) == ApplyStatus::Ok);
        assert(!ctrl.dirty && ctrl.consecutiveFaults == 0U && ctrl.flushed == 2U);
    }
}

} // namespace

int main() {
    testS315EncodingAndBounds();
    testWriteAllowlist();
    testAffineFoldingAndColumnMajorEncoding();
    testControllerLifecycleSaveRestoreAndErrors();
    testNightShiftBootRefBlankingAndDualComposition();
    testZeroOutputBlackScreenGuardsAndCoeffReadback();
    puts("PASS gaokun_dpu_pcc_host");
    return 0;
}
