// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpuProbe.h: 100% read-only SC8280XP MDSS0 / DPU 8.0 hardware survey
// for Huawei MateBook E Go (HX83121A dual-DSI DSC 1600x2560 60Hz/120Hz panel).
//
// Grounded in gaokun3-linux:
//   - arch/arm64/boot/dts/qcom/sc8280xp.dtsi (mdss0 @ 0x0ae00000, mdp @ 0x0ae01000)
//   - drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_8_0_sc8280xp.h
//   - drivers/gpu/drm/msm/disp/dpu1/dpu_hw_{ctl,intf,sspp}.c
//   - drivers/gpu/drm/panel/panel-himax-hx83121a.c (120Hz vtotal=2736, 60Hz vtotal=5472)
//
// Safety contract: strictly read-only (`Bus` only needs `map()` and `read()`).
// Zero MMIO writes, zero clock/SMMU/display pipeline mutation.
#pragma once
#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL) || defined(GK3_MAIN)
#include <sys/systm.h>
#else
#include <stdio.h>
#endif

namespace GaokunDpuProbe {

constexpr uint32_t kMdss0Base = 0x0ae00000U;
constexpr uint32_t kMdss0Len  = 0x00001000U;
constexpr uint32_t kDpu0Base  = 0x0ae01000U;
constexpr uint32_t kDpu0Len   = 0x00040000U; // Covers VIG0..3, CTL0..5, DMA0..3, INTF1/2

// MDSS top-level
constexpr uint32_t kMdssHwVersion = 0x000U;

// DPU 8.0 CTL_0..CTL_5 (relative to kDpu0Base)
constexpr uint32_t kCtlBase   = 0x15000U;
constexpr uint32_t kCtlStride = 0x01000U;
constexpr unsigned kCtlCount  = 6U;
constexpr uint32_t kCtlTopOff         = 0x014U;
constexpr uint32_t kCtlFlushRegOff    = 0x018U;
constexpr uint32_t kCtlDscActiveOff   = 0x0e8U;
constexpr uint32_t kCtlIntfActiveOff  = 0x0f4U;
constexpr uint32_t kCtlFetchPipeOff   = 0x0fcU;

// DPU 8.0 SSPP (VIG0..3 and DMA0..3, relative to kDpu0Base)
// Linux fc0dc32e1 dpu_hw_sspp.c: SRC_XY=0x08, OUT_XY=0x10, UNPACK_PATTERN=0x34.
constexpr uint32_t kVigBase    = 0x04000U;
constexpr uint32_t kDmaBase    = 0x24000U;
constexpr uint32_t kSsppStride = 0x02000U;
constexpr uint32_t kSsppSrcSizeOff   = 0x00U;
constexpr uint32_t kSsppSrcXyOff     = 0x08U;
constexpr uint32_t kSsppOutSizeOff   = 0x0cU;
constexpr uint32_t kSsppOutXyOff     = 0x10U;
constexpr uint32_t kSsppSrc0AddrOff  = 0x14U;
constexpr uint32_t kSsppYStride0Off  = 0x24U;
constexpr uint32_t kSsppSrcFmtOff    = 0x30U;
constexpr uint32_t kSsppUnpackOff    = 0x34U;
constexpr uint32_t kSsppOpModeOff    = 0x38U;

// DPU 8.0 INTF_1 (DSI0) & INTF_2 (DSI1), relative to kDpu0Base
constexpr uint32_t kIntf1Base = 0x35000U;
constexpr uint32_t kIntf2Base = 0x36000U;
constexpr uint32_t kIntfTimingEnOff   = 0x000U;
constexpr uint32_t kIntfHsyncCtlOff   = 0x008U;
constexpr uint32_t kIntfVsyncPerF0Off = 0x00cU;
constexpr uint32_t kIntfVsyncPwF0Off  = 0x014U;
constexpr uint32_t kIntfVStartF0Off   = 0x01cU;
constexpr uint32_t kIntfVEndF0Off     = 0x024U;
constexpr uint32_t kIntfHctlOff       = 0x03cU;
constexpr uint32_t kIntfCfg2Off       = 0x060U;
constexpr uint32_t kIntfFrameCntOff   = 0x0acU;
constexpr uint32_t kIntfLineCntOff    = 0x0b0U;
constexpr uint32_t kIntfStatusOff     = 0x26cU;

// Linux fc0dc32e1664 dpu_hw_intf_get_status(): core >= 5 uses STATUS[0].
// TIMING_ENGINE_EN is the programmed control, not proof of a running link.
// Like ShengDpuObservation.c (358df514adf2), bracket counters with stable
// status/control. A sample that straddles a frame boundary cannot retire a
// page or establish that the counters match.
struct Scan {
    uint32_t enableMask, activeMask, master, secondary, flush;
};

template<class Bus>
inline bool readScan(const Bus &bus, Scan &out) {
    out = {};
    auto masks = [&](uint32_t &en, uint32_t &active) {
        const auto e1 = bus.read(kIntf1Base + kIntfTimingEnOff);
        const auto e2 = bus.read(kIntf2Base + kIntfTimingEnOff);
        const auto s1 = bus.read(kIntf1Base + kIntfStatusOff);
        const auto s2 = bus.read(kIntf2Base + kIntfStatusOff);
        if (e1 == UINT32_MAX || e2 == UINT32_MAX || s1 == UINT32_MAX || s2 == UINT32_MAX)
            return false;
        en = (e1 & 1U) | ((e2 & 1U) << 1);
        active = (s1 & 1U) | ((s2 & 1U) << 1);
        return (active & 1U) != 0;
    };
    Scan s{};
    if (!masks(s.enableMask, s.activeMask)) return false;
    const bool dual = (s.activeMask & 2U) != 0;
    s.master = bus.read(kIntf1Base + kIntfFrameCntOff);
    if (dual) s.secondary = bus.read(kIntf2Base + kIntfFrameCntOff);
    s.flush = bus.read(kCtlBase + kCtlFlushRegOff);
    if (s.master == UINT32_MAX || s.secondary == UINT32_MAX || s.flush == UINT32_MAX ||
        (dual && s.secondary != bus.read(kIntf2Base + kIntfFrameCntOff)) ||
        s.master != bus.read(kIntf1Base + kIntfFrameCntOff)) return false;
    uint32_t en, active;
    if (!masks(en, active) || s.enableMask != en || s.activeMask != active) return false;
    out = s;
    return true;
}

// Bound the instant of a dual-link sample. The caller compares raw frame
// counters across sleep, independently of software flips or clock offsets.
template<class Bus, class Clock>
inline int scanSnapshot(const Bus &bus, Clock ticks, uint32_t freq, char *text, size_t cap) {
    if (!freq || !text || !cap) return 0;
    Scan scan{};
    const uint64_t start = ticks();
    if (!readScan(bus, scan) || scan.activeMask != 3) return 0;
    const uint64_t end = ticks();
    if (end < start || end - start > freq / 1000) return 0;
    const int n = snprintf(text, cap, "v=1 freq=%u start=%llu end=%llu en=%u active=%u left=%u right=%u",
        freq, (unsigned long long)start, (unsigned long long)end, scan.enableMask,
        scan.activeMask, scan.master, scan.secondary);
    return n > 0 && size_t(n) < cap ? n + 1 : 0;
}

struct IntfInfo {
    uint32_t en;
    uint32_t status;
    uint32_t hsyncCtl;
    uint32_t vsyncPeriod;
    uint32_t cfg2;
    uint32_t frameCount;
    uint32_t lineCount;
    uint32_t htotal;
    uint32_t vtotal;
    unsigned hzGuess;
    bool dsc;
    bool widebus;
};

struct PipeInfo {
    int index; // 0..3 = VIG0..3, 4..7 = DMA0..3, -1 = none
    uint32_t srcAddr;
    uint32_t srcW;
    uint32_t srcH;
    uint32_t srcX;
    uint32_t srcY;
    uint32_t outW;
    uint32_t outH;
    uint32_t outX;
    uint32_t outY;
    uint32_t stride;
    uint32_t format;
    uint32_t unpack;
    uint32_t opMode;
};

struct Survey {
    uint32_t mdssHwVer;
    int activeCtl;
    uint32_t ctlIntfActive;
    uint32_t ctlDscActive;
    uint32_t ctlFetchPipe;
    uint32_t ctlTop;
    uint32_t ctlFlush;
    IntfInfo intf1;
    IntfInfo intf2;
    unsigned activePipes;
    PipeInfo primaryPipe;
    PipeInfo secondaryPipe;
    bool splitValid;
    uint32_t splitIova;
    uint32_t splitUnpack;
};

template <typename Bus>
inline void readIntf(const Bus &dpu, uint32_t base, IntfInfo &out) {
    out = {};
    out.en          = dpu.read(base + kIntfTimingEnOff);
    out.status      = dpu.read(base + kIntfStatusOff);
    out.hsyncCtl    = dpu.read(base + kIntfHsyncCtlOff);
    out.vsyncPeriod = dpu.read(base + kIntfVsyncPerF0Off);
    out.cfg2        = dpu.read(base + kIntfCfg2Off);
    out.frameCount  = dpu.read(base + kIntfFrameCntOff);
    out.lineCount   = dpu.read(base + kIntfLineCntOff);

    out.htotal  = out.hsyncCtl >> 16;
    out.vtotal  = out.htotal ? (out.vsyncPeriod / out.htotal) : 0U;
    out.dsc     = ((out.cfg2 >> 12) & 1U) != 0U;
    out.widebus = (out.cfg2 & 1U) != 0U;
    // panel-himax-hx83121a.c: 120Hz DSC vtotal=2736, 60Hz DSC vtotal=5472.
    if (out.vtotal >= 2600U && out.vtotal <= 2900U) out.hzGuess = 120U;
    else if (out.vtotal >= 5200U && out.vtotal <= 5700U) out.hzGuess = 60U;
    else out.hzGuess = 0U;
}

template <typename MdssBus, typename DpuBus>
const char *survey(MdssBus &mdss, DpuBus &dpu, Survey &out) {
    out = {};
    out.activeCtl = -1;
    out.primaryPipe.index = -1;
    out.secondaryPipe.index = -1;

    if (!mdss.map(kMdss0Base, kMdss0Len)) return "mdss-map";
    out.mdssHwVer = mdss.read(kMdssHwVersion);
    if (!out.mdssHwVer || out.mdssHwVer == UINT32_MAX) return "unclocked";

    if (!dpu.map(kDpu0Base, kDpu0Len)) return "dpu-map";

    for (unsigned i = 0U; i < kCtlCount; ++i) {
        const uint32_t base = kCtlBase + i * kCtlStride;
        const uint32_t intfAct = dpu.read(base + kCtlIntfActiveOff);
        if (intfAct != 0U && intfAct != UINT32_MAX) {
            out.activeCtl     = static_cast<int>(i);
            out.ctlIntfActive = intfAct;
            out.ctlDscActive  = dpu.read(base + kCtlDscActiveOff);
            out.ctlFetchPipe  = dpu.read(base + kCtlFetchPipeOff);
            out.ctlTop        = dpu.read(base + kCtlTopOff);
            out.ctlFlush      = dpu.read(base + kCtlFlushRegOff);
            break;
        }
    }

    readIntf(dpu, kIntf1Base, out.intf1);
    readIntf(dpu, kIntf2Base, out.intf2);

    auto fillPipe = [&](PipeInfo &p, unsigned idx, uint32_t base, uint32_t addr, uint32_t srcSz) {
        const uint32_t srcXy = dpu.read(base + kSsppSrcXyOff);
        const uint32_t outSz = dpu.read(base + kSsppOutSizeOff);
        const uint32_t outXy = dpu.read(base + kSsppOutXyOff);
        p.index   = static_cast<int>(idx);
        p.srcAddr = addr;
        p.srcW    = srcSz & 0xffffU;
        p.srcH    = srcSz >> 16;
        p.srcX    = srcXy & 0xffffU;
        p.srcY    = srcXy >> 16;
        p.outW    = outSz & 0xffffU;
        p.outH    = outSz >> 16;
        p.outX    = outXy & 0xffffU;
        p.outY    = outXy >> 16;
        p.stride  = dpu.read(base + kSsppYStride0Off) & 0xffffU;
        p.format  = dpu.read(base + kSsppSrcFmtOff);
        p.unpack  = dpu.read(base + kSsppUnpackOff);
        p.opMode  = dpu.read(base + kSsppOpModeOff);
    };

    // Inspect VIG0..3 (indices 0..3) and DMA0..3 (indices 4..7).
    // Capture both primary and secondary active pipes (for dual-VIG split verification).
    for (unsigned idx = 0U; idx < 8U; ++idx) {
        const uint32_t base = (idx < 4U)
            ? (kVigBase + idx * kSsppStride)
            : (kDmaBase + (idx - 4U) * kSsppStride);
        const uint32_t addr = dpu.read(base + kSsppSrc0AddrOff);
        const uint32_t srcSz = dpu.read(base + kSsppSrcSizeOff);
        if (!addr || addr == UINT32_MAX || !srcSz || srcSz == UINT32_MAX) continue;
        ++out.activePipes;
        if (out.primaryPipe.index < 0) {
            fillPipe(out.primaryPipe, idx, base, addr, srcSz);
        } else if (out.secondaryPipe.index < 0) {
            fillPipe(out.secondaryPipe, idx, base, addr, srcSz);
        }
    }

    // Check DPU8 dual-VIG split scanout contract (matches GaokunDpuFlip::inspectSplit).
    if (out.activeCtl == 0 && out.ctlFetchPipe == 0x30000U &&
        out.ctlIntfActive == 0x6U && out.ctlDscActive == 0x3U &&
        out.primaryPipe.index == 0 && out.secondaryPipe.index == 1) {
        constexpr uint32_t kStride = 1600U * 4U;
        constexpr uint64_t kWindow = (4000ULL + 1ULL) * 4096ULL;
        const PipeInfo *pipes[2] = {&out.primaryPipe, &out.secondaryPipe};
        uint32_t first[2]{};
        bool ok = true;
        for (unsigned i = 0U; i < 2U; ++i) {
            const PipeInfo &p = *pipes[i];
            if (!p.srcAddr || (p.srcAddr & 3U) || p.srcY != 0U || p.srcX > 800U ||
                p.srcAddr > UINT32_MAX - 4U * p.srcX ||
                p.srcW != 800U || p.srcH != 2560U || p.outW != 800U || p.outH != 2560U ||
                p.stride != kStride || p.format != 0x237ffU || p.opMode != 0x80000000U ||
                !p.unpack || p.unpack == UINT32_MAX ||
                (i && p.unpack != out.primaryPipe.unpack)) {
                ok = false;
                break;
            }
            first[i] = p.srcAddr + 4U * p.srcX;
        }
        if (ok && uint64_t(first[0]) + kWindow <= (1ULL << 32) &&
            first[1] == first[0] + kStride / 2U) {
            out.splitValid  = true;
            out.splitIova   = first[0];
            out.splitUnpack = out.primaryPipe.unpack;
        }
    }

    if (out.activeCtl < 0 && !out.intf1.en && !out.intf2.en) return "idle";
    return "ready";
}

inline void formatRows(const char *result, const Survey &s, char (*rows)[96]) {
    const char *r = result ? result : "null";
    snprintf(rows[0], 96, "DPU0 end=%s hw=%x ctl=%d intf=%x dsc=%x fetch=%x",
             r, s.mdssHwVer, s.activeCtl, s.ctlIntfActive, s.ctlDscActive, s.ctlFetchPipe);
    snprintf(rows[1], 96, "DPU1 i1=%u/%u ht=%u vt=%u hz=%u dsc=%u w=%u fc=%u lc=%u i2=%u",
             s.intf1.en & 1U, s.intf1.status & 1U,
             s.intf1.htotal, s.intf1.vtotal, s.intf1.hzGuess,
             unsigned(s.intf1.dsc), unsigned(s.intf1.widebus),
             s.intf1.frameCount, s.intf1.lineCount, s.intf2.en & 1U);
    snprintf(rows[2], 96, "DPU2 p=%u/%d addr=%x sz=%ux%u str=%u fmt=%x op=%x",
             s.activePipes, s.primaryPipe.index, s.primaryPipe.srcAddr,
             s.primaryPipe.srcW, s.primaryPipe.srcH,
             s.primaryPipe.stride, s.primaryPipe.format, s.primaryPipe.opMode);
}

// Dual-VIG split read-only diagnostic row (both pipe addresses, X-crops, unpack, CTL flush, INTF2 fc).
inline void formatSplitRow(const Survey &s, char *row, size_t cap) {
    if (!row || cap == 0U) return;
    snprintf(row, cap, "DPU2B p2=%d a=%x/%x x=%u/%u upk=%x fl=%x i2=%u sp=%u",
             s.secondaryPipe.index, s.primaryPipe.srcAddr, s.secondaryPipe.srcAddr,
             s.primaryPipe.srcX, s.secondaryPipe.srcX, s.primaryPipe.unpack,
             s.ctlFlush, s.intf2.frameCount, unsigned(s.splitValid));
}

} // namespace GaokunDpuProbe
