// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpProbe.cpp: Milestone-1 DP0 AUX probe orchestration for SC8280XP
// gaokun3. Platform-independent C++17: no IOKit, no STL, no libc, no floats.
//
// Sequence and citations are in GaokunDpRegs.h and the three research notes
// under artifacts/ego128/dp/research/:
//   qmp0-dp-aux.md       - QMP0 v5 combo / qmp_v4_dp_aux_init minimal path
//   clocks-power-sbu.md  - DISPCC/GCC clocks, shared GDSC rules, GPIO164
//   aux-edid.md          - polled QCOM AUX, AHB ACK/MASK, E-DDC details
//
// Safety rules enforced here:
//   * No MMIO is written unless the gate (boot-arg/EC/USB3) says run.
//   * Shared DISPCC AHB / XO / MDSS_GDSC / RPMh MMCX are read-only checks;
//     if they are not in the expected running state, abort before writing.
//   * ADSP SMMU, DSI, DPU, link/pixel clocks and DP link training are never
//     touched.
//   * Only registers actually modified are snapshotted and restored. Every
//     poll has a finite iteration count derived from a microsecond budget.

#include "GaokunDpProbe.h"

namespace GaokunDp {
namespace {

// --------------------------------------------------------------------------
// Small fixed-buffer text helpers (no libc, no formatting floats).
// --------------------------------------------------------------------------
struct TextSink {
    char *buf;
    size_t cap;
    size_t len;

    TextSink(char *b, size_t c) : buf(b), cap(c), len(0) {
        if (buf != nullptr && cap > 0u) buf[0] = '\0';
    }
    void putc(char c) {
        if (buf == nullptr || cap == 0u) return;
        if (len + 1u < cap) {
            buf[len++] = c;
            buf[len] = '\0';
        }
    }
    void puts(const char *s) {
        if (s == nullptr) return;
        while (*s != '\0') putc(*s++);
    }
    void u32(uint32_t v) {
        char tmp[10];
        uint32_t n = 0;
        if (v == 0u) { putc('0'); return; }
        while (v != 0u && n < sizeof(tmp)) {
            tmp[n++] = (char)('0' + (v % 10u));
            v /= 10u;
        }
        while (n > 0u) putc(tmp[--n]);
    }
    void i32(int32_t v) {
        if (v < 0) { putc('-'); u32((uint32_t)(-(v + 1)) + 1u); }
        else u32((uint32_t)v);
    }
    void hex32(uint32_t v) {
        static const char d[] = "0123456789abcdef";
        puts("0x");
        for (int shift = 28; shift >= 0; shift -= 4) putc(d[(v >> shift) & 0x0fu]);
    }
    void key(const char *k) { puts(k); putc('='); }
    void ku(const char *k, uint32_t v) { key(k); u32(v); }
    void kh(const char *k, uint32_t v) { key(k); hex32(v); }
    void ks(const char *k, const char *v) { key(k); puts(v); }
    void kc(const char *k, bool v) { key(k); putc(v ? '1' : '0'); }
    void sep() { putc(' '); }
    void nl() { putc('\n'); }
};

void setDetail(DpProbeResult &res, const char *detail) {
    size_t i = 0;
    if (detail != nullptr) {
        while (detail[i] != '\0' && i + 1u < sizeof(res.detail)) {
            res.detail[i] = detail[i];
            ++i;
        }
    }
    res.detail[i] = '\0';
}

inline bool badRead(uint32_t v) { return v == kMmioReadInvalid; }

// --------------------------------------------------------------------------
// Exec: one probe attempt + rollback state.
// --------------------------------------------------------------------------
struct Exec : DpProbeResources {
    const MmioBus &bus;
    const DpProbeRequest &req;
    DpProbeResult &res;
    DpAux *aux = nullptr;

    Exec(const MmioBus &b, const DpProbeRequest &r, DpProbeResult &o)
        : bus(b), req(r), res(o) {}

    uint32_t rd(uint32_t addr) const { return bus.read32(bus.ctx, addr); }
    void wr(uint32_t addr, uint32_t value) const { bus.write32(bus.ctx, addr, value); }
    void delay(uint32_t us) const { if (us != 0u) bus.delayUs(bus.ctx, us); }

    DpProbeStatus fail(DpProbeStatus s, const char *why) {
        setDetail(res, why);
        return s;
    }

    // ---------------- preflight (read-only; no writes) ----------------
    DpProbeStatus preflight() {
        bool ok = true;
        auto reqRead = [&](uint32_t addr) -> uint32_t {
            const uint32_t v = rd(addr);
            if (badRead(v)) ok = false;
            return v;
        };
        res.xoCbcr = reqRead(kDispcc0Base + kDispccRegXoCbcr);
        res.mdssGdscr = reqRead(kDispcc0Base + kDispccRegMdssGdscr);
        res.ahbCbcr = reqRead(kDispcc0Base + kDispccRegMdssAhbCbcr);
        res.ahbCmd = reqRead(kDispcc0Base + kDispccRegMdssAhbCmd);
        res.ahbCfg = reqRead(kDispcc0Base + kDispccRegMdssAhbCfg);
        res.coreBcr = reqRead(kDispcc0Base + kDispccRegMdssCoreBcr);
        res.usb30Gdscr = reqRead(kGccBase + bus.port->gccUsb30Gdsc);
        // Optional diagnostics: read but never fail the probe if unmapped.
        const uint32_t int2 = rd(kDispcc0Base + kDispccRegMdssInt2Gdscr);
        res.mdssInt2Gdscr = badRead(int2) ? 0u : int2;

        // Save original TLMM state before any write; if unreadable abort.
        res.sbuCtlBefore = reqRead(tlmmGpioCtlAddr(bus.port->sbuGpio));
        res.sbuIoBefore = reqRead(tlmmGpioIoAddr(bus.port->sbuGpio));
        if (!ok) return fail(DpProbeStatus::FailedPreflight, "mmio_read_invalid");
        res.sbuSaved = true;

        // [clocks-power-sbu.md 搂3.4/搂5.4] Shared-resource preconditions.
        // Never repair these here: they gate the internal panel and USB2/3.
        if ((res.xoCbcr & kCbcrClockEnable) == 0u)
            return fail(DpProbeStatus::FailedPreflight, "xo_clock_off");
        if ((res.mdssGdscr & kGdscPwrOnBit) == 0u)
            return fail(DpProbeStatus::FailedPreflight, "mdss_gdsc_off");
        if (((res.ahbCbcr & kCbcrClockEnable) == 0u) || ((res.ahbCbcr & kCbcrClkOff) != 0u))
            return fail(DpProbeStatus::FailedPreflight, "mdss_ahb_not_running");
        if ((res.coreBcr & 1u) != 0u)
            return fail(DpProbeStatus::FailedPreflight, "mdss_core_bcr_asserted");
        if ((res.usb30Gdscr & kGdscPwrOnBit) == 0u ||
            (res.usb30Gdscr & kGdscSwCollapseBit) != 0u)
            return fail(DpProbeStatus::FailedPreflight, "usb30_gdsc_not_on");
        return DpProbeStatus::Ok;
    }

