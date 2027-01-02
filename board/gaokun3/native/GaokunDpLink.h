// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpLink.h: DP 1.4 8b/10b clock-recovery + channel-equalization state
// machine for the gaokun3 DP0 (and, with a different HgAp/PHY, DP1) path.
//
// This is a platform-independent DPCD/AUX trainer. The hardware-specific
// pieces (QMP DP SERDES/PLL/TX configuration, DP controller link clocks and
// pattern state, MSA/stream programming) are supplied through DpLinkPhyOps so
// the exact same state machine can be host-tested against a mock sink and
// driven by the native kernel glue. See M2-README.md and
// artifacts/ego128/dp/research/link-training.md for the SC8280XP source map.
//
// Algorithm/citations (mainline v6.12 unless noted):
//   drivers/gpu/drm/msm/dp/dp_ctrl.c:
//     dp_ctrl_link_train(), dp_ctrl_link_train_1(), dp_ctrl_link_train_2(),
//     dp_ctrl_link_rate_down_shift(), dp_ctrl_link_lane_down_shift(),
//     dp_ctrl_update_vx_px(), dp_ctrl_train_pattern_set(),
//     dp_ctrl_on_link()
//   drivers/gpu/drm/msm/dp/dp_link.c: dp_link_adjust_levels()
//   drivers/gpu/drm/display/drm_dp_helper.c:
//     drm_dp_clock_recovery_ok(), drm_dp_channel_eq_ok(),
//     drm_dp_get_adjust_request_*, link-train delays
//   include/drm/display/drm_dp.h: DPCD register/bit values
//
// Scope: HBR3/HBR2/HBR/RBR (8b/10b) only, DPCD rev 1.x, no MST, no LTTPR,
// no 128b/132b/UHBR, no DSC. DPCD writes go through DpAux::nativeWrite().
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "GaokunDpAux.h"

