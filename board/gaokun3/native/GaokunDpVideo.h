// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpVideo.h: external DP test-pattern / timing helpers.
//
// Two independent pieces used by the staged external bring-up:
//   1. BGRA test-pattern generator (solid, vertical colour bars, grayscale,
//      checkerboard) for a DPU SSPP source buffer or software fallback.
//   2. Pure timing conversion to DPU INTF register values, plus the DP
//      controller P0 built-in test-pattern generator (checkerboard) from
//      Linux dp_catalog_panel_tpg_enable(). The P0 TPG lights an external
//      screen before DPU INTF0 scanout is wired; it never touches DSI0/1.
//
// The DSI-preserving DPU INTF0 pipeline (VIG/LM/CTL + SMMU/UBWC) lives in
// GaokunDpDpu.h and is layered on the timing conversion here.
//
// Sources:
//   drivers/gpu/drm/msm/disp/dpu1/dpu_hw_intf.c:
//     dpu_hw_intf_setup_timing_engine() (DP adjustment),
//     INTF_CFG_ACTIVE_H_EN/V_EN, INTF_POLARITY_CTL.
//   drivers/gpu/drm/msm/dp/dp_catalog.c: dp_catalog_panel_tpg_enable/disable.
//   drivers/gpu/drm/msm/dp/dp_reg.h: MMSS_DP_INTF_* / MMSS_DP_TPG_* offsets.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "GaokunDpAux.h"
#include "GaokunDpDisplay.h"
#include "GaokunDpPort.h"