    // ---------------- clock helpers ----------------
    static bool cbcrRunning(uint32_t v) {
        return (v & kCbcrClockEnable) != 0u &&
               (((v & kCbcrClkOff) == 0u) ||
                ((v & kCbcrNocFsmMask) == kCbcrNocFsmOn));
    }

    bool waitCbcrRunning(uint32_t addr, uint32_t &outVal) {
        const uint32_t step = (kClockPollStepUs == 0u) ? 1u : kClockPollStepUs;
        uint32_t elapsed = 0;
        for (;;) {
            const uint32_t v = rd(addr);
            if (badRead(v)) { outVal = kMmioReadInvalid; return false; }
            outVal = v;
            if (cbcrRunning(v)) return true;
            if (elapsed >= kClockTimeoutUs) return false;
            uint32_t d = step;
            if (d > kClockTimeoutUs - elapsed) d = kClockTimeoutUs - elapsed;
            delay(d);
            elapsed += d;
        }
    }

    bool waitClockOff(uint32_t addr) {
        const uint32_t step = (kClockPollStepUs == 0u) ? 1u : kClockPollStepUs;
        uint32_t elapsed = 0;
        for (;;) {
            const uint32_t v = rd(addr);
            if (badRead(v)) return false;
            if ((v & kCbcrClockEnable) == 0u && (v & kCbcrClkOff) != 0u) return true;
            if (elapsed >= kClockTimeoutUs) return false;
            uint32_t d = step;
            if (d > kClockTimeoutUs - elapsed) d = kClockTimeoutUs - elapsed;
            delay(d);
            elapsed += d;
        }
    }

    DpProbeStatus acquireClocks() {
        // DISPCC0 DP0 AUX branch: the only DP0 clock M1 needs to newly enable.
        res.auxCbcrBefore = rd(kDispcc0Base + bus.port->dispccAuxCbcr);
        res.auxCmdBefore = rd(kDispcc0Base + bus.port->dispccAuxCmdRcg);
        res.auxCfgBefore = rd(kDispcc0Base + bus.port->dispccAuxCfgRcg);
        if (badRead(res.auxCbcrBefore) || badRead(res.auxCmdBefore) || badRead(res.auxCfgBefore))
            return fail(DpProbeStatus::FailedClock, "aux_clock_read_invalid");
        uint32_t after = res.auxCbcrBefore;
        if ((res.auxCbcrBefore & kCbcrClockEnable) == 0u) {
            wr(kDispcc0Base + bus.port->dispccAuxCbcr, res.auxCbcrBefore | kCbcrClockEnable);
            auxClockAcquired = true;
            res.auxClockAcquired = true;
            if (!waitCbcrRunning(kDispcc0Base + bus.port->dispccAuxCbcr, after)) {
                res.auxCbcrAfter = after;
                return fail(DpProbeStatus::FailedClock,
                            ((after == kMmioReadInvalid) ? "aux_clock_read_invalid"
                                                        : "aux_clock_stuck"));
            }
        } else if (cbcrRunning(res.auxCbcrBefore)) {
            res.auxClockAlreadyOn = true;
        } else {
            if (!waitCbcrRunning(kDispcc0Base + bus.port->dispccAuxCbcr, after)) {
                res.auxCbcrAfter = after;
                return fail(DpProbeStatus::FailedClock, "aux_clock_stuck");
            }
        }
        res.auxCbcrAfter = rd(kDispcc0Base + bus.port->dispccAuxCbcr);
        res.auxCmdAfter = rd(kDispcc0Base + bus.port->dispccAuxCmdRcg);
        res.auxCfgAfter = rd(kDispcc0Base + bus.port->dispccAuxCfgRcg);
        if (badRead(res.auxCbcrAfter) || !cbcrRunning(res.auxCbcrAfter))
            return fail(DpProbeStatus::FailedClock, "aux_clock_not_running");
        // Root-off is recorded above via auxCmdAfter; we do not force the
        // shared RCG in M1 (TODO(verify): root may be kept on by bootloader;
        // if not, this probe fails safely at aux_clock_not_running).

        // GCC QMP0 branches: aux, ref, com_aux, pipe. Order follows existing
        // GaokunCoverPhy::ClockVotes and Linux clk_bulk_enable order.
        res.gccAuxCbcrBefore = rd(kGccBase + bus.port->gccAuxCbcr);
        res.gccRefCbcrBefore = rd(kGccBase + bus.port->gccRefCbcr);
        res.gccComAuxCbcrBefore = rd(kGccBase + bus.port->gccComAuxCbcr);
        res.gccPipeCbcrBefore = rd(kGccBase + bus.port->gccPipeCbcr);
        if (badRead(res.gccAuxCbcrBefore) || badRead(res.gccRefCbcrBefore) ||
            badRead(res.gccComAuxCbcrBefore) || badRead(res.gccPipeCbcrBefore))
            return fail(DpProbeStatus::FailedClock, "gcc_clock_read_invalid");

        auto acquireBranch = [&](uint32_t addr, uint32_t before, uint32_t &post,
                                 bool &acquired, bool pipe, const char *stuckName) -> bool {
            uint32_t v = before;
            if ((before & kCbcrClockEnable) == 0u) {
                wr(addr, before | kCbcrClockEnable);
                acquired = true;
                if (pipe) {
                    delay(kPipeSettleUs);
                    v = rd(addr);
                } else if (!waitCbcrRunning(addr, v)) {
                    post = v;
                    return false;
                }
            } else if (!pipe && !cbcrRunning(before)) {
                if (!waitCbcrRunning(addr, v)) { post = v; return false; }
            } else if (pipe) {
                delay(kPipeSettleUs);
                v = rd(addr);
            }
            post = (v == before) ? rd(addr) : v;
            if (badRead(post) || (post & kCbcrClockEnable) == 0u ||
                (!pipe && !cbcrRunning(post))) {
                setDetail(res, stuckName);
                return false;
            }
            return true;
        };

        const bool auxOk = acquireBranch(
            kGccBase + bus.port->gccAuxCbcr,
            res.gccAuxCbcrBefore, res.gccAuxCbcrAfter,
            gccAuxAcquired, false, "gcc_aux_clock_stuck");
        res.gccAuxAcquired = gccAuxAcquired;
        if (!auxOk) return DpProbeStatus::FailedClock;
        const bool refOk = acquireBranch(
            kGccBase + bus.port->gccRefCbcr,
            res.gccRefCbcrBefore, res.gccRefCbcrAfter,
            gccRefAcquired, false, "gcc_ref_clock_stuck");
        res.gccRefAcquired = gccRefAcquired;
        if (!refOk) return DpProbeStatus::FailedClock;
        const bool comOk = acquireBranch(
            kGccBase + bus.port->gccComAuxCbcr,
            res.gccComAuxCbcrBefore, res.gccComAuxCbcrAfter,
            gccComAcquired, false, "gcc_com_aux_clock_stuck");
        res.gccComAuxAcquired = gccComAcquired;
        if (!comOk) return DpProbeStatus::FailedClock;
        const bool pipeOk = acquireBranch(
            kGccBase + bus.port->gccPipeCbcr,
            res.gccPipeCbcrBefore, res.gccPipeCbcrAfter,
            gccPipeAcquired, true, "gcc_pipe_clock_stuck");
        res.gccPipeAcquired = gccPipeAcquired;
        if (!pipeOk) return DpProbeStatus::FailedClock;
        return DpProbeStatus::Ok;
    }