namespace GaokunDp {

// DPCD addresses used by link training (drm_dp.h).
constexpr uint32_t kDpcdMaxDownspread        = 0x0003u;
constexpr uint32_t kDpcdLinkBwSet            = 0x0100u;
constexpr uint32_t kDpcdLaneCountSet         = 0x0101u;
constexpr uint32_t kDpcdTrainingPatternSet   = 0x0102u;
constexpr uint32_t kDpcdTrainingLane0Set     = 0x0103u;
constexpr uint32_t kDpcdDownspreadCtrl       = 0x0107u;
constexpr uint32_t kDpcdMainLinkCodingSet    = 0x0108u;
constexpr uint32_t kDpcdEdpConfigSet         = 0x010au;
constexpr uint32_t kDpcdLane0_1Status        = 0x0202u;
constexpr uint32_t kDpcdLaneAlignStatus      = 0x0204u;
constexpr uint32_t kDpcdAdjustRequestLane0_1 = 0x0206u;
constexpr uint32_t kDpcdAdjustRequestLane2_3 = 0x0207u;
constexpr uint32_t kDpLinkStatusSize         = 6u;

// DPCD link/training bit values (drm_dp.h:561-628, 770-810).
constexpr uint8_t kDpLinkBwRbr  = 0x06u; // 1.62 Gbps
constexpr uint8_t kDpLinkBwHbr  = 0x0au; // 2.70 Gbps
constexpr uint8_t kDpLinkBwHbr2 = 0x14u; // 5.40 Gbps
constexpr uint8_t kDpLinkBwHbr3 = 0x1eu; // 8.10 Gbps
constexpr uint8_t kDpLaneCountEnhancedFrame = 1u << 7;
constexpr uint8_t kDpTrainingPatternDisable = 0x00u;
constexpr uint8_t kDpTrainingPattern1       = 0x01u;
constexpr uint8_t kDpTrainingPattern2       = 0x02u;
constexpr uint8_t kDpTrainingPattern3       = 0x03u;
constexpr uint8_t kDpTrainingPattern4       = 0x07u;
constexpr uint8_t kDpLinkScramblingDisable  = 1u << 5;
constexpr uint8_t kDpTrainVoltageSwingMask  = 0x03u;
constexpr uint8_t kDpTrainPreEmphasisMask   = 0x03u;
constexpr uint8_t kDpTrainPreEmphasisShift  = 3u;
constexpr uint8_t kDpTrainMaxSwingReached   = 1u << 2;
constexpr uint8_t kDpTrainMaxPreEmphReached = 1u << 5;
constexpr uint8_t kDpSpreadAmp0_5           = 1u << 4;
constexpr uint8_t kDpSetAnsi8b10b           = 1u << 0;
constexpr uint8_t kDpLaneCrDone             = 1u << 0;
constexpr uint8_t kDpLaneChannelEqDone      = 1u << 1;
constexpr uint8_t kDpLaneSymbolLocked       = 1u << 2;
constexpr uint8_t kDpChannelEqBits =
    kDpLaneCrDone | kDpLaneChannelEqDone | kDpLaneSymbolLocked;
constexpr uint8_t kDpInterlaneAlignDone     = 1u << 0;
constexpr uint8_t kDpTrainLevelMax          = 3u;

// Link rates in kbps, matching DpDpcdInfo.maxLinkRateKbps (the M1 parser's
// 8.1 Gbps field is 8,100,000 kbps, not the MSM driver's kHz unit 810000).
constexpr uint32_t kDpRateRbrKbps  = 1620000u;
constexpr uint32_t kDpRateHbrKbps  = 2700000u;
constexpr uint32_t kDpRateHbr2Kbps = 5400000u;
constexpr uint32_t kDpRateHbr3Kbps = 8100000u;

enum class DpLinkError : int32_t {
    Ok = 0,
    InvalidCaps = 1,
    InvalidConfig = 2,
    ConfigureLinkFailed = 3,
    LinkConfigWriteFailed = 4,
    TrainingPatternFailed = 5,
    LaneSetWriteFailed = 6,
    LinkStatusReadFailed = 7,
    ClockRecoveryFailed = 8,
    ChannelEqualizationFailed = 9,
};

inline const char *dpLinkErrorName(DpLinkError e) {
    switch (e) {
        case DpLinkError::Ok: return "ok";
        case DpLinkError::InvalidCaps: return "invalid_caps";
        case DpLinkError::InvalidConfig: return "invalid_config";
        case DpLinkError::ConfigureLinkFailed: return "configure_link_failed";
        case DpLinkError::LinkConfigWriteFailed: return "link_config_write_failed";
        case DpLinkError::TrainingPatternFailed: return "training_pattern_failed";
        case DpLinkError::LaneSetWriteFailed: return "lane_set_write_failed";
        case DpLinkError::LinkStatusReadFailed: return "link_status_read_failed";
        case DpLinkError::ClockRecoveryFailed: return "clock_recovery_failed";
        case DpLinkError::ChannelEqualizationFailed: return "channel_equalization_failed";
    }
    return "unknown";
}

// Hardware adapters. Every callback is optional except configureLink:
//   configureLink   - QMP DP PHY SERDES/PLL/TX + DP controller link clocks for
//                     this rate/lanes; called before every attempt and on
//                     fallback (Linux dp_ctrl_reinitialize_mainlink()).
//   setPattern      - controller-side training pattern (0=off, 1=TPS1, 2/3/4);
//                     Linux dp_catalog_ctrl_set_pattern_state_bit()/state_ctrl.
//   setSwing        - update lane TX voltage swing/pre-emphasis (0..3) in QMP
//                     TX registers; Linux phy_configure(dp_opts.set_voltages=1).
//   resetLink       - optional cleanup after a failed training run.
struct DpLinkPhyOps {
    void *ctx = nullptr;
    bool (*configureLink)(void *ctx, uint32_t rateKbps, uint8_t lanes,
                          bool enhancedFraming, bool ssc) = nullptr;
    bool (*setPattern)(void *ctx, uint8_t pattern) = nullptr; // 0,1,2,3,4
    bool (*setSwing)(void *ctx, uint8_t voltageLevel, uint8_t preEmphasisLevel) = nullptr;
    void (*resetLink)(void *ctx) = nullptr;
};

struct DpLinkConfig {
    // 0 selects the sink maximum from DpDpcdInfo. Otherwise capped by caps.
    uint32_t desiredRateKbps = 0;
    uint8_t desiredLanes = 0;
    bool allowTps4 = true;
    bool allowTps3 = true;
    // Linux leaves the training pattern on until on_stream(); default here is
    // to clear it at the end of a successful standalone probe/training call.
    // Real stream bring-up MUST set this false and clear in on_stream.
    bool clearPatternOnSuccess = true;
    // Host tests use 1 us delays; real callers keep false (DP spec min delays).
    bool shortTrainingDelays = false;
    bool singleAttempt = false;
};

struct DpLinkResult {
    DpLinkError error = DpLinkError::InvalidCaps;
    uint32_t trainedRateKbps = 0;
    uint8_t trainedLanes = 0;
    uint8_t voltageLevel = 0;
    uint8_t preEmphasisLevel = 0;
    uint8_t trainingPattern = 0; // 2, 3, or 4 on success
    bool enhancedFraming = false;
    bool ssc = false;
    bool patternCleared = false;
    uint8_t finalLinkStatus[kDpLinkStatusSize] = {};
    uint32_t attempts = 0;       // full configure+CR+EQ attempts
    uint32_t crAttempts = 0;     // clock-recovery status polls
    uint32_t eqAttempts = 0;     // channel-equalization status polls
    uint32_t fallbacks = 0;      // rate or lane downshifts
    uint32_t configureCount = 0; // hardware configureLink callbacks
    uint32_t patternCtrlFailures = 0, patternAuxFailures = 0;
    int32_t patternAuxError = 0;
    uint32_t patternRetries = 0; // transient controller/DPCD TPS arm retries
    uint32_t lastRateKbps = 0;
    uint8_t lastLanes = 0;
};

// Pure DPCD helpers (also exercised by the host tests).
inline bool dpLinkRateSupported(uint32_t rateKbps) {
    return rateKbps == kDpRateRbrKbps || rateKbps == kDpRateHbrKbps ||
           rateKbps == kDpRateHbr2Kbps || rateKbps == kDpRateHbr3Kbps;
}
inline uint8_t dpLinkRateToBwCode(uint32_t rateKbps) {
    switch (rateKbps) {
        case kDpRateRbrKbps: return kDpLinkBwRbr;
        case kDpRateHbrKbps: return kDpLinkBwHbr;
        case kDpRateHbr2Kbps: return kDpLinkBwHbr2;
        case kDpRateHbr3Kbps: return kDpLinkBwHbr3;
        default: return 0u;
    }
}
inline uint32_t dpLinkBwCodeToRate(uint8_t code) {
    switch (code) {
        case kDpLinkBwRbr: return kDpRateRbrKbps;
        case kDpLinkBwHbr: return kDpRateHbrKbps;
        case kDpLinkBwHbr2: return kDpRateHbr2Kbps;
        case kDpLinkBwHbr3: return kDpRateHbr3Kbps;
        default: return 0u;
    }
}
inline uint32_t dpLinkNextLowerRate(uint32_t rateKbps) {
    switch (rateKbps) {
        case kDpRateHbr3Kbps: return kDpRateHbr2Kbps;
        case kDpRateHbr2Kbps: return kDpRateHbrKbps;
        case kDpRateHbrKbps: return kDpRateRbrKbps;
        default: return 0u;
    }
}

// laneStatus = one nibble from 0x202..0x203: lane0 low nibble, lane1 high...
inline uint8_t dpLinkLaneStatus(const uint8_t status[6], uint8_t lane) {
    if (lane >= 4u) return 0u;
    const uint8_t byte = status[lane >> 1];
    return (uint8_t)((lane & 1u) ? (byte >> 4) : (byte & 0x0fu));
}

inline bool dpLinkClockRecoveryOk(const uint8_t status[6], uint8_t lanes) {
    if (lanes == 0u || lanes > 4u) return false;
    for (uint8_t lane = 0; lane < lanes; ++lane)
        if ((dpLinkLaneStatus(status, lane) & kDpLaneCrDone) == 0u) return false;
    return true;
}

// Linux drm_dp_channel_eq_ok(): interlane align done plus CR + EQ + symbol lock
// for every active lane.
inline bool dpLinkChannelEqOk(const uint8_t status[6], uint8_t lanes) {
    if (lanes == 0u || lanes > 4u) return false;
    if ((status[2] & kDpInterlaneAlignDone) == 0u) return false;
    for (uint8_t lane = 0; lane < lanes; ++lane)
        if ((dpLinkLaneStatus(status, lane) & kDpChannelEqBits) != kDpChannelEqBits)
            return false;
    return true;
}

// Linux dp_link_adjust_levels(): take the maximum request across active lanes,
// clamp each level to 0..3, then clamp pre-emphasis to (3 - voltage).
inline void dpLinkAdjustLevels(const uint8_t status[6], uint8_t lanes,
                               uint8_t &voltageLevel, uint8_t &preEmphasisLevel) {
    uint8_t vmax = 0, pmax = 0;
    if (lanes > 4u) lanes = 4u;
    for (uint8_t lane = 0; lane < lanes; ++lane) {
        const uint8_t req = status[4u + (lane >> 1)];
        const uint32_t shift = (lane & 1u) ? 4u : 0u;
        const uint8_t nib = (uint8_t)((req >> shift) & 0x0fu);
        const uint8_t v = (uint8_t)(nib & 0x03u);
        const uint8_t p = (uint8_t)((nib >> 2) & 0x03u);
        if (v > vmax) vmax = v;
        if (p > pmax) pmax = p;
    }
    if (vmax > kDpTrainLevelMax) vmax = kDpTrainLevelMax;
    if (pmax > kDpTrainLevelMax) pmax = kDpTrainLevelMax;
    const uint8_t allowedP = (uint8_t)(kDpTrainLevelMax - vmax);
    if (pmax > allowedP) pmax = allowedP;
    voltageLevel = vmax;
    preEmphasisLevel = pmax;
}

// Linux dp_catalog_ctrl_link_* / drm_dp_link_configure values.
inline uint8_t dpLinkLaneCountSetValue(uint8_t lanes, bool enhancedFraming) {
    uint8_t v = (uint8_t)(lanes & 0x0fu);
    if (enhancedFraming) v |= kDpLaneCountEnhancedFrame;
    return v;
}

class DpLinkTrainer {
public:
    DpLinkTrainer(DpAux &aux, const DpLinkPhyOps &ops,
                  const DpLinkConfig &config = DpLinkConfig{})
        : aux_(aux), ops_(ops), cfg_(config) {}

