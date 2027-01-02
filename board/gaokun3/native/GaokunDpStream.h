// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpStream.h: DP0/DP1 controller stream programming (non-wide-bus).
//
// Programs what Linux msm_dp on_stream() owns, after link training:
//   PIXEL0 RCG (M/N/D, VCO_DIV parent) + PIXEL0 branch;
//   MAINLINK_CTRL peripheral flush mode; lane map;
//   CONFIGURATION_CTRL stream fields; MISC1/MISC0; P0 widebus OFF;
//   MSA timing registers; MVID/NVID; DSC DTO=0; TU/VALID_BOUNDARY;
//   STATE_CTRL=SEND_VIDEO + AHB READY_FOR_VIDEO wait.
//
// The DPU INTF0 timing/CTL/SSPP side lives in GaokunDpDpu; the DP link mainlink
// and pattern setup in GaokunDpMainlink; this class is the DP-controller stream
// half of the pipeline. First-light is strictly wide-bus OFF on both sides
// (DPU INTF_CONFIG2 bit0=0 / DP P0 INTF_CONFIG bit4=0).
//
// Caveat: MSA/MVID/NVID follow the fork formulas exactly (rational
// approximation, 1080p60 wide=0 verified against the note's M/N/D example).
// TU/VALID_BOUNDARY uses the non-DSC ratio/TU selection (32..64, minimal
// fractional error); Linux's full _dp_ctrl_calc_tu() also computes boundary
// moderation and delay_start_link, which are left zero here. That is
// TODO(verify) on hardware: if SEND_VIDEO READY succeeds but the monitor
// underruns, port the full TU calculator before changing anything else.
#pragma once
#include <stdint.h>
#include "GaokunDpAux.h"
#include "GaokunDpDisplay.h"
#include "GaokunDpMainlink.h"
#include "GaokunDpPort.h"
#include "GaokunDpVideo.h"

namespace GaokunDp {

// Stable diagnostic values for kern.gaokun_dp_switch. An already stopped
// stream performs no new poll when a failed mode change is rolled back.
enum class DpIdleResult : uint8_t {
    NotRequested = 0, Confirmed = 1, Timeout = 2, InvalidRead = 3
};

enum class DpStreamError : int32_t {
    Ok = 0,
    BadMode = 1,
    BadRate = 2,
    ReadFailed = 3,
    PixelClockFailed = 4,
    VideoNotReady = 5,
    MainlinkNotReady = 6,
};

inline const char *dpStreamErrorName(DpStreamError e) {
    switch (e) {
        case DpStreamError::Ok: return "ok";
        case DpStreamError::BadMode: return "bad_mode";
        case DpStreamError::BadRate: return "bad_rate";
        case DpStreamError::ReadFailed: return "read_failed";
        case DpStreamError::PixelClockFailed: return "pixel_clock_failed";
        case DpStreamError::VideoNotReady: return "video_not_ready";
        case DpStreamError::MainlinkNotReady: return "mainlink_not_ready";
    }
    return "unknown";
}

struct DpStreamResult {
    DpStreamError error = DpStreamError::Ok;
    uint32_t pixelM = 0, pixelN = 0, pixelD = 0, pixelCfg = 0;
    uint32_t mvid = 0, nvid = 0;
    uint32_t tuSizeMinus1 = 0, validBoundary = 0, validBoundary2 = 0;
    uint32_t delayStartLink = 0; // upper 16 bits of DP_VALID_BOUNDARY
    uint32_t msaTotal = 0, msaSyncStart = 0, msaWidthPol = 0, msaActive = 0;
    uint32_t streamConfig = 0, misc0 = 0;
    bool pixelClockEnabled = false;
    bool videoSent = false;
    bool mainlinkReady = false;
};

// Pure helpers (host-tested).
void dpRationalBestApproximation(uint32_t numerator, uint32_t denominator,
                                 uint32_t maxNum, uint32_t maxDen,
                                 uint32_t &bestNum, uint32_t &bestDen);
bool dpPixelClockMnd(uint32_t rateKbps, uint32_t targetPixelKHz,
                     uint32_t &m, uint32_t &n, uint32_t &d);
bool dpMvidNvid(uint32_t rateKbps, uint32_t streamRateKHz,
                uint32_t &mvid, uint32_t &nvid);
// Non-DSC simple TU: returns tu_size_minus1 and valid boundary. The stream
// adds delay_start_link = filler_size + ceil(4*lclk/pclk); moderation/counts
// are still 0 (see caveat above).
bool dpSimpleTu(uint32_t rateKbps, uint8_t lanes, uint32_t pixelClockKHz,
                uint32_t hactive, uint32_t htotal, uint8_t bpp,
                uint32_t &tuMinus1, uint32_t &validBoundary);

class DpStream {
public:
    DpStream(const MmioBus &bus, const DpPortMap &port, DpCtrl &ctrl)
        : bus_(bus), port_(port), ctrl_(ctrl) {}

    // Enable DISPCC PIXEL0 clock alone (must run before any DP0 P0 0x0ae91000
    // MMIO access such as DpControllerTpg::enable, otherwise unclocked AHB
    // writes hang the bus). Idempotent if already enabled.
    bool startPixelClock(const DpDisplayMode &mode, uint32_t rateKbps,
                         DpStreamResult *out = nullptr);

    // Enable pixel clock + PROGRAM MSA/MVID/NVID/TU + SEND_VIDEO. DPU INTF0
    // must already be configured/armed (GaokunDpDpu) for real pixels, or
    // DpControllerTpg enabled for checkerboard.
    DpStreamError program(const DpDisplayMode &mode, uint32_t rateKbps,
                          uint8_t lanes, DpStreamResult *out = nullptr);

    // After program() has left SEND_VIDEO requested (or for retry).
    bool mainlinkReadyPoll();

    // PUSH_IDLE (optional, best-effort), disable PIXEL0 branch if we enabled
    // it. Does not touch link clocks/QMP.
    DpIdleResult stop();
    // DP PUSH_IDLE only. Keeps PIXEL0 running so an encoder/TPG timing engine
    // can be disabled afterward without touching unclocked P0/DPU registers;
    // call stop() after that to drop our PIXEL0 branch.
    DpIdleResult pushIdle();
    bool idleConfirmed() const { return idleResult_ == DpIdleResult::Confirmed; }

    bool pixelClockOn() const { return pixelOn_; }
    uint32_t lastStep() const { return lastStep_; }

private:
    bool enablePixelClock(const DpDisplayMode &mode, uint32_t rateKbps,
                          DpStreamResult &r);
    void disablePixelClock();
    bool rwRead(uint32_t base, uint32_t off, uint32_t &v);
    void rwWrite(uint32_t base, uint32_t off, uint32_t v);

    MmioBus bus_{};
    const DpPortMap &port_;
    DpCtrl &ctrl_;
    DpIdleResult idleResult_ = DpIdleResult::NotRequested;
    bool pixelOn_ = false;
    bool pixelWasOn_ = false;
    uint32_t pixelRateKbps_ = 0;
    uint32_t pixelClockKHz_ = 0;
    uint32_t lastStep_ = 0;
};

} // namespace GaokunDp