    // ---------------- DP controller local resets ----------------
    // [DPCAT] dp_catalog_ctrl_reset(): DP_SW_RESET bit0, 1 ms, clear.
    // [DPCAT] dp_catalog_ctrl_phy_reset(): PHY_CTRL bits RESET|RESET_PLL, 1 ms, 0.
    DpProbeStatus resetDpController() {
        res.dpSwResetBefore = rd(bus.port->dpAhbBase + kDpAhbRegSwReset);
        res.dpPhyCtrlBefore = rd(bus.port->dpAhbBase + kDpAhbRegPhyCtrl);
        if (badRead(res.dpSwResetBefore) || badRead(res.dpPhyCtrlBefore))
            return fail(DpProbeStatus::FailedDpReset, "dp_reset_read_invalid");
        dpTouched = true;
        wr(bus.port->dpAhbBase + kDpAhbRegSwReset, res.dpSwResetBefore | kDpAhbSwResetDp);
        delay(kDpSwResetUs);
        wr(bus.port->dpAhbBase + kDpAhbRegSwReset, res.dpSwResetBefore & ~kDpAhbSwResetDp);
        delay(100u);
        const uint32_t swAfter = rd(bus.port->dpAhbBase + kDpAhbRegSwReset);
        if (badRead(swAfter) || (swAfter & kDpAhbSwResetDp) != 0u) {
            res.dpSwResetAfter = swAfter;
            return fail(DpProbeStatus::FailedDpReset, "dp_sw_reset_stuck");
        }
        const uint32_t phyBits = kDpAhbPhyResetPll | kDpAhbPhyReset;
        wr(bus.port->dpAhbBase + kDpAhbRegPhyCtrl, res.dpPhyCtrlBefore | phyBits);
        delay(kDpPhyResetUs);
        wr(bus.port->dpAhbBase + kDpAhbRegPhyCtrl, res.dpPhyCtrlBefore & ~phyBits);
        delay(100u);
        const uint32_t phyAfter = rd(bus.port->dpAhbBase + kDpAhbRegPhyCtrl);
        if (badRead(phyAfter) || (phyAfter & phyBits) != 0u) {
            res.dpSwResetAfter = swAfter;
            res.dpPhyCtrlAfter = phyAfter;
            return fail(DpProbeStatus::FailedDpReset, "dp_phy_reset_stuck");
        }
        res.dpSwResetAfter = swAfter;
        res.dpPhyCtrlAfter = phyAfter;
        res.dpResetsDone = true;
        const uint32_t hw = rd(bus.port->dpAhbBase + kDpAhbRegHwVersion);
        res.dpHwVersion = badRead(hw) ? 0u : hw;
        return DpProbeStatus::Ok;
    }

    // ---------------- QMP BCR pulse ----------------
    DpProbeStatus pulseQmpResets() {
        res.bcrPhyBefore = rd(kGccBase + bus.port->gccPhyBcr);
        res.bcrComBefore = rd(kGccBase + bus.port->gccComBcr);
        if (badRead(res.bcrPhyBefore) || badRead(res.bcrComBefore))
            return fail(DpProbeStatus::FailedQmpInit, "qmp_bcr_read_invalid");
        bcrTouched = true;
        // [QMP] qmp_combo_com_init(): assert both resets, deassert both;
        // existing qmpResetBcr() uses the same pulse and 20 us spacing.
        wr(kGccBase + bus.port->gccPhyBcr, res.bcrPhyBefore | 1u);
        wr(kGccBase + bus.port->gccComBcr, res.bcrComBefore | 1u);
        delay(kQmpResetPulseUs);
        wr(kGccBase + bus.port->gccPhyBcr, res.bcrPhyBefore & ~1u);
        wr(kGccBase + bus.port->gccComBcr, res.bcrComBefore & ~1u);
        delay(kQmpResetPulseUs);
        res.bcrPhyAfter = rd(kGccBase + bus.port->gccPhyBcr);
        res.bcrComAfter = rd(kGccBase + bus.port->gccComBcr);
        if (badRead(res.bcrPhyAfter) || badRead(res.bcrComAfter) ||
            (res.bcrPhyAfter & 1u) != 0u || (res.bcrComAfter & 1u) != 0u)
            return fail(DpProbeStatus::FailedQmpInit, "qmp_bcr_stuck_asserted");
        res.bcrPulsed = true;
        return DpProbeStatus::Ok;
    }

    // Snapshot QMP0 BEFORE the BCR reset pulse or any QMP write. The reset
    // pulse makes the hardware COM/DP registers revert to their reset values
    // on real silicon, so a snapshot taken after the pulse could not restore
    // the pre-probe USB3/DP state. initQmp() reads a fresh post-reset view for
    // its read-modify-write base; this snapshot is the rollback truth.
    DpProbeStatus snapshotQmp() {
        bool ok = true;
        for (uint32_t i = 0; i < kQmpSnapshotCount; ++i) {
            const uint32_t v = rd(bus.port->qmpBase + kQmpSnapshotOffsets[i]);
            if (badRead(v)) { ok = false; break; }
            res.qmpSnapshot[i] = v;
        }
        if (!ok) return fail(DpProbeStatus::FailedQmpInit, "qmp_snapshot_read_invalid");
        res.qmpSnapshotValid = true;
        qmpTouched = true;
        res.qmpModeBefore = res.qmpSnapshot[0];
        res.qmpTypecBefore = res.qmpSnapshot[4];
        res.qmpResetOverrideBefore = res.qmpSnapshot[5];
        return DpProbeStatus::Ok;
    }

