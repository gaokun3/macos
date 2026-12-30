// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpVideo.cpp: BGRA test patterns, DPU INTF timing conversion and the
// DP controller P0 checkerboard TPG.

#include "GaokunDpVideo.h"

namespace GaokunDp {
namespace {

constexpr uint32_t kMaxPatternDim = 16384u;

inline void putBgra(uint8_t *p, uint32_t rgb) {
    p[0] = (uint8_t)(rgb & 0xffu);
    p[1] = (uint8_t)((rgb >> 8) & 0xffu);
    p[2] = (uint8_t)((rgb >> 16) & 0xffu);
    p[3] = 0xffu;
}

uint32_t solidRgb(DpTestPattern pattern) {
    switch (pattern) {
        case DpTestPattern::SolidWhite: return 0x00ffffffu;
        case DpTestPattern::SolidRed: return 0x00ff0000u;
        case DpTestPattern::SolidGreen: return 0x0000ff00u;
        case DpTestPattern::SolidBlue: return 0x000000ffu;
        case DpTestPattern::SolidBlack: return 0x00000000u;
        default: return 0x00ffffffu;
    }
}

bool mulFits(uint32_t a, uint32_t b) {
    return b == 0u || a <= 0xffffffffu / b;
}

} // namespace

uint32_t dpFillTestPattern(uint8_t *dst, uint32_t width, uint32_t height,
                           uint32_t strideBytes, DpTestPattern pattern) {
    if (dst == nullptr || width == 0u || height == 0u ||
        width > kMaxPatternDim || height > kMaxPatternDim)
        return 0u;
    if (!mulFits(width, 4u)) return 0u;
    const uint32_t rowBytes = width * 4u;
    if (strideBytes < rowBytes || (strideBytes & 3u) != 0u) return 0u;
    if (!mulFits(strideBytes, height)) return 0u;

    static constexpr uint32_t kBarRgb[8] = {
        0x00ffffffu, // white
        0x00ffff00u, // yellow
        0x0000ffffu, // cyan
        0x0000ff00u, // green
        0x00ff00ffu, // magenta
        0x00ff0000u, // red
        0x000000ffu, // blue
        0x00000000u, // black
    };

    for (uint32_t y = 0; y < height; ++y) {
        uint8_t *row = dst + (size_t)y * strideBytes;
        for (uint32_t x = 0; x < width; ++x) {
            uint32_t rgb = 0;
            switch (pattern) {
                case DpTestPattern::SolidWhite:
                case DpTestPattern::SolidRed:
                case DpTestPattern::SolidGreen:
                case DpTestPattern::SolidBlue:
                case DpTestPattern::SolidBlack:
                    rgb = solidRgb(pattern);
                    break;
                case DpTestPattern::ColorBars8: {
                    uint32_t idx = (uint32_t)(((uint64_t)x * 8u) / width);
                    if (idx > 7u) idx = 7u;
                    rgb = kBarRgb[idx];
                    break;
                }
                case DpTestPattern::GrayscaleRamp: {
                    const uint32_t v = (width <= 1u)
                        ? 0u
                        : (uint32_t)(((uint64_t)x * 255u) / (width - 1u));
                    rgb = (v << 16) | (v << 8) | v;
                    break;
                }
                case DpTestPattern::Checkerboard: {
                    const uint32_t cell = ((x >> 5) ^ (y >> 5)) & 1u;
                    rgb = cell ? 0x00ffffffu : 0x00000000u;
                    break;
                }
                default:
                    rgb = 0x00ffffffu;
                    break;
            }
            putBgra(row + (size_t)x * 4u, rgb);
        }
    }
    return rowBytes * height;
}

bool dpComputeDpuIntfTiming(const DpDisplayMode &mode, DpDpuIntfTiming &out) {
    out = DpDpuIntfTiming{};
    if (mode.width == 0u || mode.height == 0u || mode.interlaced) return false;
    if (mode.hSyncWidth == 0u || mode.vSyncWidth == 0u) return false;
    // drm_mode_to_intf_timing_params() for INTF_DP: "Shift timings to align
    // to bottom right": front porch is folded into back porch and front
    // becomes 0 before dpu_hw_intf_setup_timing_engine(). This is why the
    // observed 1080p60 values are HCTL=0x08970118 / VSTART=0x183d0 rather
    // than the pre-shift CVT porches.
    const uint32_t hBack = (uint32_t)mode.hBackPorch + mode.hFrontPorch;
    const uint32_t vBack = (uint32_t)mode.vBackPorch + mode.vFrontPorch;
    const uint32_t hsp = (uint32_t)mode.hSyncWidth + hBack +
                         mode.width;
    const uint32_t vsp = (uint32_t)mode.vSyncWidth + vBack +
                         mode.height;
    if (hsp == 0u || vsp == 0u || hsp > 0xffffu || vsp > 0xffffu) return false;
    if (mode.hTotal != 0u && mode.hTotal != hsp) return false;
    if (mode.vTotal != 0u && mode.vTotal != vsp) return false;
    if ((uint64_t)hsp * vsp > 0xffffffffull) return false;

    // dpu_hw_intf_setup_timing_engine(): initial values, then the DP branch.
    uint64_t displayVStart = (uint64_t)(mode.vSyncWidth + vBack) * hsp;
    uint64_t displayVEnd = (uint64_t)vsp * hsp - 1ull;
    const uint32_t hsyncStartX = hBack + mode.hSyncWidth;

    // DP timing adjustment (lines 192-207 of dpu_hw_intf.c).
    displayVStart += (uint32_t)mode.hSyncWidth + hBack;
    const uint32_t activeHStart = hsyncStartX;
    const uint64_t activeHEnd64 = (uint64_t)activeHStart + mode.width - 1u;
    const uint64_t activeVStart = displayVStart;
    const uint64_t activeVEnd = activeVStart + (uint64_t)mode.height * hsp - 1u;
    if (activeHEnd64 > 0xffffu || displayVStart > 0xffffffffull ||
        displayVEnd > 0xffffffffull || activeVEnd > 0xffffffffull)
        return false;

    const uint32_t activeHctl =
        ((uint32_t)activeHEnd64 << 16) | activeHStart;
    out.valid = true;
    out.hsyncPeriod = hsp;
    out.vsyncPeriod = vsp;
    out.hsyncCtl = (hsp << 16) | mode.hSyncWidth;
    out.vsyncPeriodF0 = hsp * vsp;
    out.vsyncPulseWidthF0 = hsp * mode.vSyncWidth;
    out.displayVStartF0 = (uint32_t)displayVStart;
    out.displayVEndF0 = (uint32_t)displayVEnd;
    out.activeVStartF0 = (uint32_t)activeVStart;
    out.activeVEndF0 = (uint32_t)activeVEnd;
    out.displayHctl = activeHctl; // DP branch sets display_hctl = active_hctl
    out.activeHctl = activeHctl;
    // drm_mode_to_intf_timing_params(): polarity bit is 1 for active-low
    // (DRM_MODE_FLAG_NVSYNC/NHSYNC), not 1 for active-high.
    out.polarityCtl = (mode.vSyncPositive ? 0u : 2u) |
                      (mode.hSyncPositive ? 0u : 1u);
    out.config = kIntfCfgActiveH | kIntfCfgActiveV;
    return true;
}

bool DpControllerTpg::write(uint32_t off, uint32_t v, DpControllerTpgResult &r) {
    ++r.writes;
    bus_.write32(bus_.ctx, port_.dpP0Base + off, v);
    return true;
}

bool DpControllerTpg::writeReadback(uint32_t off, uint32_t v, uint32_t mask,
                                    DpControllerTpgResult &r) {
    r.writes++;
    bus_.write32(bus_.ctx, port_.dpP0Base + off, v);
    const uint32_t rb = bus_.read32(bus_.ctx, port_.dpP0Base + off);
    if (rb == kMmioReadInvalid || (rb & mask) != (v & mask)) {
        r.ok = false;
        r.failedStep = r.writes;
        r.readback = rb;
        return false;
    }
    return true;
}

bool DpControllerTpg::enable(const DpDisplayMode &mode,
                             DpControllerTpgResult *result) {
    DpControllerTpgResult local;
    DpControllerTpgResult &r = result ? *result : local;
    r = DpControllerTpgResult{};
    if (mode.width == 0u || mode.height == 0u || mode.interlaced ||
        mode.hSyncWidth == 0u || mode.vSyncWidth == 0u)
        return false;
    const uint32_t hsp = (uint32_t)mode.hSyncWidth + mode.hBackPorch +
                         mode.width + mode.hFrontPorch;
    const uint32_t vsp = (uint32_t)mode.vSyncWidth + mode.vBackPorch +
                         mode.height + mode.vFrontPorch;
    if (hsp > 0xffffu || vsp > 0xffffu || hsp == 0u || vsp == 0u) return false;

    // dp_catalog_panel_tpg_enable(): DP P0 timing (not the DPU INTF variant).
    const uint64_t displayVStart =
        (uint64_t)(mode.vSyncWidth + mode.vBackPorch) * hsp +
        mode.hBackPorch + mode.hSyncWidth;
    const uint64_t displayVEndRaw = (uint64_t)(vsp - mode.vFrontPorch) * hsp - 1ull;
    if (displayVEndRaw < mode.hFrontPorch) return false;
    const uint64_t displayVEnd = displayVEndRaw - mode.hFrontPorch;
    const uint32_t hsyncStartX = mode.hBackPorch + mode.hSyncWidth;
    const uint32_t hsyncEndX = (uint32_t)(hsp - mode.hFrontPorch - 1u);
    if (displayVStart > 0xffffffffull || displayVEnd > 0xffffffffull) return false;

    const uint32_t hsyncCtl = (hsp << 16) | mode.hSyncWidth;
    const uint32_t vsyncPeriod = hsp * vsp;
    const uint32_t vsyncPulse = hsp * mode.vSyncWidth;
    const uint32_t displayHctl = (hsyncEndX << 16) | hsyncStartX;

    // Make re-entry deterministic: stop any previous TPG before reprogramming.
    write(kDpP0TimingEngineEn, 0u, r);
    write(kDpP0BistEnable, 0u, r);
    write(kDpP0TpgMainControl, 0u, r);

    write(kDpP0IntfConfig, 0u, r);
    write(kDpP0IntfHsyncCtl, hsyncCtl, r);
    write(kDpP0IntfVsyncPeriodF0, vsyncPeriod, r);
    write(kDpP0IntfVsyncPulseWidthF0, vsyncPulse, r);
    write(kDpP0IntfVsyncPeriodF1, 0u, r);
    write(kDpP0IntfVsyncPulseWidthF1, 0u, r);
    write(kDpP0DisplayHctl, displayHctl, r);
    write(kDpP0ActiveHctl, 0u, r);
    write(kDpP0DisplayVStartF0, (uint32_t)displayVStart, r);
    write(kDpP0DisplayVEndF0, (uint32_t)displayVEnd, r);
    write(kDpP0DisplayVStartF1, 0u, r);
    write(kDpP0DisplayVEndF1, 0u, r);
    write(kDpP0ActiveVStartF0, 0u, r);
    write(kDpP0ActiveVEndF0, 0u, r);
    write(kDpP0ActiveVStartF1, 0u, r);
    write(kDpP0ActiveVEndF1, 0u, r);
    write(kDpP0PolarityCtl, 0u, r);

    // TPG checkerboard, 8-bit RGB; BIST + timing engine last, as Linux does.
    write(kDpP0TpgMainControl, kDpP0TpgCheckerRect, r);
    write(kDpP0TpgVideoConfig, kDpP0TpgVideo8BitRgb, r);
    if (!writeReadback(kDpP0TpgMainControl, kDpP0TpgCheckerRect, 0x0000ff00u, r))
        return false;
    if (!writeReadback(kDpP0BistEnable, 1u, 1u, r)) return false;
    if (!writeReadback(kDpP0TimingEngineEn, 1u, 1u, r)) return false;
    r.ok = true;
    r.enabled = true;
    active_ = true;
    return true;
}

bool DpControllerTpg::disable(DpControllerTpgResult *result) {
    DpControllerTpgResult local;
    DpControllerTpgResult &r = result ? *result : local;
    r = DpControllerTpgResult{};
    write(kDpP0TpgMainControl, 0u, r);
    write(kDpP0BistEnable, 0u, r);
    bool ok = writeReadback(kDpP0TimingEngineEn, 0u, 1u, r);
    if (!ok) {
        r.ok = false;
        active_ = false;
        return false;
    }
    r.ok = true;
    r.enabled = false;
    active_ = false;
    return true;
}

} // namespace GaokunDp