namespace GaokunDp {

enum class DpTestPattern : uint32_t {
    SolidWhite = 0,
    SolidRed = 1,
    SolidGreen = 2,
    SolidBlue = 3,
    SolidBlack = 4,
    ColorBars8 = 5,
    GrayscaleRamp = 6,
    Checkerboard = 7,
};

inline const char *dpTestPatternName(DpTestPattern p) {
    switch (p) {
        case DpTestPattern::SolidWhite: return "solid-white";
        case DpTestPattern::SolidRed: return "solid-red";
        case DpTestPattern::SolidGreen: return "solid-green";
        case DpTestPattern::SolidBlue: return "solid-blue";
        case DpTestPattern::SolidBlack: return "solid-black";
        case DpTestPattern::ColorBars8: return "color-bars-8";
        case DpTestPattern::GrayscaleRamp: return "grayscale-ramp";
        case DpTestPattern::Checkerboard: return "checkerboard";
    }
    return "unknown";
}

inline uint32_t dpTestPatternCount() { return 8u; }

// Fill width x height BGRA8888 pixels (little-endian memory B,G,R,A; alpha
// 0xff). strideBytes must be >= width*4; rows beyond width*4 are untouched.
// No clipping/scaling: rejects null/implausible geometry/stride returning 0
// bytes written, else returns height*strideBytes touched row bytes? The return
// is the number of bytes written (width*4*height), or 0 on invalid input.
uint32_t dpFillTestPattern(uint8_t *dst, uint32_t width, uint32_t height,
                           uint32_t strideBytes, DpTestPattern pattern);

// ---------------------------------------------------------------------------
// DPU INTF timing registers (dpu_hw_intf_setup_timing_engine, DP branch).
// ---------------------------------------------------------------------------
struct DpDpuIntfTiming {
    bool valid = false;
    uint32_t hsyncCtl = 0;          // INTF_HSYNC_CTL
    uint32_t vsyncPeriodF0 = 0;     // INTF_VSYNC_PERIOD_F0
    uint32_t vsyncPulseWidthF0 = 0; // INTF_VSYNC_PULSE_WIDTH_F0
    uint32_t displayVStartF0 = 0;   // INTF_DISPLAY_V_START_F0
    uint32_t displayVEndF0 = 0;     // INTF_DISPLAY_V_END_F0
    uint32_t activeVStartF0 = 0;    // INTF_ACTIVE_V_START_F0
    uint32_t activeVEndF0 = 0;      // INTF_ACTIVE_V_END_F0
    uint32_t displayHctl = 0;       // INTF_DISPLAY_HCTL
    uint32_t activeHctl = 0;        // INTF_ACTIVE_HCTL
    uint32_t polarityCtl = 0;       // INTF_POLARITY_CTL
    uint32_t config = 0;            // INTF_CONFIG (ACTIVE_H/V_EN for DP)
    uint32_t hsyncPeriod = 0;
    uint32_t vsyncPeriod = 0;
};

bool dpComputeDpuIntfTiming(const DpDisplayMode &mode, DpDpuIntfTiming &out);

// DPU INTF register offsets (relative to INTF base) used by the timing plan.
constexpr uint32_t kIntfTimingEngineEn = 0x000u;
constexpr uint32_t kIntfConfig = 0x004u;
constexpr uint32_t kIntfHsyncCtl = 0x008u;
constexpr uint32_t kIntfVsyncPeriodF0 = 0x00cu;
constexpr uint32_t kIntfVsyncPeriodF1 = 0x010u;
constexpr uint32_t kIntfVsyncPulseWidthF0 = 0x014u;
constexpr uint32_t kIntfVsyncPulseWidthF1 = 0x018u;
constexpr uint32_t kIntfDisplayVStartF0 = 0x01cu;
constexpr uint32_t kIntfDisplayVStartF1 = 0x020u;
constexpr uint32_t kIntfDisplayVEndF0 = 0x024u;
constexpr uint32_t kIntfDisplayVEndF1 = 0x028u;
constexpr uint32_t kIntfActiveVStartF0 = 0x02cu;
constexpr uint32_t kIntfActiveVStartF1 = 0x030u;
constexpr uint32_t kIntfActiveVEndF0 = 0x034u;
constexpr uint32_t kIntfActiveVEndF1 = 0x038u;
constexpr uint32_t kIntfDisplayHctl = 0x03cu;
constexpr uint32_t kIntfActiveHctl = 0x040u;
constexpr uint32_t kIntfBorderColor = 0x044u;
constexpr uint32_t kIntfUnderflowColor = 0x048u;
constexpr uint32_t kIntfHsyncSkew = 0x04cu;
constexpr uint32_t kIntfPolarityCtl = 0x050u;
constexpr uint32_t kIntfPanelFormat = 0x090u;
constexpr uint32_t kIntfFrameLineCountEn = 0x0a8u;
constexpr uint32_t kIntfStatus = 0x26cu;
constexpr uint32_t kIntfCfgActiveH = 1u << 29;
constexpr uint32_t kIntfCfgActiveV = 1u << 30;

// ---------------------------------------------------------------------------
// DP controller P0 built-in test-pattern generator (checkerboard).
// Linux dp_catalog_panel_tpg_enable() writes DP_INTF timing in the DP P0
// window, TPG_MAIN_CONTROL=0x100, TPG_VIDEO_CONFIG=0x5 (8bpc RGB),
// BIST_ENABLE=1, TIMING_ENGINE_EN=1. This is the quickest way to prove link +
// stream clocks + sink lock without programming any DPU pipe; it does not use
// DPU INTF0 and cannot interfere with the internal DSI scanout.
// ---------------------------------------------------------------------------
constexpr uint32_t kDpP0BistEnable = 0x000u;
constexpr uint32_t kDpP0TimingEngineEn = 0x010u;
constexpr uint32_t kDpP0IntfConfig = 0x014u;
constexpr uint32_t kDpP0IntfHsyncCtl = 0x018u;
constexpr uint32_t kDpP0IntfVsyncPeriodF0 = 0x01cu;
constexpr uint32_t kDpP0IntfVsyncPeriodF1 = 0x020u;
constexpr uint32_t kDpP0IntfVsyncPulseWidthF0 = 0x024u;
constexpr uint32_t kDpP0IntfVsyncPulseWidthF1 = 0x028u;
constexpr uint32_t kDpP0DisplayVStartF0 = 0x02cu;
constexpr uint32_t kDpP0DisplayVStartF1 = 0x030u;
constexpr uint32_t kDpP0DisplayVEndF0 = 0x034u;
constexpr uint32_t kDpP0DisplayVEndF1 = 0x038u;
constexpr uint32_t kDpP0ActiveVStartF0 = 0x03cu;
constexpr uint32_t kDpP0ActiveVStartF1 = 0x040u;
constexpr uint32_t kDpP0ActiveVEndF0 = 0x044u;
constexpr uint32_t kDpP0ActiveVEndF1 = 0x048u;
constexpr uint32_t kDpP0DisplayHctl = 0x04cu;
constexpr uint32_t kDpP0ActiveHctl = 0x050u;
constexpr uint32_t kDpP0PolarityCtl = 0x058u;
constexpr uint32_t kDpP0TpgMainControl = 0x060u;
constexpr uint32_t kDpP0TpgVideoConfig = 0x064u;
constexpr uint32_t kDpP0TpgCheckerRect = 0x00000100u;
constexpr uint32_t kDpP0TpgVideo8BitRgb = 0x00000005u;

struct DpControllerTpgResult {
    bool ok = false;
    bool enabled = false;
    uint32_t writes = 0;
    uint32_t failedStep = 0; // 0 none, else write/readback sequence index
    uint32_t readback = 0;
};

class DpControllerTpg {
public:
    DpControllerTpg(const MmioBus &bus, const DpPortMap &port)
        : bus_(bus), port_(port) {}

    // Programs DP P0 timing + TPG + BIST + timing engine. Caller must already
    // have DP link/mainlink clocks running for this mode and a valid link.
    // Rejects interlaced/implausible modes and invalid bus.
    bool enable(const DpDisplayMode &mode, DpControllerTpgResult *result = nullptr);

    // Stops TPG/BIST/timing engine (safe to call when never enabled).
    bool disable(DpControllerTpgResult *result = nullptr);

    bool active() const { return active_; }

private:
    bool write(uint32_t off, uint32_t v, DpControllerTpgResult &r);
    bool writeReadback(uint32_t off, uint32_t v, uint32_t mask,
                       DpControllerTpgResult &r);

    MmioBus bus_{};
    const DpPortMap &port_;
    bool active_ = false;
};

} // namespace GaokunDp