    // ---------------- QMP0 DP_AUX-only init ----------------
    DpProbeStatus initQmp() {
        // Read the post-reset COM state as the RMW base (the pre-reset values
        // are already saved in res.qmpSnapshot[] for rollback).
        uint32_t cur[kQmpSnapshotCount] = {};
        for (uint32_t i = 0; i < kQmpSnapshotCount; ++i) {
            const uint32_t v = rd(bus.port->qmpBase + kQmpSnapshotOffsets[i]);
            if (badRead(v)) {
                return fail(DpProbeStatus::FailedQmpInit, "qmp_post_reset_read_invalid");
            }
            cur[i] = v;
        }

        // [QMP] qmp_combo_com_init(), DP_ONLY branch:
        //   power_down_ctrl |= SW_PWRDN;
        //   reset_ovrd_ctrl |= 0x3f (gaokun3 fork; mainline uses 0x0f);
        //   typec = 0x02/0x03; phy_mode = 0x02;
        //   reset_ovrd_ctrl &= ~0x03; swi_ctrl &= ~0x03; sw_reset &= ~0x01.
        const uint32_t wantPowerDown = cur[2] | kQmpComPowerDownSw;
        const uint32_t wantResetOvrdA = cur[5] | kQmpComResetAllMask;
        const uint32_t wantTypec = (cur[4] & ~3u) |
                                   ((req.ec.cc == 1u) ? kQmpTypecReverse : kQmpTypecNormal);
        const uint32_t wantResetOvrdB = wantResetOvrdA & ~kQmpComResetDp;
        const uint32_t wantSwi = cur[3] & ~kQmpComSwiMask;
        const uint32_t wantSwReset = cur[1] & ~kQmpComSwResetBit;

        wr(bus.port->qmpBase + kQmpComRegPowerDownCtrl, wantPowerDown);
        wr(bus.port->qmpBase + kQmpComRegResetOvrdCtrl, wantResetOvrdA);
        wr(bus.port->qmpBase + kQmpComRegTypecCtrl, wantTypec);
        wr(bus.port->qmpBase + kQmpComRegPhyModeCtrl, kQmpPhyModeDpOnly);
        wr(bus.port->qmpBase + kQmpComRegResetOvrdCtrl, wantResetOvrdB);
        wr(bus.port->qmpBase + kQmpComRegSwiCtrl, wantSwi);
        wr(bus.port->qmpBase + kQmpComRegSwReset, wantSwReset);

        // Verify COM state before the DP AUX register table.
        // SC8280XP QMP 8-bit registers replicate byte 0 across all 4 bytes
        // on 32-bit MMIO reads (e.g. 0x02020202 for DP_ONLY=0x02).
        res.qmpModeAfter = rd(bus.port->qmpBase + kQmpComRegPhyModeCtrl);
        res.qmpTypecAfter = rd(bus.port->qmpBase + kQmpComRegTypecCtrl);
        res.qmpResetOverrideAfter = rd(bus.port->qmpBase + kQmpComRegResetOvrdCtrl);
        if (badRead(res.qmpModeAfter) || badRead(res.qmpTypecAfter) ||
            badRead(res.qmpResetOverrideAfter) ||
            (res.qmpModeAfter & 0xffu) != (kQmpPhyModeDpOnly & 0xffu) ||
            (res.qmpTypecAfter & 3u) != (wantTypec & 3u) ||
            (res.qmpResetOverrideAfter & kQmpComResetAllMask) !=
                (wantResetOvrdB & kQmpComResetAllMask) ||
            ((rd(bus.port->qmpBase + kQmpComRegPowerDownCtrl) & 0xffu) != (wantPowerDown & 0xffu)) ||
            ((rd(bus.port->qmpBase + kQmpComRegSwiCtrl) & 0xffu) != (wantSwi & 0xffu)) ||
            ((rd(bus.port->qmpBase + kQmpComRegSwReset) & 0xffu) != (wantSwReset & 0xffu)))
            return fail(DpProbeStatus::FailedQmpInit, "qmp_com_verify_failed");

        // [QMP] qmp_v4_dp_aux_init(): 13 exact writes (the only DP AUX analog
        // setup; no mainlink/PLL tables).
        for (uint32_t i = 0; i < (uint32_t)(sizeof(kQmpDpAuxInitTable) /
                                              sizeof(kQmpDpAuxInitTable[0]));
             ++i) {
            const auto &entry = kQmpDpAuxInitTable[i];
            wr(bus.port->qmpBase + (entry.address - kQmp0Base), entry.value);
        }
        delay(20u);
        for (uint32_t i = 0; i < kQmpSnapshotCount; ++i) {
            const uint32_t v = rd(bus.port->qmpBase + kQmpSnapshotOffsets[i]);
            if (badRead(v)) {
                res.qmpAfter[i] = v;
                return fail(DpProbeStatus::FailedQmpInit, "qmp_post_read_invalid");
            }
            res.qmpAfter[i] = v;
        }
        // Index mapping: 6=BIAS, 7=PD_CTL, 8..17=AUX_CFG0..9, 18=AUX_INT_MASK.
        if ((res.qmpAfter[6] & 0xffu) != (kQmpDpSerdesBiasVal & 0xffu) ||
            (res.qmpAfter[7] & 0xffu) != (kQmpDpPhyPdCtlVal & 0xffu) ||
            (res.qmpAfter[18] & 0xffu) != (kQmpDpPhyAuxIntMaskVal & 0xffu))
            return fail(DpProbeStatus::FailedQmpInit, "qmp_aux_verify_failed");
        const uint32_t tableCount = (uint32_t)(sizeof(kQmpDpAuxInitTable) /
                                               sizeof(kQmpDpAuxInitTable[0]));
        for (uint32_t i = 2u; i < tableCount; ++i) { // AUX_CFG0..9 + mask
            // Snapshot indexes 8..17 are CFG0..9, snapshot[18] is mask (table[12]).
            const uint32_t snapIdx = (i == tableCount - 1u) ? 18u : (8u + (i - 2u));
            if ((res.qmpAfter[snapIdx] & 0xffu) != (kQmpDpAuxInitTable[i].value & 0xffu))
                return fail(DpProbeStatus::FailedQmpInit, "qmp_aux_table_verify_failed");
        }
        return DpProbeStatus::Ok;
    }

    // ---------------- SBU GPIO164 ----------------
    DpProbeStatus configureSbu() {
        if (!res.sbuSaved) return fail(DpProbeStatus::FailedSbu, "sbu_not_saved");
        sbuTouched = true;
        res.sbuLevel = (req.ec.cc == 1u) ? kSbuGpioSelectReverse
                                         : kSbuGpioSelectNormal;
        const uint32_t io = (res.sbuIoBefore & ~(1u << kTlmmGpioOutBit)) |
                            ((uint32_t)res.sbuLevel << kTlmmGpioOutBit);
        const uint32_t ctl = (res.sbuCtlBefore & ~kSbuGpioCtlValueMask) |
                             kSbuGpioCtlDesired;
        // Preload the output value before enabling the output driver.
        wr(tlmmGpioIoAddr(bus.port->sbuGpio), io);
        wr(tlmmGpioCtlAddr(bus.port->sbuGpio), ctl);
        delay(kSbuSettleUs);
        res.sbuCtlAfter = rd(tlmmGpioCtlAddr(bus.port->sbuGpio));
        res.sbuIoAfter = rd(tlmmGpioIoAddr(bus.port->sbuGpio));
        if (badRead(res.sbuCtlAfter) || badRead(res.sbuIoAfter) ||
            (res.sbuCtlAfter & kSbuGpioCtlValueMask) != kSbuGpioCtlDesired ||
            (res.sbuIoAfter & (1u << kTlmmGpioOutBit)) !=
                ((uint32_t)res.sbuLevel << kTlmmGpioOutBit))
            return fail(DpProbeStatus::FailedSbu, "sbu_gpio_readback_failed");
        res.sbuConfigured = true;
        return DpProbeStatus::Ok;
    }