    // Full training with rate/lane fallback. `caps` is the parsed DPCD
    // 0x000..0x00f from M1 (DpDpcdInfo). On failure, out->error says whether
    // CR or EQ exhausted all fallbacks; out->lastRate/lastLanes record the
    // last configuration attempted.
    DpLinkError run(const DpDpcdInfo &caps, DpLinkResult &out);

    // Stop the controller/sink training pattern (idempotent).
    DpLinkError clearTrainingPattern(DpLinkResult *out = nullptr);

private:
    DpAux &aux_;
    DpLinkPhyOps ops_;
    DpLinkConfig cfg_;

    DpLinkError writePattern(uint8_t pattern, DpLinkResult &out);
    DpLinkError writeLinkConfig(uint32_t rateKbps, uint8_t lanes, bool enhanced,
                                bool ssc, DpLinkResult &out);
    DpLinkError writeLaneLevels(uint8_t voltage, uint8_t preEmphasis,
                                DpLinkResult &out);
    DpLinkError readLinkStatus(uint8_t status[kDpLinkStatusSize]);
    DpLinkError trainOnce(const DpDpcdInfo &caps, uint32_t rateKbps,
                          uint8_t lanes, bool enhanced, bool ssc,
                          uint8_t eqPattern, DpLinkResult &out,
                          bool &crFailed, bool &eqFailed);
    uint32_t clockRecoveryDelayUs(const DpDpcdInfo &caps) const;
    uint32_t channelEqDelayUs(const DpDpcdInfo &caps) const;
    void delayUs(uint32_t us) const;
};

} // namespace GaokunDp
