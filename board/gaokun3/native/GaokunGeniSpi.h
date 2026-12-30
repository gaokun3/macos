// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunGeniSpi.h: QUP0 SE6 Qualcomm GENI SPI FIFO/PIO probe & polled transfer
// engine for Huawei MateBook E Go (SC8280XP) HX83121A touch evaluation.
//
// Safety contract:
//   - Strictly FIFO/PIO mode ONLY: zero GPI DMA, zero SE DMA, zero apps_smmu access.
//   - No SE_DMA_* writes. SE_GSI_EVENT_EN is clear-only on an idle engine.
//   - Read-only survey (`probeReadOnly`) performs zero MMIO writes.
#pragma once
#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL) || defined(GK3_MAIN)
#include <sys/systm.h>
#else
#include <stdio.h>
#endif
#include <string.h>

namespace GaokunGeniSpi {

// SC8280XP QUP0 wrapper & SE6 physical MMIO windows (verified against
// GaokunBluetooth.cpp kQup0Base=0x009C0000 / kUart2Base=0x00988000 and
// GaokunI2cTouch.cpp kI2c4Base=0x00990000 -> stride 0x4000 -> SE6=0x00998000).
constexpr uint32_t kQup0WrapperBase = 0x009C0000U;
constexpr uint32_t kQup0Se6Base     = 0x00998000U;
constexpr uint32_t kMapSize         = 0x00004000U;

// TLMM GPIOs for QUP0 SE6 / HX83121A SPI (verified in Himax/GaokunSpi.cpp).
constexpr uint32_t kGpioMiso = 154U;
constexpr uint32_t kGpioMosi = 155U;
constexpr uint32_t kGpioClk  = 156U;
constexpr uint32_t kGpioCs   = 157U;
constexpr uint32_t kGpioMode = 174U; // LOW = SPI, HIGH = I2C4 HID
constexpr uint32_t kGpioIrq  = 175U;
constexpr uint32_t kGpioRst  = 99U;

// QUP wrapper & GENI SE register offsets.
constexpr uint32_t kQupHwVerReg         = 0x004U;
constexpr uint32_t kGeniForceDefault    = 0x020U;
constexpr uint32_t kGeniOutputCtrl      = 0x024U;
constexpr uint32_t kGeniCgcCtrl         = 0x028U;
constexpr uint32_t kGeniStatus          = 0x040U;
constexpr uint32_t kGeniSerMClkCfg      = 0x048U;
constexpr uint32_t kGeniIfDisableRo     = 0x064U;
constexpr uint32_t kGeniFwRevisionRo    = 0x068U;
constexpr uint32_t kGeniClkSel          = 0x07cU;
constexpr uint32_t kSpiCpha             = 0x224U;
constexpr uint32_t kSpiLoopback         = 0x22cU;
constexpr uint32_t kSpiCpol             = 0x230U;
constexpr uint32_t kSpiDemuxOutputInv   = 0x24cU;
constexpr uint32_t kSpiDemuxSel         = 0x250U;
constexpr uint32_t kGeniByteGran        = 0x254U;
constexpr uint32_t kGeniDmaModeEn       = 0x258U;
constexpr uint32_t kSpiTransCfg         = 0x25cU;
constexpr uint32_t kGeniTxPackingCfg0   = 0x260U;
constexpr uint32_t kGeniTxPackingCfg1   = 0x264U;
constexpr uint32_t kSpiWordLen          = 0x268U;
constexpr uint32_t kSpiTxTransLen       = 0x26cU;
constexpr uint32_t kSpiRxTransLen       = 0x270U;
constexpr uint32_t kGeniRxPackingCfg0   = 0x284U;
constexpr uint32_t kGeniRxPackingCfg1   = 0x288U;
constexpr uint32_t kGeniMCmd0           = 0x600U;
constexpr uint32_t kGeniMCmdCtrl        = 0x604U;
constexpr uint32_t kGeniMIrqStatus      = 0x610U;
constexpr uint32_t kGeniMIrqEn          = 0x614U;
constexpr uint32_t kGeniMIrqClear       = 0x618U;
constexpr uint32_t kGeniSIrqEn          = 0x644U;
constexpr uint32_t kGeniSIrqClear       = 0x648U;
constexpr uint32_t kGeniTxFifo0         = 0x700U;
constexpr uint32_t kGeniRxFifo0         = 0x780U;
constexpr uint32_t kGeniTxFifoStatus    = 0x800U;
constexpr uint32_t kGeniRxFifoStatus    = 0x804U;
constexpr uint32_t kGeniTxWatermark     = 0x80cU;
constexpr uint32_t kGeniRxWatermark     = 0x810U;
constexpr uint32_t kGeniRxRfrWatermark  = 0x814U;
constexpr uint32_t kSeGsiEventEn        = 0xe18U; // clear only
constexpr uint32_t kSeIrqEn             = 0xe1cU;
constexpr uint32_t kSeHwParam0          = 0xe24U;
constexpr uint32_t kSeHwParam1          = 0xe28U;
// Linux fc0dc32e1 include/linux/soc/qcom/geni-se.h:158,305-307.
constexpr uint32_t kSeDmaDebug0         = 0xe40U; // read only
constexpr uint32_t kDmaBusy             = (1U << 0) | (1U << 1); // TX/RX

// GENI field constants.
constexpr uint32_t kProtoSpi            = 1U;
constexpr uint32_t kFifoIfDisable       = 1U << 0;
constexpr uint32_t kStatusMActive       = 1U << 0;
constexpr uint32_t kStatusSActive       = 1U << 12;
constexpr uint32_t kCmdOpcodeShift      = 27U;
constexpr uint32_t kCmdTxOnly           = 1U;
constexpr uint32_t kCmdRxOnly           = 2U;
constexpr uint32_t kCmdTxRx             = 3U;
constexpr uint32_t kCmdParamFragment    = 1U << 2;
constexpr uint32_t kCmdCancel           = 1U << 2;
constexpr uint32_t kCmdAbort            = 1U << 1;
constexpr uint32_t kMIrqCmdDone         = 1U << 0;
constexpr uint32_t kMIrqCancelDone      = 1U << 4;
constexpr uint32_t kMIrqAbortDone       = 1U << 5;
constexpr uint32_t kMIrqErrors          =
    (1U << 1) | (1U << 2) | (1U << 3) |
    (1U << 24) | (1U << 25) | (1U << 28) | (1U << 29);
constexpr uint32_t kRxFifoLast          = 1U << 31;
constexpr uint32_t kRxFifoLastValidMask = 7U;
constexpr uint32_t kRxFifoWcMask        = 0x1ffffffU;
constexpr uint32_t kTxFifoWcMask        = 0x0fffffffU;
constexpr uint32_t kMaxTransLen         = 0xffffffU;

// Mode flags (matches QcomGeniSpi).
constexpr unsigned kModeCpha   = 0x01U;
constexpr unsigned kModeCpol   = 0x02U;
constexpr unsigned kModeCsHigh = 0x04U;
constexpr unsigned kModeLoop   = 0x20U;

struct Info {
    uint32_t qupHwVer;
    uint32_t fwRev;
    uint32_t protocol;
    uint32_t ifDisable;
    uint32_t hwParam0;
    uint32_t geniStatus;
    uint32_t dmaModeEn;
    uint32_t gsiBefore, dmaDebug;
    unsigned txFifoDepth;
    unsigned rxFifoDepth;
    unsigned fifoWidthBits;
    unsigned oversampling;
    bool fifoDisabled;
};

struct TransferStats {
    size_t txBytes;
    size_t rxBytes;
    uint32_t lastIrq;
    uint32_t lastStatus;
    unsigned polls;
    bool cancelled;
};

// Pure read-only survey of QUP0 wrapper + SE6. Zero MMIO writes.
template <typename Bus>
const char *probeReadOnly(Bus &wrapper, Bus &se, Info &info) {
    info = {};
    if (!wrapper.map(kQup0WrapperBase, kMapSize)) return "wrapper-map";
    if (!se.map(kQup0Se6Base, kMapSize)) return "se-map";

    info.qupHwVer   = wrapper.read(kQupHwVerReg);
    if (!info.qupHwVer || info.qupHwVer == UINT32_MAX) return "unclocked";
    info.fwRev      = se.read(kGeniFwRevisionRo);
    info.ifDisable  = se.read(kGeniIfDisableRo);
    info.hwParam0   = se.read(kSeHwParam0);
    info.geniStatus = se.read(kGeniStatus);
    info.dmaModeEn  = se.read(kGeniDmaModeEn);

    if (info.fwRev == UINT32_MAX || info.ifDisable == UINT32_MAX ||
        info.hwParam0 == UINT32_MAX || info.geniStatus == UINT32_MAX ||
        info.dmaModeEn == UINT32_MAX) {
        return "unclocked";
    }
    info.protocol      = (info.fwRev >> 8) & 0xffU;
    const unsigned major = info.qupHwVer >> 28, minor = (info.qupHwVer >> 16) & 0xfffU;
    const bool wide = major > 3 || (major == 3 && minor >= 10);
    info.txFifoDepth   = (info.hwParam0 >> 16) & (wide ? 0xffU : 0x3fU);
    info.fifoWidthBits = (info.hwParam0 >> 24) & 0x3fU;
    info.fifoDisabled  = (info.ifDisable & kFifoIfDisable) != 0U;
    info.oversampling  = (major == 1 && minor == 0) ? 2U : 1U;

    if (info.protocol != kProtoSpi) return "not-spi";
    if (info.txFifoDepth < 4U || info.fifoWidthBits != 32U)
        return "bad-fifo";
    return "ready";
}

// gcc-sc8280xp.c: wrap0 S6, M/S AHB, core and core 2x voted branches.
// All 5 branches share APPS vote register PA 0x00152008 (gcc + 0x52008).
// Only m_ahb (idx 1, 0x17004) and s_ahb (idx 2, 0x17008) declare hwcg_bit=1.
// Shared GCC_GPLL0 (600 MHz main, 300 MHz even) uses PA 0x00152028 bit 0, lock at 0x00000 bit 31.
constexpr uint32_t kGccBase              = 0x00100000U;
constexpr uint32_t kGccBranchLen         = 0x0001c000U;
// Lucid/Trion Alpha PLL registers for GCC_GPLL0 (clk-alpha-pll.c:130-145, gcc-sc8280xp.c:112-146):
//   MODE=0x00 (bit31 LOCK_DET), L_VAL=0x04, USER_CTL=0x0c (OUT_EVEN postdiv [11:8]), ALPHA_VAL=0x40 (16-bit).
constexpr uint32_t kGccGpll0ModeOff      = 0x00000000U;
constexpr uint32_t kGccGpll0LValOff      = 0x00000004U;
constexpr uint32_t kGccGpll0UserCtlOff   = 0x0000000cU;
constexpr uint32_t kGccGpll0AlphaOff     = 0x00000040U;
constexpr uint32_t kGccGpll0ActiveBit    = 1U << 31;
constexpr uint32_t kGccVotePage          = 0x00152000U;
constexpr uint32_t kGccVoteLen           = 0x00001000U;
constexpr uint32_t kGccAppsVoteOff       = 0x00000008U;
constexpr uint32_t kGccGpll0VoteOff      = 0x00000028U;
constexpr uint32_t kGccGpll0VoteBit      = 1U << 0;
constexpr uint32_t kGccBranchOffs[5]     = {0x17864U, 0x17004U, 0x17008U, 0x1700cU, 0x17014U};
constexpr uint32_t kGccVoteBits[5]       = {1U << 16, 1U << 6, 1U << 7, 1U << 8, 1U << 9};
constexpr uint32_t kGccBranchHwcgMask    = (1U << 1) | (1U << 2);
// SE6 RCG2 & DFS offsets (gcc-sc8280xp.c:1600-1629 + clk-rcg2.c:25-60, 1694):
//   CMD_RCGR = 0x17868, CFG_RCGR = 0x1786c, M_REG = 0x17870, N_REG = 0x17874,
//   SE_CMD_DFSR = cmd_rcgr + 0x14 = 0x1787c (bit0=DFS_EN, [4:1]=active),
//   SE_PERF_DFSR(l) = cmd_rcgr + 0x1c + 4*l, M = +0x5c + 4*l, N = +0x9c + 4*l.
constexpr uint32_t kGccSe6RcgCmdOff      = 0x17868U;
constexpr uint32_t kGccSe6RcgCfgOff      = 0x1786cU;
constexpr uint32_t kGccSe6RcgMOff        = 0x17870U;
constexpr uint32_t kGccSe6RcgNOff        = 0x17874U;
constexpr uint32_t kGccSe6RcgDfsrOff     = 0x1787cU;
constexpr uint32_t kGccSe6DfsPerfCfgBase = 0x17884U;
constexpr uint32_t kGccSe6DfsPerfMBase   = 0x178c4U;
constexpr uint32_t kGccSe6DfsPerfNBase   = 0x17904U;
constexpr uint32_t kGccRcgCmdUpdate      = 1U << 0;
constexpr uint32_t kGccDfsEnableBit      = 1U << 0;
constexpr unsigned kGccDfsActiveShift    = 1U;
constexpr uint32_t kGccDfsActiveMask     = 0xfU;
constexpr unsigned kGccDfsLevels         = 8U;
// gcc-sc8280xp.c:1611: F(120000000, P_GCC_GPLL0_OUT_MAIN, 5, 0, 0)
//   gcc_parent_map_0: P_GCC_GPLL0_OUT_MAIN = 1 (600 MHz), hid = 2*5-1 = 9 (/5), mode = 0 (no MND).
constexpr uint32_t kGccSe6CfgMask        = 0x0010371FU; // HID[4:0] | SRC_SEL[10:8] | MODE[13:12] | HW_CLK_CTRL[20]
constexpr uint32_t kGccSe6Cfg120MHz      = (1U << 8) | 9U;
constexpr uint32_t kSpiTcxoHz            = 19200000U;
constexpr uint32_t kSpiGpll0MainHz       = 600000000U;
constexpr uint32_t kSpiGpll0EvenHz       = 300000000U;
constexpr uint32_t kSpiSclk120MHz        = 120000000U;
constexpr uint32_t kSpiTargetHz12M       = 12000000U;
constexpr uint32_t kSpiFallbackHz9M6     = 9600000U;
constexpr uint32_t kGeniClkSelMask       = 0x7U;
constexpr uint32_t kCbcrClkOff           = 1U << 31;
constexpr uint32_t kCbcrHwCtl            = 1U << 1;
constexpr uint32_t kCbcrNocFsmShift      = 28U;
constexpr uint32_t kCbcrNocFsmMask       = 0x7U;
constexpr uint32_t kCbcrNocFsmOn         = 2U;

enum ClockMode : uint8_t {
    kClkModeTcxo   = 0U, // 19.2 MHz BI_TCXO / 2 = 9.6 MHz (legacy / fallback / gk-touch-12m=0)
    kClkModeDfs    = 1U, // Hardware DFS table selected via SE_GENI_CLK_SEL (0 GCC RCG writes)
    kClkModeRcg120 = 2U, // Direct SE6 RCG2 = GPLL0/5 (120 MHz) / 10 = 12.0 MHz (when DFS=0)
};

struct ClockPlan {
    uint32_t clkSel;
    uint32_t div;
    uint32_t sclkHz;
    uint32_t actualHz;
};

// gcc_parent_map_0 (gcc-sc8280xp.c:227): 0=BI_TCXO, 1=GPLL0_OUT_MAIN, 6=GPLL0_OUT_EVEN.
inline uint64_t rcgSourceHz(unsigned srcSel,
                            uint64_t gpll0MainHz = kSpiGpll0MainHz,
                            uint64_t gpll0EvenHz = kSpiGpll0EvenHz) {
    if (srcSel == 0U) return kSpiTcxoHz;
    if (srcSel == 1U) return gpll0MainHz;
    if (srcSel == 6U) return gpll0EvenHz;
    return 0ULL;
}

// Compute Lucid 5LPE GPLL0 main and OUT_EVEN rates from hardware registers
// (clk-alpha-pll.c:clk_trion_pll_recalc_rate + clk_alpha_pll_postdiv_fabia_recalc_rate).
inline bool calcGpll0Rates(uint32_t lVal, uint32_t alphaVal, uint32_t userCtl,
                           uint64_t &mainHzOut, uint64_t &evenHzOut) {
    mainHzOut = 0ULL;
    evenHzOut = 0ULL;
    if (lVal == UINT32_MAX || alphaVal == UINT32_MAX || userCtl == UINT32_MAX) return false;
    const uint64_t l = lVal & 0xffffULL;
    if (l == 0ULL) return false;
    const uint64_t frac = alphaVal & 0xffffULL;
    const uint64_t mainHz = uint64_t(kSpiTcxoHz) * l + ((uint64_t(kSpiTcxoHz) * frac) >> 16);
    if (mainHz < 100000000ULL || mainHz > 1500000000ULL) return false;
    const unsigned postField = (userCtl >> 8) & 0xfU;
    unsigned evenDiv = 1U;
    if (postField == 0x1U) evenDiv = 2U;
    else if (postField == 0x3U) evenDiv = 4U;
    else if (postField == 0x7U) evenDiv = 8U;
    else if (postField == 0xfU) evenDiv = 16U;
    mainHzOut = mainHz;
    evenHzOut = mainHz / evenDiv;
    return true;
}

// Linux clk-rcg2.c:calc_rate() + clk_rcg2_dfs_populate_freq().
inline uint64_t calcRcgRateHz(uint64_t parentHz, uint32_t m, uint32_t n,
                              unsigned mode, unsigned hid) {
    if (!parentHz) return 0ULL;
    uint64_t rate = parentHz;
    if (hid) {
        rate = (rate * 2ULL) / uint64_t(hid + 1U);
    }
    if (mode) {
        if (!m || !n || m > n) return 0ULL;
        rate = (rate * uint64_t(m)) / uint64_t(n);
    }
    return rate;
}

inline uint64_t decodeDfsLevelHz(uint32_t cfg, uint32_t mReg, uint32_t nReg,
                                 uint64_t gpll0MainHz = kSpiGpll0MainHz,
                                 uint64_t gpll0EvenHz = kSpiGpll0EvenHz) {
    if (cfg == UINT32_MAX) return 0ULL;
    const unsigned src  = (cfg >> 8) & 0x7U;
    const unsigned mode = (cfg >> 12) & 0x3U;
    const unsigned hid  = cfg & 0x1fU;
    uint32_t m = 0U, n = 0U;
    if (mode) {
        if (mReg == UINT32_MAX || nReg == UINT32_MAX) return 0ULL;
        m = mReg & 0xffffU;
        n = ((~nReg) & 0xffffU) + m;
    }
    return calcRcgRateHz(rcgSourceHz(src, gpll0MainHz, gpll0EvenHz), m, n, mode, hid);
}

// Pick the DFS level giving the highest SPI clock <= targetHz (never overclocking),
// breaking ties in favor of the smallest divider (lowest source clock power).
inline bool chooseDfsClock(const uint64_t *levelHz, unsigned count,
                           unsigned oversampling, uint32_t targetHz,
                           ClockPlan &out) {
    out = {};
    if (!levelHz || !count || !oversampling || !targetHz) return false;
    bool found = false;
    for (unsigned l = 0U; l < count && l <= kGeniClkSelMask; ++l) {
        const uint64_t f = levelHz[l];
        if (!f || f > UINT32_MAX) continue;
        const uint64_t denom = uint64_t(targetHz) * uint64_t(oversampling);
        uint64_t div = (f + denom - 1ULL) / denom;
        if (div == 0ULL) div = 1ULL;
        if (div > 0xfffULL) continue;
        const uint64_t actual = f / (uint64_t(oversampling) * div);
        if (!actual || actual > targetHz) continue;
        if (!found || actual > out.actualHz ||
            (actual == out.actualHz && div < out.div)) {
            out.clkSel   = l;
            out.div      = static_cast<uint32_t>(div);
            out.sclkHz   = static_cast<uint32_t>(f);
            out.actualHz = static_cast<uint32_t>(actual);
            found = true;
        }
    }
    return found;
}

struct VoteSurvey {
    uint32_t haltBefore;
    uint32_t haltAfter;
    uint32_t hwcgMask;
    uint32_t voteOrig;
    uint32_t voteApplied;
    bool restored;
};

// Matches Linux clk-branch.c (clk_branch2_check_halt + clk_branch_in_hwcg_mode):
// a voted HWCG-capable AHB branch with HW_CTL (bit 1) set dynamically gates
// CLK_OFF while idle, so CLK_OFF=1 does not indicate a stuck clock.
inline bool isBranchHalted(unsigned index, uint32_t cbcr, uint32_t voteWord) {
    if (cbcr == UINT32_MAX) return true;
    if ((cbcr & kCbcrClkOff) == 0U) return false;
    if (((cbcr >> kCbcrNocFsmShift) & kCbcrNocFsmMask) == kCbcrNocFsmOn) return false;
    if ((kGccBranchHwcgMask & (1U << index)) != 0U &&
        (cbcr & kCbcrHwCtl) != 0U &&
        (voteWord & kGccVoteBits[index]) != 0U) {
        return false;
    }
    return true;
}

template <typename Bus>
inline uint32_t readHaltedBranches(const Bus &gcc, uint32_t voteWord = 0U,
                                   uint32_t *hwcgOut = nullptr) {
    uint32_t halted = 0U;
    uint32_t hwcg = 0U;
    for (unsigned i = 0U; i < 5U; ++i) {
        const uint32_t cbcr = gcc.read(kGccBranchOffs[i]);
        if (cbcr != UINT32_MAX &&
            (kGccBranchHwcgMask & (1U << i)) != 0U &&
            (cbcr & kCbcrHwCtl) != 0U) {
            hwcg |= (1U << i);
        }
        if (isBranchHalted(i, cbcr, voteWord)) halted |= (1U << i);
    }
    if (hwcgOut) *hwcgOut = hwcg;
    return halted;
}

// A stopped branch is a complete result. Do not read the gated aperture.
template <typename Bus>
const char *survey(Bus &gcc, Bus &wrapper, Bus &se, Info &info, uint32_t &halted) {
    info = {};
    halted = 0U;
    if (!gcc.map(kGccBase, kGccBranchLen)) return "gcc-map";
    halted = readHaltedBranches(gcc);
    if (halted) return "clocks";
    const auto *status = probeReadOnly(wrapper, se, info);
    if (strcmp(status, "ready")) return status;
    if (info.fifoDisabled) return "fifo-disabled";
    if (info.geniStatus & kStatusMActive) return "se-busy";
    if (info.dmaModeEn & 1U) return "dma";
    return status;
}

// Reversible opt-in survey (`gaokun-se6-probe=2`): temporarily votes only the
// halted QUP0 SE6 branch bits in GCC APPS vote register (0x00152008), runs
// strictly read-only `probeReadOnly`, and unconditionally restores the exact
// original vote word before returning. Zero SE6/QUP/TLMM/DMA writes.
template <typename GccRoBus, typename GccVoteBus, typename SeBus>
const char *surveyWithClockVote(GccRoBus &gcc, GccVoteBus &voteBus,
                                SeBus &wrapper, SeBus &se,
                                Info &info, VoteSurvey &vs,
                                unsigned pollLimit = 200U) {
    info = {};
    vs = {};
    if (!gcc.map(kGccBase, kGccBranchLen)) return "gcc-map";
    vs.haltBefore = readHaltedBranches(gcc, 0U, &vs.hwcgMask);
    vs.haltAfter = vs.haltBefore;
    if (!vs.haltBefore) {
        vs.restored = true;
        const auto *status = probeReadOnly(wrapper, se, info);
        if (strcmp(status, "ready")) return status;
        if (info.fifoDisabled) return "fifo-disabled";
        if (info.geniStatus & kStatusMActive) return "se-busy";
        if (info.dmaModeEn & 1U) return "dma";
        return status;
    }
    if (!voteBus.map(kGccVotePage, kGccVoteLen)) return "vote-map";
    vs.voteOrig = voteBus.read(kGccAppsVoteOff);
    if (vs.voteOrig == UINT32_MAX) return "vote-read";

    uint32_t addBits = 0U;
    for (unsigned i = 0U; i < 5U; ++i) {
        if (vs.haltBefore & (1U << i)) addBits |= kGccVoteBits[i];
    }
    vs.voteApplied = vs.voteOrig | addBits;
    const bool wroteVote = (vs.voteApplied != vs.voteOrig);
    if (wroteVote) voteBus.write(kGccAppsVoteOff, vs.voteApplied);

    for (unsigned iter = 0U; iter < pollLimit; ++iter) {
        vs.haltAfter = readHaltedBranches(gcc, vs.voteApplied, &vs.hwcgMask);
        if (vs.haltAfter == 0U) break;
        voteBus.delayUs(1U);
    }

    const char *status = "clocks-stuck";
    if (vs.haltAfter == 0U) {
        status = probeReadOnly(wrapper, se, info);
        if (!strcmp(status, "ready")) {
            if (info.fifoDisabled) status = "fifo-disabled";
            else if (info.geniStatus & kStatusMActive) status = "se-busy";
            else if (info.dmaModeEn & 1U) status = "dma";
        }
    }

    // Unconditionally restore original GCC APPS vote register if modified.
    if (wroteVote) {
        voteBus.write(kGccAppsVoteOff, vs.voteOrig);
        vs.restored = (voteBus.read(kGccAppsVoteOff) == vs.voteOrig);
    } else {
        vs.restored = true;
    }
    return status;
}

// Compute 4-byte big-endian FIFO packing config for 8-bit SPI words.
inline uint32_t packVector(unsigned startBit, unsigned lenMinus1, bool stop) {
    // GENI_PACK_DIR_SHIFT=4, MSB first, as in QcomGeniSpi config_packing.
    return ((startBit & 0x1fU) << 5) | (1U << 4) | ((lenMinus1 & 0x7U) << 1) | (stop ? 1U : 0U);
}

// Initialize SE6 strictly in FIFO/PIO mode (DMA mode explicitly disabled).
template <typename Bus>
const char *initFifo(Bus &wrapper, Bus &se, Info &info, bool allowFifoDisabled) {
    if (const char *err = probeReadOnly(wrapper, se, info)) {
        if (strcmp(err, "ready") != 0) return err;
    }
    if (info.fifoDisabled && !allowFifoDisabled) return "fifo-disabled";
    if (info.geniStatus & (kStatusMActive | kStatusSActive)) return "se-busy";
    // DMA_MODE_EN selects a transport; it is not a transfer-in-progress flag.
    info.gsiBefore = se.read(kSeGsiEventEn);
    info.dmaDebug = se.read(kSeDmaDebug0);
    if (info.gsiBefore == UINT32_MAX || info.dmaDebug == UINT32_MAX) return "dma-unreadable";
    if (info.dmaDebug & kDmaBusy) return "dma-active";
    // Linux geni_se_get_rx_fifo_depth: RX and TX need not be symmetric.
    const uint32_t rx = se.read(kSeHwParam1);
    info.rxFifoDepth = (rx >> 16) & (info.qupHwVer >= 0x300a0000U ? 0xffU : 0x3fU);
    if (info.rxFifoDepth < 4U || ((rx >> 24) & 0x3fU) != 32U) return "bad-rx-fifo";

    // qcom-geni-se.c:geni_se_io_set_mode / geni_se_select_fifo_mode and
    // hakios.himax.c:470. Do not reset DMA channels or publish descriptors.
    if ((se.read(kGeniStatus) & (kStatusMActive | kStatusSActive)) ||
        (se.read(kSeDmaDebug0) & kDmaBusy)) return "busy-before-fifo";
    se.write(kSeIrqEn, 0U);
    if (info.gsiBefore) se.write(kSeGsiEventEn, 0U);
    if (info.dmaModeEn & 1U) se.write(kGeniDmaModeEn, info.dmaModeEn & ~1U);
    if (se.read(kSeGsiEventEn) || (se.read(kGeniDmaModeEn) & 1U) ||
        (se.read(kSeDmaDebug0) & kDmaBusy) ||
        (se.read(kGeniStatus) & (kStatusMActive | kStatusSActive))) return "fifo-not-idle";
    se.write(kGeniForceDefault, 1U);
    se.write(kGeniCgcCtrl, se.read(kGeniCgcCtrl) | 0x7fU);
    se.write(kGeniOutputCtrl, 0x7fU);
    se.write(kGeniMIrqEn, 0U);
    se.write(kGeniSIrqEn, 0U);
    se.write(kGeniMIrqClear, UINT32_MAX);
    se.write(kGeniSIrqClear, UINT32_MAX);

    // Latch local M completion/error status for polling (hakios.himax.c).
    // SE_IRQ_EN stays masked: there is no external ISR or DMA consumer.
    se.write(kGeniMIrqEn, kMIrqCmdDone | kMIrqCancelDone | kMIrqAbortDone | kMIrqErrors);

    // 8-bit SPI words, 4 bytes per 32-bit FIFO word (MSB-first byte order).
    const uint32_t cfg0 = packVector(7U, 7U, false) | (packVector(15U, 7U, false) << 10);
    const uint32_t cfg1 = packVector(23U, 7U, false) | (packVector(31U, 7U, true) << 10);
    se.write(kGeniTxPackingCfg0, cfg0);
    se.write(kGeniTxPackingCfg1, cfg1);
    se.write(kGeniRxPackingCfg0, cfg0);
    se.write(kGeniRxPackingCfg1, cfg1);
    se.write(kSpiWordLen, 8U - 4U); // GENI_WORD_LEN_MIN = 4
    se.write(kGeniByteGran, 0U);
    se.write(kGeniTxWatermark, 1U);
    se.write(kGeniRxWatermark, 1U);
    se.write(kGeniRxRfrWatermark, info.rxFifoDepth - 2U);
    return nullptr;
}

template <typename Bus>
const char *setupMode(Bus &se, unsigned mode, unsigned chipSelect) {
    if (chipSelect > 3U) return "bad-cs";
    se.write(kSpiCpha, (mode & kModeCpha) ? 1U : 0U);
    se.write(kSpiCpol, (mode & kModeCpol) ? 4U : 0U);
    se.write(kSpiLoopback, (mode & kModeLoop) ? 1U : 0U);
    se.write(kSpiDemuxSel, chipSelect);
    se.write(kSpiDemuxOutputInv, (mode & kModeCsHigh) ? (1U << chipSelect) : 0U);
    se.write(kSpiTransCfg, se.read(kSpiTransCfg) & ~2U);
    return nullptr;
}

template <typename Bus>
const char *setClock(Bus &se, const Info &info, uint32_t speedHz, uint32_t sclkHz,
                     uint32_t clkSel, uint32_t &actualDivOut) {
    if (!speedHz || !sclkHz || !info.oversampling) return "bad-clk";
    const uint64_t denom = uint64_t(speedHz) * uint64_t(info.oversampling);
    uint64_t div = (uint64_t(sclkHz) + denom - 1ULL) / denom;
    if (div == 0ULL) div = 1ULL;
    if (div > 0xfffULL) return "clk-div-oob";
    actualDivOut = static_cast<uint32_t>(div);
    se.write(kGeniClkSel, clkSel);
    se.write(kGeniSerMClkCfg, (actualDivOut << 4) | 1U);
    return nullptr;
}

template <typename Bus>
void cancelCommand(Bus &se, unsigned pollLimit) {
    bool done = false;
    se.write(kGeniMCmdCtrl, kCmdCancel);
    for (unsigned i = 0; i < pollLimit; ++i) {
        if (se.read(kGeniMIrqStatus) & kMIrqCancelDone) {
            se.write(kGeniMIrqClear, kMIrqCancelDone);
            done = true;
            break;
        }
        se.delayUs(1U);
    }
    if (!done) {
        se.write(kGeniMCmdCtrl, kCmdAbort);
        for (unsigned i = 0; i < pollLimit; ++i) {
            if (se.read(kGeniMIrqStatus) & kMIrqAbortDone) {
                se.write(kGeniMIrqClear, kMIrqAbortDone);
                break;
            }
            se.delayUs(1U);
        }
    }
    // Drain any residual RX FIFO words so they cannot corrupt the next transfer.
    for (unsigned d = 0; d < 64U; ++d) {
        if ((se.read(kGeniRxFifoStatus) & kRxFifoWcMask) == 0U) break;
        (void)se.read(kGeniRxFifo0);
    }
    se.write(kGeniMIrqClear, UINT32_MAX);
}

// Polled FIFO/PIO SPI transfer (supports TX-only, RX-only, and full-duplex).
// Uses RX-first draining and bounded in-flight TX flow control so 5,135-byte
// HX83121A frames never overflow the RX FIFO at 9.6 MHz with zero DMA/SMMU.
template <typename Bus>
const char *transferFifo(Bus &se, const Info &info,
                         const uint8_t *tx, uint8_t *rx, size_t len,
                         bool keepCs, unsigned pollLimit, TransferStats &st) {
    st = {};
    if ((!tx && !rx) || len == 0U || len > kMaxTransLen || info.txFifoDepth == 0U)
        return "bad-param";
    if (se.read(kGeniStatus) & kStatusMActive) return "se-busy";

    const uint32_t opcode = (tx && rx) ? kCmdTxRx : (tx ? kCmdTxOnly : kCmdRxOnly);
    const uint32_t param  = keepCs ? kCmdParamFragment : 0U;

    se.write(kGeniMIrqClear, UINT32_MAX);
    if (tx) se.write(kSpiTxTransLen, static_cast<uint32_t>(len));
    if (rx) se.write(kSpiRxTransLen, static_cast<uint32_t>(len));
    se.write(kGeniMCmd0, (opcode << kCmdOpcodeShift) | param);

    size_t txDone = 0U;
    size_t rxDone = 0U;
    const unsigned maxFifoWords = info.txFifoDepth;
    const size_t maxInFlight = info.rxFifoDepth > 2U ? size_t(info.rxFifoDepth - 2U) * 4U : 4U;
    // In full-duplex mode with txFifoDepth >= rxFifoDepth, txDone - rxDone <= maxInFlight
    // already strictly bounds TX FIFO occupancy (< txFifoDepth), avoiding a per-iteration
    // uncached kGeniTxFifoStatus MMIO read across the QUP0 AHB bridge.
    const bool fullDuplexBounded =
        (tx != nullptr && rx != nullptr && info.txFifoDepth >= info.rxFifoDepth);

    for (unsigned iter = 0; iter < pollLimit; ++iter) {
        st.polls = iter + 1U;
        bool progressed = false;

        // 1. Drain RX FIFO first to prevent M_RX_FIFO_WR_ERR under preemption.
        if (rx && rxDone < len) {
            const uint32_t rxStat = se.read(kGeniRxFifoStatus);
            const unsigned wc = rxStat & kRxFifoWcMask;
            if (wc) {
                const bool hasLast = (rxStat & kRxFifoLast) != 0U;
                const unsigned lastValid = (rxStat >> 28) & kRxFifoLastValidMask;
                for (unsigned w = 0; w < wc && rxDone < len; ++w) {
                    const uint32_t word = se.read(kGeniRxFifo0);
                    unsigned bytes = 4U;
                    if (hasLast && w + 1U == wc && lastValid > 0U && lastValid <= 4U) {
                        bytes = lastValid;
                    }
                    const size_t rem = len - rxDone;
                    if (bytes == 4U && rem >= 4U) {
                        memcpy(rx + rxDone, &word, 4U);
                        rxDone += 4U;
                    } else {
                        for (unsigned b = 0; b < bytes && rxDone < len; ++b) {
                            rx[rxDone++] = static_cast<uint8_t>((word >> (b * 8U)) & 0xffU);
                        }
                    }
                }
                progressed = true;
            }
        }

        // 2. Feed TX FIFO while space and RX headroom are available.
        if (tx && txDone < len) {
            const size_t inFlightNow = (rx && txDone > rxDone) ? (txDone - rxDone) : 0U;
            if (!rx || inFlightNow < maxInFlight) {
                unsigned avail = 0U;
                if (fullDuplexBounded) {
                    const size_t headroom = maxInFlight - inFlightNow;
                    avail = static_cast<unsigned>((headroom + 3U) / 4U);
                    if (avail > maxFifoWords) avail = maxFifoWords;
                } else {
                    const uint32_t txUsed = se.read(kGeniTxFifoStatus) & kTxFifoWcMask;
                    if (txUsed < maxFifoWords) avail = maxFifoWords - txUsed;
                }
                for (unsigned w = 0; w < avail && txDone < len; ++w) {
                    const size_t rem = len - txDone;
                    const size_t chunk = (rem < 4U) ? rem : 4U;
                    const size_t inFlight = (txDone > rxDone) ? (txDone - rxDone) : 0U;
                    if (rx && inFlight + chunk > maxInFlight) break;
                    uint32_t word = 0U;
                    if (chunk == 4U) {
                        memcpy(&word, tx + txDone, 4U);
                        txDone += 4U;
                    } else {
                        for (size_t b = 0; b < chunk; ++b) {
                            word |= uint32_t(tx[txDone++]) << (b * 8U);
                        }
                    }
                    se.write(kGeniTxFifo0, word);
                    progressed = true;
                }
            }
        }

        // 3. Check IRQ / completion / errors. Avoid a per-iteration uncached MMIO
        // read of kGeniMIrqStatus while actively streaming mid-frame words; always
        // check on stall, completion boundary, or every 16th iteration for faults.
        const bool transferDone = rx ? (rxDone >= len) : (txDone >= len);
        if (!progressed || transferDone || ((iter & 15U) == 15U)) {
            const uint32_t irq = se.read(kGeniMIrqStatus);
            st.lastIrq = irq;
            if (irq & kMIrqErrors) {
                st.lastStatus = se.read(kGeniStatus);
                se.write(kGeniMIrqClear, irq);
                st.txBytes = txDone;
                st.rxBytes = rxDone;
                st.cancelled = true;
                cancelCommand(se, 64U);
                return "geni-err";
            }
            if (irq & kMIrqCmdDone) {
                st.lastStatus = se.read(kGeniStatus);
                se.write(kGeniMIrqClear, irq);
                // Final RX drain after CMD_DONE.
                if (rx && rxDone < len) {
                    const uint32_t rxStat = se.read(kGeniRxFifoStatus);
                    const unsigned wc = rxStat & kRxFifoWcMask;
                    const bool hasLast = (rxStat & kRxFifoLast) != 0U;
                    const unsigned lastValid = (rxStat >> 28) & kRxFifoLastValidMask;
                    for (unsigned w = 0; w < wc && rxDone < len; ++w) {
                        const uint32_t word = se.read(kGeniRxFifo0);
                        unsigned bytes = 4U;
                        if (hasLast && w + 1U == wc && lastValid > 0U && lastValid <= 4U)
                            bytes = lastValid;
                        const size_t rem = len - rxDone;
                        if (bytes == 4U && rem >= 4U) {
                            memcpy(rx + rxDone, &word, 4U);
                            rxDone += 4U;
                        } else {
                            for (unsigned b = 0; b < bytes && rxDone < len; ++b)
                                rx[rxDone++] = static_cast<uint8_t>((word >> (b * 8U)) & 0xffU);
                        }
                    }
                }
                st.txBytes = txDone;
                st.rxBytes = rxDone;
                if ((tx && txDone != len) || (rx && rxDone != len)) return "short-xfer";
                return nullptr;
            }
        }
        if (!progressed) se.delayUs(1U);
    }

    st.lastStatus = se.read(kGeniStatus);

    st.txBytes = txDone;
    st.rxBytes = rxDone;
    st.cancelled = true;
    cancelCommand(se, 64U);
    return "timeout";
}

struct Session {
    Info info;
    uint32_t hwcgMask;
    uint32_t voteOrig;
    uint32_t voteApplied;
    uint32_t addedVotes;
    uint32_t rcgCmd;
    uint32_t rcgCfg;
    uint32_t rcgCfgOrig;
    uint32_t rcgDfsr;
    uint32_t rcgDfsrAfter;
    uint32_t dfsPerfCfg;
    uint32_t dfsPerfM;
    uint32_t dfsPerfN;
    uint32_t gpll0L;
    uint32_t gpll0Alpha;
    uint32_t gpll0UserCtl;
    uint32_t gpll0MainHz;
    uint32_t gpll0EvenHz;
    uint32_t clkSel;
    uint32_t clkDiv;
    uint32_t sclkHz;
    uint32_t actualSpeedHz;
    uint8_t clockMode;
    uint8_t dfsActiveLevel;
    bool voteModified;
    bool rcgModified;
    bool seConfigured;
    bool active;
};

// Read-only parent clock resolution from an RCG2 (CFG_RCGR, M_REG, N_REG) or
// DFS perf entry (SE_PERF_DFSR[l], M[l], N[l]). Performs ZERO GCC/GPLL0 writes.
// Returns 0 on unreadable registers, unknown source, invalid MND, or unlocked GPLL0.
template <typename GccBus>
inline uint32_t resolveParentClockHz(const GccBus &gcc, uint32_t cfg,
                                     uint32_t mReg, uint32_t nReg,
                                     Session &sess) {
    if (cfg == UINT32_MAX) return 0U;
    const unsigned src = (cfg >> 8) & 0x7U;
    uint64_t gpll0Main = 0ULL;
    uint64_t gpll0Even = 0ULL;
    if (src == 1U || src == 6U) {
        const uint32_t mode = gcc.read(kGccGpll0ModeOff);
        if (mode == UINT32_MAX || (mode & kGccGpll0ActiveBit) == 0U) return 0U;
        const uint32_t lVal    = gcc.read(kGccGpll0LValOff);
        const uint32_t alpha   = gcc.read(kGccGpll0AlphaOff);
        const uint32_t userCtl = gcc.read(kGccGpll0UserCtlOff);
        if (!calcGpll0Rates(lVal, alpha, userCtl, gpll0Main, gpll0Even)) return 0U;
        sess.gpll0L       = lVal;
        sess.gpll0Alpha   = alpha;
        sess.gpll0UserCtl = userCtl;
        sess.gpll0MainHz  = static_cast<uint32_t>(gpll0Main);
        sess.gpll0EvenHz  = static_cast<uint32_t>(gpll0Even);
    } else if (src != 0U) {
        return 0U;
    }
    const uint64_t hz = decodeDfsLevelHz(cfg, mReg, nReg, gpll0Main, gpll0Even);
    if (!hz || hz > UINT32_MAX) return 0U;
    return static_cast<uint32_t>(hz);
}

// Verify GCC DFS hardware latched targetSel in SE_CMD_DFSR[4:1] (clk-rcg2.c:1694).
template <typename GccBus>
inline bool waitDfsActiveLevel(GccBus &gcc, uint32_t targetSel,
                               uint32_t &dfsrOut, uint8_t &activeOut,
                               unsigned pollLimit = 100U) {
    for (unsigned i = 0U; i < pollLimit; ++i) {
        const uint32_t d = gcc.read(kGccSe6RcgDfsrOff);
        dfsrOut = d;
        if (d != UINT32_MAX && (d & kGccDfsEnableBit) != 0U) {
            const uint32_t active = (d >> kGccDfsActiveShift) & kGccDfsActiveMask;
            activeOut = static_cast<uint8_t>(active);
            if (active == targetSel) return true;
        }
        if (i + 1U < pollLimit) gcc.delayUs(1U);
    }
    return false;
}

// Select DFS level `targetSel`, verify SE_GENI_CLK_SEL readback, program
// GENI_SER_M_CLK_CFG from `targetSclk`, and confirm SE_CMD_DFSR[4:1] == targetSel.
// Gates GENI_SER_M_CLK_CFG = 0 if readback or DFS latch verification fails.
template <typename GccBus, typename SeBus>
inline bool programAndVerifyDfsLevel(GccBus &gcc, SeBus &se, Session &sess,
                                     uint32_t targetSpeed, uint32_t targetSclk,
                                     uint32_t targetSel, unsigned pollLimit = 100U) {
    se.write(kGeniClkSel, targetSel);
    const uint32_t selRb = se.read(kGeniClkSel);
    if (selRb == UINT32_MAX || (selRb & kGeniClkSelMask) != targetSel) {
        se.write(kGeniSerMClkCfg, 0U);
        return false;
    }
    if (setClock(se, sess.info, targetSpeed, targetSclk, targetSel, sess.clkDiv) != nullptr) {
        se.write(kGeniSerMClkCfg, 0U);
        return false;
    }
    if (!waitDfsActiveLevel(gcc, targetSel, sess.rcgDfsrAfter, sess.dfsActiveLevel, pollLimit)) {
        se.write(kGeniSerMClkCfg, 0U);
        return false;
    }
    return true;
}

template <typename GccBus, typename GccVoteBus>
inline bool ensureGpll0Locked(const GccBus &gcc, GccVoteBus &voteBus,
                              unsigned pollLimit = 1000U) {
    const uint32_t orig = voteBus.read(kGccGpll0VoteOff);
    if (orig == UINT32_MAX) return false;
    if ((orig & kGccGpll0VoteBit) == 0U) {
        voteBus.write(kGccGpll0VoteOff, orig | kGccGpll0VoteBit);
        const uint32_t ack = voteBus.read(kGccGpll0VoteOff);
        if (ack == UINT32_MAX || (ack & kGccGpll0VoteBit) == 0U) return false;
    }
    for (unsigned i = 0U; i < pollLimit; ++i) {
        const uint32_t mode = gcc.read(kGccGpll0ModeOff);
        if (mode != UINT32_MAX && (mode & kGccGpll0ActiveBit) != 0U) return true;
        voteBus.delayUs(10U);
    }
    return false;
}

template <typename GccBus>
inline bool updateSe6RcgCfg(GccBus &gcc, uint32_t newCfg, unsigned pollLimit = 1000U) {
    const uint32_t cmd = gcc.read(kGccSe6RcgCmdOff);
    if (cmd == UINT32_MAX || (cmd & kGccRcgCmdUpdate) != 0U) return false;
    gcc.write(kGccSe6RcgCfgOff, newCfg);
    gcc.write(kGccSe6RcgCmdOff, cmd | kGccRcgCmdUpdate);
    bool cleared = false;
    for (unsigned i = 0U; i < pollLimit; ++i) {
        const uint32_t cur = gcc.read(kGccSe6RcgCmdOff);
        if (cur != UINT32_MAX && (cur & kGccRcgCmdUpdate) == 0U) {
            cleared = true;
            break;
        }
        gcc.delayUs(1U);
    }
    if (!cleared) return false;
    const uint32_t rb = gcc.read(kGccSe6RcgCfgOff);
    return rb != UINT32_MAX && (rb & kGccSe6CfgMask) == (newCfg & kGccSe6CfgMask);
}

template <typename GccBus, typename GccVoteBus, typename SeBus>
void releaseFifoSession(GccBus &gcc, GccVoteBus &voteBus, SeBus &se, Session &sess) {
    if (sess.clockMode == kClkModeDfs) {
        se.write(kGeniSerMClkCfg, 0U);
        se.write(kGeniClkSel, 0U);
    } else if (sess.rcgModified) {
        se.write(kGeniSerMClkCfg, 0U);
        (void)updateSe6RcgCfg(gcc, sess.rcgCfgOrig, 1000U);
        sess.rcgModified = false;
    } else if (sess.seConfigured) {
        se.write(kGeniSerMClkCfg, 0U);
    }
    // RMW only the SE6-exclusive clock vote (bit 16) if newly added by this session,
    // preserving shared QUP0 AHB/core clocks (needed by I2C4 fallback), shared
    // GCC_GPLL0 vote (0x52028 bit 0, shared with EC/Wi-Fi), and concurrent votes.
    const uint32_t clearBits = sess.addedVotes & kGccVoteBits[0];
    if (sess.voteModified && clearBits != 0U) {
        const uint32_t cur = voteBus.read(kGccAppsVoteOff);
        if (cur != UINT32_MAX) voteBus.write(kGccAppsVoteOff, cur & ~clearBits);
    }
    sess.voteModified = false;
    sess.addedVotes = 0U;
    sess.clockMode = kClkModeTcxo;
    sess.seConfigured = false;
    sess.active = false;
}

// Acquire QUP0 SE6 strictly in FIFO/PIO mode (no DMA, no forced FIFO when
// FIFO_IF_DISABLE is set). When speedHz > 9.6 MHz (e.g. 12.0 MHz DSDT rate):
//   - If hardware DFS is already enabled (SE_CMD_DFSR bit 0 = 1), votes shared
//     GCC_GPLL0 and selects the optimal DFS level via SE_GENI_CLK_SEL (0 GCC RCG writes).
//   - If DFS is disabled (bit 0 = 0), votes GCC_GPLL0 and programs SE6 RCG2 to
//     Linux F(120MHz, GPLL0_MAIN, 5, 0, 0) (no MND) -> /10 = exact 12.0 MHz.
//   - On any lock/DFS/RCG failure, fails closed cleanly to 9.6 MHz BI_TCXO/2.
// On failure, restores any modified clock state and RMW-clears only SE6-exclusive vote.
template <typename GccBus, typename GccVoteBus, typename SeBus>
const char *acquireFifoSession(GccBus &gcc, GccVoteBus &voteBus,
                               SeBus &wrapper, SeBus &se,
                               Session &sess,
                               unsigned mode, unsigned chipSelect,
                               uint32_t speedHz, uint32_t sclkHz,
                               unsigned pollLimit = 200U) {
    sess = {};
    if (!gcc.map(kGccBase, kGccBranchLen)) return "gcc-map";
    if (!voteBus.map(kGccVotePage, kGccVoteLen)) return "vote-map";
    sess.voteOrig = voteBus.read(kGccAppsVoteOff);
    if (sess.voteOrig == UINT32_MAX) return "vote-read";

    uint32_t allVotes = 0U;
    for (unsigned i = 0U; i < 5U; ++i) allVotes |= kGccVoteBits[i];
    sess.voteApplied = sess.voteOrig | allVotes;
    sess.addedVotes = sess.voteApplied & ~sess.voteOrig;
    if (sess.addedVotes != 0U) {
        voteBus.write(kGccAppsVoteOff, sess.voteApplied);
        sess.voteModified = true;
    }

    // CLK_OFF may remain asserted on the idle voted AHB. Never assume a
    // requested vote reached GCC before using the HWCG exception.
    const uint32_t ack = voteBus.read(kGccAppsVoteOff);
    if (ack == UINT32_MAX || (ack & allVotes) != allVotes) {
        releaseFifoSession(gcc, voteBus, se, sess);
        return "vote-unconfirmed";
    }
    uint32_t halted = UINT32_MAX;
    for (unsigned iter = 0U; iter < pollLimit; ++iter) {
        halted = readHaltedBranches(gcc, ack, &sess.hwcgMask);
        if (halted == 0U) break;
        voteBus.delayUs(1U);
    }
    auto fail = [&](const char *reason) -> const char * {
        releaseFifoSession(gcc, voteBus, se, sess);
        return reason;
    };
    if (halted != 0U) return fail("clocks-stuck");

    // Snapshot SE6 RCG/DFSR state (0x17868, 0x1786c, 0x1787c).
    sess.rcgCmd     = gcc.read(kGccSe6RcgCmdOff);
    sess.rcgCfg     = gcc.read(kGccSe6RcgCfgOff);
    sess.rcgCfgOrig = sess.rcgCfg;
    sess.rcgDfsr    = gcc.read(kGccSe6RcgDfsrOff);

    const char *probe = probeReadOnly(wrapper, se, sess.info);
    if (strcmp(probe, "ready") != 0) return fail(probe);
    if (sess.info.fifoDisabled) return fail("fifo-disabled");
    if (sess.info.geniStatus & kStatusMActive) return fail("se-busy");

    if (const char *err = initFifo(wrapper, se, sess.info, /*allowFifoDisabled=*/false))
        return fail(err);
    sess.seConfigured = true;
    if (const char *err = setupMode(se, mode, chipSelect))
        return fail(err);
    if (!speedHz || !sclkHz) return fail("bad-clk");
    if (sess.rcgDfsr == UINT32_MAX) return fail("clk-src-unknown");

    // Safe fallback ceiling when 12 MHz is disabled or unavailable: <= 9.6 MHz,
    // ALWAYS divided from the real hardware parent clock (never a blind 19.2 MHz assumption).
    const uint32_t fallbackSpeed = (speedHz > kSpiFallbackHz9M6) ? kSpiFallbackHz9M6 : speedHz;
    uint32_t chosenSpeed = fallbackSpeed;
    uint32_t chosenSclk  = 0U;
    uint32_t chosenSel   = 0U;
    sess.clockMode       = kClkModeTcxo;
    sess.rcgDfsrAfter    = sess.rcgDfsr;
    sess.dfsActiveLevel  = static_cast<uint8_t>((sess.rcgDfsr >> kGccDfsActiveShift) & kGccDfsActiveMask);

    if ((sess.rcgDfsr & kGccDfsEnableBit) != 0U) {
        // Path A: Hardware DFS enabled.
        bool dfsPromoted = false;
        if (speedHz > kSpiFallbackHz9M6 && ensureGpll0Locked(gcc, voteBus)) {
            sess.gpll0L       = gcc.read(kGccGpll0LValOff);
            sess.gpll0Alpha   = gcc.read(kGccGpll0AlphaOff);
            sess.gpll0UserCtl = gcc.read(kGccGpll0UserCtlOff);
            uint64_t gpll0Main = 0ULL, gpll0Even = 0ULL;
            if (calcGpll0Rates(sess.gpll0L, sess.gpll0Alpha, sess.gpll0UserCtl, gpll0Main, gpll0Even)) {
                sess.gpll0MainHz = static_cast<uint32_t>(gpll0Main);
                sess.gpll0EvenHz = static_cast<uint32_t>(gpll0Even);
                uint64_t levelHz[kGccDfsLevels]{};
                uint32_t perfCfg[kGccDfsLevels]{};
                uint32_t perfM[kGccDfsLevels]{};
                uint32_t perfN[kGccDfsLevels]{};
                for (unsigned l = 0U; l < kGccDfsLevels; ++l) {
                    perfCfg[l] = gcc.read(kGccSe6DfsPerfCfgBase + l * 4U);
                    perfM[l]   = gcc.read(kGccSe6DfsPerfMBase + l * 4U);
                    perfN[l]   = gcc.read(kGccSe6DfsPerfNBase + l * 4U);
                    levelHz[l] = decodeDfsLevelHz(perfCfg[l], perfM[l], perfN[l], gpll0Main, gpll0Even);
                }
                ClockPlan plan{};
                if (chooseDfsClock(levelHz, kGccDfsLevels, sess.info.oversampling, speedHz, plan) &&
                    plan.actualHz > kSpiFallbackHz9M6 &&
                    programAndVerifyDfsLevel(gcc, se, sess, speedHz, plan.sclkHz, plan.clkSel, 100U)) {
                    sess.dfsPerfCfg = perfCfg[plan.clkSel];
                    sess.dfsPerfM   = perfM[plan.clkSel];
                    sess.dfsPerfN   = perfN[plan.clkSel];
                    chosenSpeed     = speedHz;
                    chosenSclk      = plan.sclkHz;
                    chosenSel       = plan.clkSel;
                    sess.clockMode  = kClkModeDfs;
                    dfsPromoted     = true;
                }
            }
        }
        if (!dfsPromoted) {
            // DFS fallback or gk-touch-12m=0: resolve SE_PERF_DFSR[0] read-only (0 GCC/GPLL0 writes),
            // verify SE_GENI_CLK_SEL == 0 readback, divide from real lvl0Hz, and confirm SE_CMD_DFSR[4:1] == 0.
            const uint32_t perfCfg0 = gcc.read(kGccSe6DfsPerfCfgBase);
            const uint32_t perfM0   = gcc.read(kGccSe6DfsPerfMBase);
            const uint32_t perfN0   = gcc.read(kGccSe6DfsPerfNBase);
            const uint32_t lvl0Hz   = resolveParentClockHz(gcc, perfCfg0, perfM0, perfN0, sess);
            if (!lvl0Hz) return fail("clk-src-unknown");
            se.write(kGeniSerMClkCfg, 0U);
            if (!programAndVerifyDfsLevel(gcc, se, sess, fallbackSpeed, lvl0Hz, 0U, 100U))
                return fail("dfs-unlatched");
            sess.dfsPerfCfg = perfCfg0;
            sess.dfsPerfM   = perfM0;
            sess.dfsPerfN   = perfN0;
            chosenSpeed     = fallbackSpeed;
            chosenSclk      = lvl0Hz;
            chosenSel       = 0U;
            sess.clockMode  = kClkModeTcxo;
        }
    } else {
        // Path B: Hardware DFS disabled (direct SE6 RCG2).
        bool rcgPromoted = false;
        if (speedHz > kSpiFallbackHz9M6 && sess.rcgCfgOrig != UINT32_MAX &&
            sess.rcgCmd != UINT32_MAX && (sess.rcgCmd & kGccRcgCmdUpdate) == 0U &&
            ensureGpll0Locked(gcc, voteBus)) {
            sess.gpll0L       = gcc.read(kGccGpll0LValOff);
            sess.gpll0Alpha   = gcc.read(kGccGpll0AlphaOff);
            sess.gpll0UserCtl = gcc.read(kGccGpll0UserCtlOff);
            uint64_t gpll0Main = 0ULL, gpll0Even = 0ULL;
            if (calcGpll0Rates(sess.gpll0L, sess.gpll0Alpha, sess.gpll0UserCtl, gpll0Main, gpll0Even)) {
                sess.gpll0MainHz = static_cast<uint32_t>(gpll0Main);
                sess.gpll0EvenHz = static_cast<uint32_t>(gpll0Even);
                const uint64_t rcg120 = calcRcgRateHz(gpll0Main, 0U, 0U, 0U, 9U);
                if (rcg120 > kSpiFallbackHz9M6 && rcg120 <= UINT32_MAX) {
                    if ((sess.rcgCfgOrig & kGccSe6CfgMask) == kGccSe6Cfg120MHz) {
                        chosenSpeed    = speedHz;
                        chosenSclk     = static_cast<uint32_t>(rcg120);
                        chosenSel      = 0U;
                        sess.clockMode = kClkModeRcg120;
                        rcgPromoted    = true;
                    } else {
                        se.write(kGeniSerMClkCfg, 0U);
                        const uint32_t targetCfg = (sess.rcgCfgOrig & ~kGccSe6CfgMask) | kGccSe6Cfg120MHz;
                        if (updateSe6RcgCfg(gcc, targetCfg, 1000U)) {
                            sess.rcgModified = true;
                            sess.rcgCmd      = gcc.read(kGccSe6RcgCmdOff);
                            sess.rcgCfg      = gcc.read(kGccSe6RcgCfgOff);
                            chosenSpeed      = speedHz;
                            chosenSclk       = static_cast<uint32_t>(rcg120);
                            chosenSel        = 0U;
                            sess.clockMode   = kClkModeRcg120;
                            rcgPromoted      = true;
                        } else {
                            // Fail closed: restore original RCG config (unsticking pending CMD_UPDATE if needed)
                            // and strictly verify CMD_UPDATE == 0 and CFG_RCGR == rcgCfgOrig before continuing.
                            const uint32_t curCmd = gcc.read(kGccSe6RcgCmdOff);
                            const uint32_t curCfg = gcc.read(kGccSe6RcgCfgOff);
                            if (curCmd != UINT32_MAX && (curCmd & kGccRcgCmdUpdate) != 0U) {
                                gcc.write(kGccSe6RcgCfgOff, sess.rcgCfgOrig);
                                for (unsigned i = 0U; i < 1000U; ++i) {
                                    const uint32_t c = gcc.read(kGccSe6RcgCmdOff);
                                    if (c != UINT32_MAX && (c & kGccRcgCmdUpdate) == 0U) break;
                                    gcc.delayUs(1U);
                                }
                            } else if (curCfg != UINT32_MAX &&
                                       (curCfg & kGccSe6CfgMask) != (sess.rcgCfgOrig & kGccSe6CfgMask)) {
                                (void)updateSe6RcgCfg(gcc, sess.rcgCfgOrig, 1000U);
                            }
                            const uint32_t checkCmd = gcc.read(kGccSe6RcgCmdOff);
                            const uint32_t checkCfg = gcc.read(kGccSe6RcgCfgOff);
                            sess.rcgCmd = checkCmd;
                            sess.rcgCfg = checkCfg;
                            if (checkCmd == UINT32_MAX || checkCfg == UINT32_MAX ||
                                (checkCmd & kGccRcgCmdUpdate) != 0U ||
                                (checkCfg & kGccSe6CfgMask) != (sess.rcgCfgOrig & kGccSe6CfgMask)) {
                                return fail("rcg-restore-failed");
                            }
                        }
                    }
                }
            }
        }
        if (!rcgPromoted) {
            // DFS=0 fallback or gk-touch-12m=0: strictly read-only parent clock resolution
            // from live CFG_RCGR / M_REG / N_REG (0 GCC/GPLL0 writes).
            const uint32_t curCmd = gcc.read(kGccSe6RcgCmdOff);
            const uint32_t curCfg = gcc.read(kGccSe6RcgCfgOff);
            const uint32_t curM   = gcc.read(kGccSe6RcgMOff);
            const uint32_t curN   = gcc.read(kGccSe6RcgNOff);
            sess.rcgCmd = curCmd;
            sess.rcgCfg = curCfg;
            if (curCmd == UINT32_MAX || (curCmd & kGccRcgCmdUpdate) != 0U)
                return fail("clk-src-unknown");
            const uint32_t parentHz = resolveParentClockHz(gcc, curCfg, curM, curN, sess);
            if (!parentHz) return fail("clk-src-unknown");
            chosenSpeed    = fallbackSpeed;
            chosenSclk     = parentHz;
            chosenSel      = 0U;
            sess.clockMode = kClkModeTcxo;
        }
        if (const char *err = setClock(se, sess.info, chosenSpeed, chosenSclk, chosenSel, sess.clkDiv))
            return fail(err);
    }

    sess.clkSel        = chosenSel;
    sess.sclkHz        = chosenSclk;
    sess.actualSpeedHz = chosenSclk / (sess.info.oversampling * sess.clkDiv);
    sess.active        = true;
    return nullptr;
}

inline size_t formatLine(const char *result, const Info &info, char *buf, size_t n) {
    if (!buf || n == 0U) return 0U;
    const int w = snprintf(
        buf, n,
        "SPI6 end=%s qup=%x fw=%x proto=%u ifdis=%x dma=%x depth=%u width=%u ovs=%u st=%x",
        result ? result : "null",
        info.qupHwVer, info.fwRev, info.protocol, info.ifDisable, info.dmaModeEn,
        info.txFifoDepth, info.fifoWidthBits, info.oversampling, info.geniStatus);
    if (w < 0) {
        buf[0] = '\0';
        return 0U;
    }
    return static_cast<size_t>(w) >= n ? (n - 1U) : static_cast<size_t>(w);
}

} // namespace GaokunGeniSpi