    // ---------------- AUX + DPCD/EDID ----------------
    DpProbeStatus runAux(DpAux &auxObj) {
        aux = &auxObj;
        DpAuxStatus st = auxObj.init();
        res.auxInitStatus = st;
        res.auxStats = auxObj.stats();
        if (st != DpAuxStatus::Ok)
            return fail(DpProbeStatus::FailedAuxInit,
                        (st == DpAuxStatus::BusError) ? "aux_init_bus_error"
                                                      : "aux_init_failed");
        auxInited = true;
        res.auxInited = true;

        res.dpcdStatus = auxObj.readDpcd(res.dpcd);
        res.auxStats = auxObj.stats();
        if (res.dpcdStatus != DpAuxStatus::Ok) {
            setDetail(res, "dpcd_transport_failed");
            return DpProbeStatus::FailedDpcd;
        }
        if (!res.dpcd.valid) {
            setDetail(res, "dpcd_invalid");
            return DpProbeStatus::FailedDpcdInvalid;
        }

        res.edidStatus = auxObj.readEdid(true, res.edid);
        res.auxStats = auxObj.stats();
        if (res.edidStatus != DpAuxStatus::Ok) {
            setDetail(res, "edid_transport_failed");
            return DpProbeStatus::FailedEdidTransport;
        }
        if (res.edid.parse != EdidError::Ok || !edidReadOk(res.edid)) {
            setDetail(res, "edid_parse_failed");
            return DpProbeStatus::FailedEdidParse;
        }
        return DpProbeStatus::Ok;
    }

    // ---------------- rollback ----------------
    void restoreGccBranch(uint32_t addr, bool acquired, uint32_t orig, bool pipe,
                          uint32_t &errors) {
        if (!acquired) return;
        wr(addr, orig);
        if (pipe) {
            delay(kPipeSettleUs);
            const uint32_t v = rd(addr);
            if (badRead(v) || (v & kCbcrClockEnable) != 0u) ++errors;
            return;
        }
        const uint32_t step = (kClockPollStepUs == 0u) ? 1u : kClockPollStepUs;
        uint32_t elapsed = 0;
        for (;;) {
            const uint32_t v = rd(addr);
            if (!badRead(v) && (v & kCbcrClockEnable) == 0u && (v & kCbcrClkOff) != 0u)
                return;
            if (elapsed >= kClockTimeoutUs) { ++errors; return; }
            uint32_t d = step;
            if (d > kClockTimeoutUs - elapsed) d = kClockTimeoutUs - elapsed;
            delay(d);
            elapsed += d;
        }
    }

    void rollback() {
        const bool touched = sbuTouched || auxClockAcquired || gccAuxAcquired ||
                             gccComAcquired || gccRefAcquired || gccPipeAcquired ||
                             dpTouched || bcrTouched || qmpTouched || auxInited;
        if (!touched) {
            res.restorePerformed = false;
            res.rollbackAttempted = false;
            res.rollbackOk = true;
            res.clocksRestored = true;
            return;
        }
        res.rollbackAttempted = true;
        res.restorePerformed = true;
        uint32_t errors = 0;

        // 1. Stop AUX controller and interrupts (leave AHB/AUX clocks on until
        //    DP controller registers have been restored).
        // Also runs when aux.init() failed part-way: disable() only clears
        // ENABLE/REFTIMER and is safe on an uninitialised controller.
        if (aux != nullptr && !res.auxDisabled) {
            const DpAuxStatus s = aux->disable();
            res.auxDisabled = (s == DpAuxStatus::Ok);
            if (s != DpAuxStatus::Ok) ++errors;
        }

        // 2. Restore DP controller local reset registers to their exact pre
        //    values (normal case: both zero).
        if (dpTouched) {
            wr(bus.port->dpAhbBase + kDpAhbRegSwReset, res.dpSwResetBefore);
            wr(bus.port->dpAhbBase + kDpAhbRegPhyCtrl, res.dpPhyCtrlBefore);
            delay(20u);
            const uint32_t sw = rd(bus.port->dpAhbBase + kDpAhbRegSwReset);
            const uint32_t ph = rd(bus.port->dpAhbBase + kDpAhbRegPhyCtrl);
            if (sw == res.dpSwResetBefore && ph == res.dpPhyCtrlBefore)
                res.dpRestored = true;
            else
                ++errors;
        }

        // 3. Restore every snapshotted QMP register (reverse order is
        //    conventional; the device is already in DP-only/AUX state).
        if (qmpTouched && res.qmpSnapshotValid) {
            bool ok = true;
            for (uint32_t i = kQmpSnapshotCount; i > 0u; --i) {
                const uint32_t idx = i - 1u;
                wr(bus.port->qmpBase + kQmpSnapshotOffsets[idx], res.qmpSnapshot[idx]);
            }
            delay(20u);
            for (uint32_t i = 0; i < kQmpSnapshotCount; ++i) {
                const uint32_t v = rd(bus.port->qmpBase + kQmpSnapshotOffsets[i]);
                if (badRead(v) || (v & 0xffu) != (res.qmpSnapshot[i] & 0xffu)) ok = false;
            }
            res.qmpRestored = ok;
            if (!ok) ++errors;
        }

        // 4. Restore SBU mux GPIO (value first, then control).
        if (sbuTouched) {
            wr(tlmmGpioIoAddr(bus.port->sbuGpio), res.sbuIoBefore);
            wr(tlmmGpioCtlAddr(bus.port->sbuGpio), res.sbuCtlBefore);
            delay(20u);
            const uint32_t io = rd(tlmmGpioIoAddr(bus.port->sbuGpio));
            const uint32_t ctl = rd(tlmmGpioCtlAddr(bus.port->sbuGpio));
            // TLMM_OUT is bit1; TLMM_IN (bit0) mirrors the pad and may change
            // with external SBU/connector state, so only require the driven
            // output bit (plus the full control register) to match.
            if ((io & (1u << kTlmmGpioOutBit)) ==
                    (res.sbuIoBefore & (1u << kTlmmGpioOutBit)) &&
                ctl == res.sbuCtlBefore)
                res.sbuRestored = true;
            else
                ++errors;
        }

        // 5. Restore QMP reset BCRs to their exact pre values.
        if (bcrTouched) {
            wr(kGccBase + bus.port->gccPhyBcr, res.bcrPhyBefore);
            wr(kGccBase + bus.port->gccComBcr, res.bcrComBefore);
            delay(20u);
            if (rd(kGccBase + bus.port->gccPhyBcr) == res.bcrPhyBefore &&
                rd(kGccBase + bus.port->gccComBcr) == res.bcrComBefore)
                res.bcrRestored = true;
            else
                ++errors;
        }

        // 6. Release the GCC QMP clocks we enabled (reverse order); never
        //    touch a branch that was already enabled before the probe.
        restoreGccBranch(kGccBase + bus.port->gccPipeCbcr,
                         gccPipeAcquired, res.gccPipeCbcrBefore, true, errors);
        restoreGccBranch(kGccBase + bus.port->gccComAuxCbcr,
                         gccComAcquired, res.gccComAuxCbcrBefore, false, errors);
        restoreGccBranch(kGccBase + bus.port->gccRefCbcr,
                         gccRefAcquired, res.gccRefCbcrBefore, false, errors);
        restoreGccBranch(kGccBase + bus.port->gccAuxCbcr,
                         gccAuxAcquired, res.gccAuxCbcrBefore, false, errors);

        // 7. Release the DISPCC DP0 AUX clock if (and only if) we enabled it.
        if (auxClockAcquired) {
            wr(kDispcc0Base + bus.port->dispccAuxCbcr, res.auxCbcrBefore);
            if (!waitClockOff(kDispcc0Base + bus.port->dispccAuxCbcr)) ++errors;
        }
        res.clocksRestored = true; // refined below if errors came from clocks
        // We conservatively mark clocksRestored=false only if we know a clock
        // restoration failed. GCC failures are counted in errors alongside
        // other rollback failures; keep the flag conservative by recomputing
        // from the individual acquired flags.
        res.rollbackErrors = errors;
        res.rollbackOk = (errors == 0u);
        // Exact clock-restore result: check restored registers against saved.
        bool clocksOk = true;
        if (gccAuxAcquired && rd(kGccBase + bus.port->gccAuxCbcr) != res.gccAuxCbcrBefore) clocksOk = false;
        if (gccRefAcquired && rd(kGccBase + bus.port->gccRefCbcr) != res.gccRefCbcrBefore) clocksOk = false;
        if (gccComAcquired && rd(kGccBase + bus.port->gccComAuxCbcr) != res.gccComAuxCbcrBefore) clocksOk = false;
        if (gccPipeAcquired && rd(kGccBase + bus.port->gccPipeCbcr) != res.gccPipeCbcrBefore) clocksOk = false;
        if (auxClockAcquired && rd(kDispcc0Base + bus.port->dispccAuxCbcr) != res.auxCbcrBefore) clocksOk = false;
        res.clocksRestored = clocksOk;
    }

