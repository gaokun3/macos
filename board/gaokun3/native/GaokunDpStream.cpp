// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpStream.cpp: DP controller stream programming for external DP0/DP1.

#include "GaokunDpStream.h"

namespace GaokunDp {
namespace {
constexpr uint32_t kStreamDispccBase = 0x0af00000u;
constexpr uint32_t kAhbHwVersion = 0x000u;
}

void dpRationalBestApproximation(uint32_t numerator, uint32_t denominator,
                                 uint32_t maxNum, uint32_t maxDen,
                                 uint32_t &bestNum, uint32_t &bestDen) {
    bestNum = 0;
    bestDen = 1;
    if (denominator == 0u) return;
    uint32_t a = numerator, b = denominator;
    uint32_t p0 = 0u, q0 = 1u, p1 = 1u, q1 = 0u;
    do {
        const uint32_t t = a / b;
        a -= t * b;
        const uint32_t tmp = a;
        a = b;
        b = tmp;
        if (p1 > (maxNum - p0) / t) break;
        if (q1 > (maxDen - q0) / t) break;
        p0 += t * p1;
        q0 += t * q1;
        const uint32_t tp = p0;
        p0 = p1;
        p1 = tp;
        const uint32_t tq = q0;
        q0 = q1;
        q1 = tq;
    } while (b != 0u);
    bestNum = p1;
    bestDen = q1;
}

bool dpPixelClockMnd(uint32_t rateKbps, uint32_t targetPixelKHz,
                     uint32_t &m, uint32_t &n, uint32_t &d) {
    if (!(rateKbps == kDpRateRbrKbps || rateKbps == kDpRateHbrKbps ||
          rateKbps == kDpRateHbr2Kbps || rateKbps == kDpRateHbr3Kbps) ||
        targetPixelKHz == 0u)
        return false;
    // qmp_v3_configure_dp_clocks: dp_pixel_hw = 810 MHz for RBR,
    // 1350 MHz for HBR/HBR2/HBR3.
    const uint32_t parentKHz =
        (rateKbps == kDpRateRbrKbps)
            ? 810000u : 1350000u;
    uint32_t bestNum = 0, bestDen = 0;
    dpRationalBestApproximation(parentKHz, targetPixelKHz, 0xffffu, 0xffffu,
                                bestNum, bestDen);
    if (bestNum == 0u || bestDen == 0u) return false;
    // clk_rcg2_dp_set_rate calls rational(...,&den,&num), so M=its best_den
    // and N is the complement of (best_num - best_den). Linux example
    // 1080p60 wide=0 @1350MHz: m=11, N=0xffa6, D=0xff9b.
    m = bestDen & 0xffffu;
    n = (~(bestNum - bestDen)) & 0xffffu;
    d = (~bestNum) & 0xffffu;
    return true;
}

bool dpMvidNvid(uint32_t rateKbps, uint32_t streamRateKHz,
                uint32_t &mvid, uint32_t &nvid) {
    if (streamRateKHz == 0u) return false;
    uint32_t rateKHz = 0, pixelDiv = 0;
    switch (rateKbps) {
        case kDpRateRbrKbps: rateKHz = 162000u; pixelDiv = 2u; break;
        case kDpRateHbrKbps: rateKHz = 270000u; pixelDiv = 2u; break;
        case kDpRateHbr2Kbps: rateKHz = 540000u; pixelDiv = 4u; break;
        case kDpRateHbr3Kbps: rateKHz = 810000u; pixelDiv = 6u; break;
        default: return false;
    }
    const uint32_t dispccInput = (rateKHz * 10u) / pixelDiv;
    uint32_t bestNum = 0, bestDen = 0;
    dpRationalBestApproximation(dispccInput, streamRateKHz, 0xffffu, 0xffffu,
                                bestNum, bestDen);
    if (bestNum == 0u || bestDen == 0u) return false;
    const uint32_t pixelM = bestDen & 0xffffu;
    const uint32_t pixelN = (~(bestNum - bestDen)) & 0xffffu;
    uint32_t mv = (pixelM & 0xffffu) * 5u;
    uint32_t nv = (0xffffu & (~pixelN)) + pixelM;
    if (nv < 0x8000u) {
        const uint32_t k = 0x8000u / nv;
        mv = k * mv;
        nv = k * nv;
    }
    if (rateKbps == kDpRateHbr2Kbps) nv *= 2u;
    if (rateKbps == kDpRateHbr3Kbps) nv *= 3u;
    mvid = mv;
    nvid = nv;
    return true;
}

bool dpSimpleTu(uint32_t rateKbps, uint8_t lanes, uint32_t pixelClockKHz,
                uint32_t hactive, uint32_t htotal, uint8_t bpp,
                uint32_t &tuMinus1, uint32_t &validBoundary) {
    (void)hactive;
    (void)htotal;
    if (lanes == 0u || bpp == 0u || pixelClockKHz == 0u) return false;
    // rateKbps is in kbps (5,400,000 for HBR2); fork lclk is MHz (540).
    const uint32_t lclkMHz = rateKbps / 10000u;
    if (lclkMHz == 0u) return false;
    const uint64_t num = (uint64_t)pixelClockKHz * bpp * 1000000000ull;
    // pclk is kHz, lclk is MHz: multiply the denominator by 1000.
    const uint64_t den = (uint64_t)1000u * 8u * lanes * lclkMHz;
    if (den == 0u || uint64_t(pixelClockKHz) * bpp > den) return false;
    const uint64_t ratio1e9 = num / den;
    uint32_t bestTu = 0;
    uint64_t bestErr = ~0ull;
    for (uint32_t tu = 32u; tu <= 64u; ++tu) {
        const uint64_t product = ratio1e9 * tu;
        const uint64_t valid = (product + 1000000000ull - 1ull) / 1000000000ull;
        const uint64_t err = valid * 1000000000ull - product;
        if (err < bestErr) {
            bestErr = err;
            bestTu = tu;
        }
    }
    if (bestTu == 0u) return false;
    const uint64_t product = ratio1e9 * bestTu;
    const uint64_t valid = (product + 1000000000ull - 1ull) / 1000000000ull;
    if (valid == 0u || valid > bestTu) return false;
    tuMinus1 = bestTu - 1u;
    validBoundary = (uint32_t)valid;
    return true;
}

bool DpStream::rwRead(uint32_t base, uint32_t off, uint32_t &v) {
    v = bus_.read32(bus_.ctx, base + off);
    return v != kMmioReadInvalid;
}

void DpStream::rwWrite(uint32_t base, uint32_t off, uint32_t v) {
    bus_.write32(bus_.ctx, base + off, v);
}

bool DpStream::startPixelClock(const DpDisplayMode &mode, uint32_t rateKbps,
                               DpStreamResult *out) {
    DpStreamResult r;
    if (mode.width == 0u || mode.height == 0u || mode.interlaced) {
        r.error = DpStreamError::BadMode;
        if (out) *out = r;
        return false;
    }
    const bool ok = enablePixelClock(mode, rateKbps, r);
    if (!ok) {
        r.error = DpStreamError::PixelClockFailed;
        lastStep_ = 601;
    }
    if (out) *out = r;
    return ok;
}

bool DpStream::enablePixelClock(const DpDisplayMode &mode, uint32_t rateKbps,
                                DpStreamResult &r) {
    if (pixelOn_) {
        // Idempotent only for the exact clock currently programmed. Changing
        // mode/link rate must stop the stream and reset PIXEL0 first; silently
        // returning the old clock would show a mode with the wrong pclk.
        if (rateKbps != pixelRateKbps_ || mode.pixelClockKHz != pixelClockKHz_)
            return false;
        uint32_t m = 0, n = 0, d = 0;
        if (!dpPixelClockMnd(rateKbps, mode.pixelClockKHz, m, n, d)) return false;
        r.pixelM = m; r.pixelN = n; r.pixelD = d;
        r.pixelClockEnabled = true;
        return true;
    }
    uint32_t m = 0, n = 0, d = 0;
    if (!dpPixelClockMnd(rateKbps, mode.pixelClockKHz, m, n, d)) return false;
    const uint32_t cmd = port_.dispccPixel0CmdRcg;
    uint32_t oldCfg = 0;
    if (!rwRead(kStreamDispccBase, cmd + 4u, oldCfg)) return false;
    // dpPixelClockMnd already produced the M/N/D register values; mode is
    // DUAL_EDGE (0x2000) whenever N != 0xffff (i.e. fractional ratio).
    // SC8280XP disp_cc_parent_map_1 selects DP1 VCO_DIV with 4, not 2.
    const uint32_t vcoSource=port_.port==1u ? 4u : 2u;
    uint32_t cfg = (oldCfg & 0xffu) | (vcoSource << 8) | ((n == 0xffffu) ? 0u : 0x2000u);
    rwWrite(kStreamDispccBase, cmd + 8u, m);
    rwWrite(kStreamDispccBase, cmd + 12u, n);
    rwWrite(kStreamDispccBase, cmd + 16u, d);
    rwWrite(kStreamDispccBase, cmd + 4u, cfg);
    uint32_t cmdVal = 0;
    if (!rwRead(kStreamDispccBase, cmd, cmdVal)) return false;
    rwWrite(kStreamDispccBase, cmd, cmdVal | 1u); // CMD update; preserve root enable etc
    // Poll update bit self-clear.
    for (uint32_t waited = 0;;) {
        uint32_t v = 0;
        if (rwRead(kStreamDispccBase, cmd, v) && (v & 1u) == 0u) break;
        if (waited >= 10000u) return false;
        bus_.delayUs(bus_.ctx, 100u);
        waited += 100u;
    }
    const uint32_t branchAddr = kStreamDispccBase + port_.dispccPixel0Cbcr;
    const uint32_t bv = bus_.read32(bus_.ctx, branchAddr);
    if (bv == kMmioReadInvalid) return false;
    pixelWasOn_ = (bv & 1u) != 0u;
    if (!pixelWasOn_) {
        bus_.write32(bus_.ctx, branchAddr, bv | 1u);
    }
    for (uint32_t waited = 0;;) {
        const uint32_t v = bus_.read32(bus_.ctx, branchAddr);
        if (v != kMmioReadInvalid && (v & 1u) != 0u && (v & (1u << 31)) == 0u)
            break;
        if (waited >= 10000u) {
            // Failed enables never set pixelOn_. Drop only our own vote,
            // preserving unrelated bits and firmware-owned pixel clocks.
            if (!pixelWasOn_ && v != kMmioReadInvalid && (v & 1u))
                bus_.write32(bus_.ctx, branchAddr, v & ~1u);
            return false;
        }
        bus_.delayUs(bus_.ctx, 100u);
        waited += 100u;
    }
    r.pixelM = m; r.pixelN = n; r.pixelD = d; r.pixelCfg = cfg;
    r.pixelClockEnabled = true;
    pixelOn_ = true;
    pixelRateKbps_ = rateKbps;
    pixelClockKHz_ = mode.pixelClockKHz;
    return true;
}

void DpStream::disablePixelClock() {
    if (!pixelOn_) return;
    if (!pixelWasOn_) {
        const uint32_t addr = kStreamDispccBase + port_.dispccPixel0Cbcr;
        const uint32_t v = bus_.read32(bus_.ctx, addr);
        if (v != kMmioReadInvalid && (v & 1u) != 0u)
            bus_.write32(bus_.ctx, addr, v & ~1u);
    }
    pixelOn_ = false;
    pixelRateKbps_ = 0u;
    pixelClockKHz_ = 0u;
}

bool DpStream::mainlinkReadyPoll() {
    for (uint32_t waited = 0;;) {
        uint32_t v = 0;
        if (rwRead(port_.dpLinkBase, kDpLinkMainlinkReady, v) && (v & 1u) != 0u)
            return true;
        if (waited >= 10000u) return false;
        bus_.delayUs(bus_.ctx, 500u);
        waited += 500u;
    }
}

DpStreamError DpStream::program(const DpDisplayMode &mode, uint32_t rateKbps,
                                uint8_t lanes, DpStreamResult *out) {
    DpStreamResult r;
    DpDpuIntfTiming t;
    if (!dpComputeDpuIntfTiming(mode, t) || mode.width == 0u ||
        mode.height == 0u || mode.interlaced) {
        r.error = DpStreamError::BadMode;
        if (out) *out = r;
        return r.error;
    }
    if (!(rateKbps == kDpRateRbrKbps || rateKbps == kDpRateHbrKbps ||
          rateKbps == kDpRateHbr2Kbps || rateKbps == kDpRateHbr3Kbps) ||
        !(lanes == 1u || lanes == 2u || lanes == 4u)) {
        r.error = DpStreamError::BadRate;
        if (out) *out = r;
        return r.error;
    }
    // Uncompressed RGB888 over the wire, independent of scanout packing.
    if (!dpModeFitsLink(mode,rateKbps,lanes,24u)) {
        r.error = DpStreamError::BadRate;
        if (out) *out = r;
        return r.error;
    }
    lastStep_ = 600;
    if (!enablePixelClock(mode, rateKbps, r)) {
        r.error = DpStreamError::PixelClockFailed;
        lastStep_ = 601;
        if (out) *out = r;
        return r.error;
    }

    // 2. Peripheral flush mode from AHB HW_VERSION (>= 1.2 -> SDE_PERIPH_UPDATE
    // = 3<<23; older -> UPDATE_SDP = 1<<23). A 0/unreadable version defaults
    // to the modern encoding; TODO(verify) on E Go.
    uint32_t hwrev = 0;
    if (!rwRead(port_.dpAhbBase, kAhbHwVersion, hwrev)) {
        r.error = DpStreamError::ReadFailed;
        if (out) *out = r;
        return r.error;
    }
    const uint32_t flushMode = (hwrev == 0u || hwrev >= 0x10020000u)
        ? (3u << 23) : (1u << 23);
    uint32_t v = 0;
    if (!rwRead(port_.dpLinkBase, kDpLinkMainlinkCtrl, v)) {
        r.error = DpStreamError::ReadFailed; if (out) *out = r; return r.error;
    }
    rwWrite(port_.dpLinkBase, kDpLinkMainlinkCtrl,
            (v & ~(3u << 23)) | flushMode);
    // 3. Lane map 1:1.
    rwWrite(port_.dpLinkBase, kDpLinkL2pLaneMap, 0xe4u);

    // 4. CONFIGURATION_CTRL stream fields: clear RGB/YUV (12:11), BPC (9:8),
    // SEND_VSC (7); RGB444, 8bpc (tbd=1), no VSC, no PSR.
    if (!rwRead(port_.dpLinkBase, kDpLinkConfigurationCtrl, v)) {
        r.error = DpStreamError::ReadFailed; if (out) *out = r; return r.error;
    }
    v &= ~0x1880u;
    v |= (1u << 8);
    rwWrite(port_.dpLinkBase, kDpLinkConfigurationCtrl, v);
    r.streamConfig = v;
    // 5. MISC1/MISC0: sync clock, colorimetry legacy RGB(0), 8bpc tbd=1.
    if (!rwRead(port_.dpLinkBase, kDpLinkMisc1Misc0, v)) {
        r.error = DpStreamError::ReadFailed; if (out) *out = r; return r.error;
    }
    v &= ~((0x7u << 5) | (0x3u << 1) | 0x1u);
    v |= 0x1u | (1u << 5);
    rwWrite(port_.dpLinkBase, kDpLinkMisc1Misc0, v);
    r.misc0 = v;

    // 6. Force DP P0 widebus OFF (bit4); DPU INTF_CONFIG2 bit0 is 0 in Dpu.
    uint32_t p0cfg = 0;
    if (!rwRead(port_.dpP0Base, 0x014u, p0cfg)) {
        r.error = DpStreamError::ReadFailed; if (out) *out = r; return r.error;
    }
    p0cfg &= ~(1u << 4);
    rwWrite(port_.dpP0Base, 0x014u, p0cfg);

    // 7. MSA (native, unhalved; widebus off).
    const uint32_t hTotal = mode.hTotal ? mode.hTotal : t.hsyncPeriod;
    const uint32_t vTotal = mode.vTotal ? mode.vTotal : t.vsyncPeriod;
    const uint32_t hsyncStart = (uint32_t)mode.width + mode.hFrontPorch;
    const uint32_t vsyncStart = (uint32_t)mode.height + mode.vFrontPorch;
    r.msaTotal = (vTotal << 16) | hTotal;
    r.msaSyncStart = ((vTotal - vsyncStart) << 16) | (hTotal - hsyncStart);
    r.msaWidthPol = ((uint32_t)mode.vSyncWidth << 16) |
                    ((mode.vSyncPositive ? 0u : 1u) << 31) |
                    ((uint32_t)mode.hSyncWidth << 0) |
                    ((mode.hSyncPositive ? 0u : 1u) << 15);
    r.msaActive = ((uint32_t)mode.height << 16) | mode.width;
    rwWrite(port_.dpLinkBase, kDpLinkMsaHorVer, r.msaTotal);
    rwWrite(port_.dpLinkBase, kDpLinkStartHorVer, r.msaSyncStart);
    rwWrite(port_.dpLinkBase, kDpLinkWidthPolarity, r.msaWidthPol);
    rwWrite(port_.dpLinkBase, kDpLinkActiveHorVer, r.msaActive);

    // 8. MVID/NVID (uses full stream pixel clock, independent of widebus).
    if (!dpMvidNvid(rateKbps, mode.pixelClockKHz, r.mvid, r.nvid)) {
        r.error = DpStreamError::BadRate; if (out) *out = r; return r.error;
    }
    rwWrite(port_.dpLinkBase, kDpLinkMvid, r.mvid);
    rwWrite(port_.dpLinkBase, kDpLinkNvid, r.nvid);
    // 9. DSC DTO = 0.
    rwWrite(port_.dpP0Base, 0x07cu, 0u);
    // 10. TU / VALID_BOUNDARY (simple non-DSC selection).
    if (!dpSimpleTu(rateKbps, lanes, mode.pixelClockKHz, mode.width, hTotal, 24u,
                    r.tuSizeMinus1, r.validBoundary)) {
        r.error = DpStreamError::BadMode; if (out) *out = r; return r.error;
    }
    // Linux _dp_ctrl_calc_tu(): REG_DP_VALID_BOUNDARY packs
    // valid_boundary_link[15:0] | (delay_start_link[31:16]), where
    // delay_start_link = filler_size + ceil(4 * lclk / pclk). Leaving
    // delay_start_link == 0 causes immediate line FIFO underrun on real sinks.
    const uint32_t tuSize = r.tuSizeMinus1 + 1u;
    const uint32_t fillerSize = (tuSize > r.validBoundary) ? (tuSize - r.validBoundary) : 0u;
    const uint32_t lclkKHz = rateKbps / 10u;
    const uint32_t extraBufMargin =
        (uint32_t)(((uint64_t)4u * lclkKHz + mode.pixelClockKHz - 1u) / mode.pixelClockKHz);
    const uint32_t delayStartLink = fillerSize + extraBufMargin;
    r.delayStartLink = delayStartLink;
    r.validBoundary2 = 0u; // no boundary moderation / delay in this first cut
    rwWrite(port_.dpLinkBase, kDpLinkValidBoundary,
            (delayStartLink << 16) | (r.validBoundary & 0xffffu));
    rwWrite(port_.dpLinkBase, kDpLinkTu, r.tuSizeMinus1);
    rwWrite(port_.dpLinkBase, kDpLinkValidBoundary2, r.validBoundary2);

    idleResult_ = DpIdleResult::NotRequested;
    // 11. Clear a stale READY_FOR_VIDEO latched bit, then SEND_VIDEO + wait.
    bus_.write32(bus_.ctx, port_.dpAhbBase + kDpAhbIntrStatus2, 1u << 1);
    if (!ctrl_.sendVideo()) {
        r.error = DpStreamError::VideoNotReady;
        lastStep_ = 602;
        if (out) *out = r;
        return r.error;
    }
    r.videoSent = true;
    r.mainlinkReady = mainlinkReadyPoll();
    r.error = DpStreamError::Ok;
    lastStep_ = 0;
    if (out) *out = r;
    return DpStreamError::Ok;
}

DpIdleResult DpStream::pushIdle() {
    if (idleResult_ != DpIdleResult::NotRequested) return DpIdleResult::NotRequested;
    idleResult_ = DpIdleResult::Timeout;
    // Linux msm_dp_ctrl_push_idle waits for IDLE_PATTERN_SENT (30ms).
    // Poll its raw latch, acknowledging only this event, before PIXEL0 off.
    const uint32_t status=port_.dpAhbBase+kDpAhbIntrStatus2;
    constexpr uint32_t sent=1u<<3;
    bus_.write32(bus_.ctx,status,sent<<1);
    rwWrite(port_.dpLinkBase, kDpLinkStateCtrl, 0x100u);
    for (unsigned i=0;i<=300;++i) {
        uint32_t v=bus_.read32(bus_.ctx,status);
        if (v==kMmioReadInvalid) {
            idleResult_ = DpIdleResult::InvalidRead;
            break;
        }
        if (v&sent) {
            bus_.write32(bus_.ctx,status,sent<<1);
            idleResult_ = DpIdleResult::Confirmed;
            break;
        }
        if (i<300) bus_.delayUs(bus_.ctx,100u);
    }
    return idleResult_;
}

DpIdleResult DpStream::stop() {
    // Best-effort PUSH_IDLE then release the pixel branch if we enabled it.
    const auto result = pushIdle();
    disablePixelClock();
    return result;
}

} // namespace GaokunDp