    DpProbeStatus finish(DpProbeStatus status, DpAux *auxObj) {
        res.status = status;
        const bool success = (status == DpProbeStatus::Ok);
        if (success && req.keepConfigured) {
            res.held = static_cast<const DpProbeResources &>(*this);
            res.releasePending = true;
            setDetail(res, "ok_kept");
            if (auxObj != nullptr) res.auxStats = auxObj->stats();
            return status;
        }
        rollback();
        if (auxObj != nullptr) res.auxStats = auxObj->stats();
        if (success) setDetail(res, "ok_restored");
        else if (res.detail[0] == '\0') setDetail(res, "failed");
        res.status = status;
        return status;
    }
};

// --------------------------------------------------------------------------
// Gate helpers
// --------------------------------------------------------------------------
const char *gateDetail(DpProbeStatus s) {
    switch (s) {
        case DpProbeStatus::SkippedBootArg: return "boot_arg_off";
        case DpProbeStatus::SkippedEcInvalid: return "ec_invalid";
        case DpProbeStatus::SkippedUsbMode: return "usb_mode_mux1";
        case DpProbeStatus::SkippedNotDpMode: return "not_dp_mode";
        case DpProbeStatus::SkippedHpdLow: return "hpd_low";
        case DpProbeStatus::SkippedUsb3Owned: return "usb3_owned";
        case DpProbeStatus::SkippedAlreadyAttempted: return "already_attempted";
        default: return "gate";
    }
}

unsigned gDpProbeOnce = 0u;

} // namespace

// --------------------------------------------------------------------------
// Public API
// --------------------------------------------------------------------------
DpProbeStatus gaokunDpProbeGate(uint32_t bootArgValue, const GkDpEcState &ec,
                                bool usb3Owned) {
    if (bootArgValue != 1u) return DpProbeStatus::SkippedBootArg;
    if (!ec.valid) return DpProbeStatus::SkippedEcInvalid;
    // Explicit requirement: mux==1 means C0 is currently used by USB3; skip
    // before checking HPD/mode and return a distinct status code.
    if (ec.mux == 1u) return DpProbeStatus::SkippedUsbMode;
    if (ec.mux != 2u && ec.mux != 3u) return DpProbeStatus::SkippedNotDpMode;
    if (ec.cc > 1u) return DpProbeStatus::SkippedEcInvalid; // SBU polarity unknown
    if (ec.hpd != 1u) return DpProbeStatus::SkippedHpdLow;
    if (usb3Owned) return DpProbeStatus::SkippedUsb3Owned;
    return DpProbeStatus::Ok;
}

DpProbeStatus gaokunDpProbeRun(const MmioBus &bus, const DpProbeRequest &request,
                               DpProbeResult &out) {
    out = DpProbeResult{};
    out.ec = request.ec;
    out.bootArgEnabled = (request.bootArgValue == 1u);
    out.usb3Owned = request.usb3Owned;

    const DpProbeStatus gate = gaokunDpProbeGate(request.bootArgValue, request.ec,
                                                 request.usb3Owned);
    if (gate != DpProbeStatus::Ok) {
        out.status = gate;
        setDetail(out, gateDetail(gate));
        return gate;
    }
    if (bus.read32 == nullptr || bus.write32 == nullptr || bus.delayUs == nullptr) {
        out.status = DpProbeStatus::FailedPreflight;
        setDetail(out, "mmio_bus_invalid");
        return out.status;
    }

    Exec ex(bus, request, out);
    DpProbeStatus s = ex.preflight();
    if (s != DpProbeStatus::Ok) return ex.finish(s, nullptr);
    // Set the SBU direction before any clock/QMP activity: the AUX lanes must
    // already point at the right connector side when the PHY is initialised.
    s = ex.configureSbu();
    if (s != DpProbeStatus::Ok) return ex.finish(s, nullptr);
    s = ex.acquireClocks();
    if (s != DpProbeStatus::Ok) return ex.finish(s, nullptr);
    s = ex.snapshotQmp();
    if (s != DpProbeStatus::Ok) return ex.finish(s, nullptr);
    s = ex.resetDpController();
    if (s != DpProbeStatus::Ok) return ex.finish(s, nullptr);
    s = ex.pulseQmpResets();
    if (s != DpProbeStatus::Ok) return ex.finish(s, nullptr);
    s = ex.initQmp();
    if (s != DpProbeStatus::Ok) return ex.finish(s, nullptr);

    DpAuxConfig cfg;
    if (request.pollStepUs != 0u) cfg.pollStepUs = request.pollStepUs;
    if (request.pollTimeoutUs != 0u) cfg.pollTimeoutUs = request.pollTimeoutUs;
    // Explicitly defaults: readAuxStatusForReply=false (not verified on
    // SC8280XP; coreboot reads AUX+0x44 differently); enableAuxIrqMasks=false
    // (polling only; avoid enabling an unhandled DP0 IRQ).
    DpAux aux(bus, cfg);
    s = ex.runAux(aux);
    return ex.finish(s, &aux);
}

bool gaokunDpProbeRelease(const MmioBus &bus, DpProbeResult &out) {
    if (!out.releasePending)
        return out.rollbackAttempted && out.rollbackOk;
    if (!bus.read32 || !bus.write32 || !bus.delayUs) return false;
    DpProbeRequest request{};
    Exec ex(bus, request, out);
    static_cast<DpProbeResources &>(ex) = out.held;
    DpAux aux(bus);
    ex.aux = &aux;
    out.releasePending = false;
    ex.rollback();
    setDetail(out, out.rollbackOk ? "released" : "release_failed");
    return out.rollbackOk;
}

DpProbeStatus gaokunDpProbeTryOnce(const MmioBus &bus, const DpProbeRequest &request,
                                   DpProbeResult &out) {
    const DpProbeStatus gate = gaokunDpProbeGate(request.bootArgValue, request.ec,
                                                 request.usb3Owned);
    if (gate != DpProbeStatus::Ok) {
        out = DpProbeResult{};
        out.ec = request.ec;
        out.bootArgEnabled = (request.bootArgValue == 1u);
        out.usb3Owned = request.usb3Owned;
        out.status = gate;
        setDetail(out, gateDetail(gate));
        return gate;
    }
    // Claim only when all gates pass; a skipped poll must not burn the slot.
    if (__atomic_exchange_n(&gDpProbeOnce, 1u, __ATOMIC_ACQ_REL) != 0u) {
        out = DpProbeResult{};
        out.ec = request.ec;
        out.bootArgEnabled = true;
        out.usb3Owned = request.usb3Owned;
        out.status = DpProbeStatus::SkippedAlreadyAttempted;
        setDetail(out, gateDetail(DpProbeStatus::SkippedAlreadyAttempted));
        return out.status;
    }
    return gaokunDpProbeRun(bus, request, out);
}

// --------------------------------------------------------------------------
// Diagnostics
// --------------------------------------------------------------------------
uint32_t formatDpProbeResult(const DpProbeResult &r, char *out, size_t cap) {
    TextSink t(out, cap);
    t.ks("status", dpProbeStatusName(r.status)); t.sep();
    t.ks("detail", r.detail[0] != '\0' ? r.detail : "-"); t.nl();

    t.ks("gate", "bootarg"); t.putc('='); t.u32(r.bootArgEnabled ? 1u : 0u); t.sep();
    t.key("usb3_owned"); t.u32(r.usb3Owned ? 1u : 0u); t.sep();
    t.key("ec_valid"); t.u32(r.ec.valid ? 1u : 0u); t.sep();
    t.ku("cc", r.ec.cc); t.sep(); t.ku("mux", r.ec.mux); t.sep();
    t.ku("pin", r.ec.pin); t.sep(); t.ku("hpd", r.ec.hpd); t.sep();
    t.ku("irq", r.ec.irq); t.nl();

    t.ks("preflight", "xo"); t.putc('='); t.hex32(r.xoCbcr); t.sep();
    t.key("mdss_gdscr"); t.hex32(r.mdssGdscr); t.sep();
    t.key("mdss_int2_gdscr"); t.hex32(r.mdssInt2Gdscr); t.sep();
    t.key("mdss_ahb_cbcr"); t.hex32(r.ahbCbcr); t.sep();
    t.key("mdss_ahb_cmd"); t.hex32(r.ahbCmd); t.sep();
    t.key("mdss_ahb_cfg"); t.hex32(r.ahbCfg); t.sep();
    t.key("mdss_core_bcr"); t.hex32(r.coreBcr); t.sep();
    t.key("usb30_gdscr"); t.hex32(r.usb30Gdscr); t.nl();

    t.ks("sbu", "before_ctl"); t.putc('='); t.hex32(r.sbuCtlBefore); t.sep();
    t.key("before_io"); t.hex32(r.sbuIoBefore); t.sep();
    t.key("after_ctl"); t.hex32(r.sbuCtlAfter); t.sep();
    t.key("after_io"); t.hex32(r.sbuIoAfter); t.sep();
    t.ku("level", r.sbuLevel); t.sep();
    t.kc("configured", r.sbuConfigured); t.sep();
    t.kc("restored", r.sbuRestored); t.nl();

    t.ks("clocks", "dispcc_aux_before"); t.putc('='); t.hex32(r.auxCbcrBefore); t.sep();
    t.key("after"); t.hex32(r.auxCbcrAfter); t.sep();
    t.key("cmd_before"); t.hex32(r.auxCmdBefore); t.sep();
    t.key("cmd_after"); t.hex32(r.auxCmdAfter); t.sep();
    t.key("cfg_before"); t.hex32(r.auxCfgBefore); t.sep();
    t.key("cfg_after"); t.hex32(r.auxCfgAfter); t.sep();
    t.kc("acquired", r.auxClockAcquired); t.sep();
    t.kc("already_on", r.auxClockAlreadyOn); t.nl();
    t.ks("gcc", "aux"); t.putc('='); t.hex32(r.gccAuxCbcrBefore); t.putc('>');
    t.hex32(r.gccAuxCbcrAfter); t.sep();
    t.key("com_aux"); t.hex32(r.gccComAuxCbcrBefore); t.putc('>');
    t.hex32(r.gccComAuxCbcrAfter); t.sep();
    t.key("ref"); t.hex32(r.gccRefCbcrBefore); t.putc('>');
    t.hex32(r.gccRefCbcrAfter); t.sep();
    t.key("pipe"); t.hex32(r.gccPipeCbcrBefore); t.putc('>');
    t.hex32(r.gccPipeCbcrAfter); t.sep();
    t.kc("acquired", r.gccAuxAcquired || r.gccComAuxAcquired ||
                         r.gccRefAcquired || r.gccPipeAcquired); t.nl();

    t.ks("qmp", "bcr_phy_before"); t.putc('='); t.hex32(r.bcrPhyBefore); t.sep();
    t.key("after"); t.hex32(r.bcrPhyAfter); t.sep();
    t.key("bcr_com_before"); t.hex32(r.bcrComBefore); t.sep();
    t.key("after"); t.hex32(r.bcrComAfter); t.sep();
    t.key("mode_before"); t.hex32(r.qmpModeBefore); t.sep();
    t.key("mode_after"); t.hex32(r.qmpModeAfter); t.sep();
    t.key("typec_before"); t.hex32(r.qmpTypecBefore); t.sep();
    t.key("typec_after"); t.hex32(r.qmpTypecAfter); t.sep();
    t.key("resetovrd_before"); t.hex32(r.qmpResetOverrideBefore); t.sep();
    t.key("resetovrd_after"); t.hex32(r.qmpResetOverrideAfter); t.nl();

    t.ks("dp", "hwver"); t.putc('='); t.hex32(r.dpHwVersion); t.sep();
    t.key("swreset_before"); t.hex32(r.dpSwResetBefore); t.sep();
    t.key("after"); t.hex32(r.dpSwResetAfter); t.sep();
    t.key("phyctrl_before"); t.hex32(r.dpPhyCtrlBefore); t.sep();
    t.key("after"); t.hex32(r.dpPhyCtrlAfter); t.nl();

    t.ks("aux", "init"); t.putc('='); t.puts(dpAuxStatusName(r.auxInitStatus)); t.sep();
    t.key("dpcd"); t.puts(dpAuxStatusName(r.dpcdStatus)); t.sep();
    t.key("edid"); t.puts(dpAuxStatusName(r.edidStatus)); t.sep();
    t.ku("attempts", r.auxStats.attempts); t.sep();
    t.ku("acks", r.auxStats.acks); t.sep();
    t.ku("defers", r.auxStats.defers); t.sep();
    t.ku("nacks", r.auxStats.nacks); t.sep();
    t.ku("timeouts", r.auxStats.timeouts); t.sep();
    t.ku("phyerr", r.auxStats.phyErrors); t.sep();
    t.ku("resets", r.auxStats.resets); t.ku("retries", r.auxStats.retries); t.nl();

    t.ks("dpcd", "raw"); t.putc('=');
    for (uint32_t i = 0; i < 16u; ++i) {
        static const char hex[] = "0123456789abcdef";
        t.putc(hex[(r.dpcd.raw[i] >> 4) & 0x0fu]);
        t.putc(hex[r.dpcd.raw[i] & 0x0fu]);
    }
    t.sep(); t.ku("rev_major", r.dpcd.dpcdMajor); t.sep();
    t.ku("rev_minor", r.dpcd.dpcdMinor); t.sep();
    t.ku("link_kbps", r.dpcd.maxLinkRateKbps); t.sep();
    t.ku("lanes", r.dpcd.maxLaneCount); t.sep();
    t.kc("tps3", r.dpcd.tps3Supported); t.sep();
    t.kc("tps4", r.dpcd.tps4Supported); t.sep();
    t.kc("ef", r.dpcd.enhancedFramingCap); t.sep();
    t.kc("valid", r.dpcd.valid); t.nl();

    t.ks("edid", "transport"); t.putc('='); t.puts(dpAuxStatusName(r.edid.transport)); t.sep();
    t.key("parse"); t.puts(edidErrorName(r.edid.parse)); t.sep();
    t.ku("blocks_read", r.edid.blocksRead); t.sep();
    t.ku("declared_ext", r.edid.declaredExtensions); t.sep();
    t.kc("ext_declared", r.edid.extensionDeclared); t.sep();
    t.kc("ext_attempted", r.edid.extensionAttempted); t.sep();
    t.ks("pnp", r.edid.info.manufacturer); t.sep();
    t.ks("name", r.edid.info.monitorName); t.sep();
    t.ks("pref", "");
    if (r.edid.info.hasPreferredMode) {
        t.u32(r.edid.info.preferredMode.hActive); t.putc('x');
        t.u32(r.edid.info.preferredMode.vActive); t.putc('@');
        t.u32(r.edid.info.preferredMode.refreshMilliHz); t.puts("mHz");
    } else {
        t.puts("none");
    }
    t.sep(); t.ku("modes", r.edid.info.modeCount); t.nl();
    t.ks("edid_hex", "raw");
    if (r.edid.blocksRead > 0u) {
        t.putc('=');
        const uint32_t n = (r.edid.blocksRead > kEdidMaxBlocks) ? kEdidMaxBlocks : r.edid.blocksRead;
        for (uint32_t i = 0; i < n * kEdidBlockBytes; ++i) {
            static const char hex[] = "0123456789abcdef";
            t.putc(hex[(r.edid.raw[i] >> 4) & 0x0fu]);
            t.putc(hex[r.edid.raw[i] & 0x0fu]);
        }
    }
    t.nl();

    t.ks("rollback", "attempted"); t.putc('='); t.u32(r.rollbackAttempted ? 1u : 0u); t.sep();
    t.key("performed"); t.u32(r.restorePerformed ? 1u : 0u); t.sep();
    t.key("ok"); t.u32(r.rollbackOk ? 1u : 0u); t.sep();
    t.ku("errors", r.rollbackErrors); t.sep();
    t.key("sbu_restored"); t.u32(r.sbuRestored ? 1u : 0u); t.sep();
    t.key("qmp_restored"); t.u32(r.qmpRestored ? 1u : 0u); t.sep();
    t.key("dp_restored"); t.u32(r.dpRestored ? 1u : 0u); t.sep();
    t.key("bcr_restored"); t.u32(r.bcrRestored ? 1u : 0u); t.sep();
    t.key("clocks_restored"); t.u32(r.clocksRestored ? 1u : 0u); t.sep();
    t.key("aux_disabled"); t.u32(r.auxDisabled ? 1u : 0u); t.nl();
    // Fully qualified summary keys are easier to grep from a GK3DP log.
    t.ks("rollback_attempted", r.rollbackAttempted ? "1" : "0"); t.sep();
    t.ks("rollback_ok", r.rollbackOk ? "1" : "0"); t.sep();
    t.ks("sbu_restored", r.sbuRestored ? "1" : "0"); t.sep();
    t.ks("qmp_restored", r.qmpRestored ? "1" : "0"); t.sep();
    t.ks("dp_restored", r.dpRestored ? "1" : "0"); t.sep();
    t.ks("bcr_restored", r.bcrRestored ? "1" : "0"); t.sep();
    t.ks("clocks_restored", r.clocksRestored ? "1" : "0"); t.nl();
    return (uint32_t)t.len;
}

uint32_t formatDpProbeLine(const DpProbeResult &r, char *out, size_t cap) {
    TextSink t(out, cap);
    t.ks("status", dpProbeStatusName(r.status)); t.sep();
    t.ks("detail", r.detail[0] != '\0' ? r.detail : "-"); t.sep();
    t.ku("cc", r.ec.cc); t.putc(','); t.ku("mux", r.ec.mux); t.putc(',');
    t.ku("pin", r.ec.pin); t.putc(','); t.ku("hpd", r.ec.hpd); t.sep();
    t.ku("dpcd", r.dpcd.maxLinkRateKbps); t.putc('/'); t.ku("lanes", r.dpcd.maxLaneCount);
    t.sep(); t.ks("pnp", r.edid.info.manufacturer[0] ? r.edid.info.manufacturer : "-");
    t.sep(); t.ks("name", r.edid.info.monitorName[0] ? r.edid.info.monitorName : "-");
    t.sep(); t.ks("pref", "");
    if (r.edid.info.hasPreferredMode) {
        t.u32(r.edid.info.preferredMode.hActive); t.putc('x');
        t.u32(r.edid.info.preferredMode.vActive); t.putc('@');
        t.u32(r.edid.info.preferredMode.refreshMilliHz); t.puts("mHz");
    } else {
        t.puts("none");
    }
    t.sep(); t.kc("restored", r.restorePerformed); t.sep();
    t.kc("rollback_ok", r.rollbackOk);
    return (uint32_t)t.len;
}

} // namespace GaokunDp
