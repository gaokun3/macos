// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpLink.cpp: DP 1.x 8b/10b CR/EQ link-training engine (platform-free).
//
// Mirrors the mainline v6.12 MSM DP driver:
//   dp_ctrl_on_link() -> dp_ctrl_setup_main_link() -> dp_ctrl_link_train()
//     -> dp_ctrl_link_train_1() (TPS1 clock recovery, 4 tries per level)
//     -> dp_ctrl_link_train_2() (TPS2/TPS3/TPS4 channel equalization, 6 reads)
//   with dp_ctrl_link_rate_down_shift()/dp_ctrl_link_lane_down_shift() on
//   failure. The QMP/DPU side is abstracted through DpLinkPhyOps.
//
// No floating point, no STL, no libc; all loops bounded.

#include "GaokunDpLink.h"

#ifndef GK_DP_STEP
#define GK_DP_STEP(n,s) ((void)0)
#endif
namespace GaokunDp {
namespace {

constexpr uint32_t kMaxTrainingAttempts = 8u;
constexpr uint32_t kClockRecoveryTries = 4u; // dp_ctrl_link_train_1 maximum_retries
constexpr uint32_t kChannelEqTries = 6u;     // tries <= 5 in dp_ctrl_link_train_2

uint8_t normalizeLanes(uint8_t lanes) {
    if (lanes >= 4u) return 4u;
    if (lanes >= 2u) return 2u;
    if (lanes >= 1u) return 1u;
    return 0u;
}

bool capsUsable(const DpDpcdInfo &caps) {
    if (!caps.valid) return false;
    if (!dpLinkRateSupported(caps.maxLinkRateKbps)) return false;
    const uint8_t lanes = normalizeLanes(caps.maxLaneCount);
    return lanes == caps.maxLaneCount && lanes != 0u;
}

// Linux drm_dp_clock_recovery_ok() is used by dp_ctrl_clock_recovery_any_ok()
// with a reduced lane count; name kept as in the source.
bool clockRecoveryAnyLanesOk(const uint8_t status[6], uint8_t lanes) {
    return lanes > 1u && dpLinkClockRecoveryOk(status, (uint8_t)(lanes >> 1));
}

} // namespace

uint32_t DpLinkTrainer::clockRecoveryDelayUs(const DpDpcdInfo &caps) const {
    if (cfg_.shortTrainingDelays) return 1u;
    if (caps.dpcdMajor > 1u || (caps.dpcdMajor == 1u && caps.dpcdMinor >= 4u))
        return 100u; // drm_dp_link_train_clock_recovery_delay: DPCD >= 1.4
    uint8_t rd = (uint8_t)(caps.trainingAuxReadIntervalRaw & 0x7fu);
    if (rd == 0u) return 100u;
    if (rd > 4u) rd = 4u;
    return (uint32_t)rd * 4000u;
}

uint32_t DpLinkTrainer::channelEqDelayUs(const DpDpcdInfo &caps) const {
    if (cfg_.shortTrainingDelays) return 1u;
    uint8_t rd = (uint8_t)(caps.trainingAuxReadIntervalRaw & 0x7fu);
    if (rd == 0u) return 400u;
    if (rd > 4u) rd = 4u;
    return (uint32_t)rd * 4000u;
}

void DpLinkTrainer::delayUs(uint32_t us) const {
    aux_.idleUs(us == 0u ? 1u : us);
}

DpLinkError DpLinkTrainer::readLinkStatus(uint8_t status[kDpLinkStatusSize]) {
    const DpAuxStatus rc = aux_.nativeRead(kDpcdLane0_1Status, status,
                                           kDpLinkStatusSize);
    return (rc == DpAuxStatus::Ok) ? DpLinkError::Ok
                                   : DpLinkError::LinkStatusReadFailed;
}

DpLinkError DpLinkTrainer::writePattern(uint8_t pattern, DpLinkResult &out) {
    uint8_t value = pattern;
    if (pattern != kDpTrainingPatternDisable && pattern != kDpTrainingPattern4)
        value = (uint8_t)(pattern | kDpLinkScramblingDisable);
    // The controller state-bit API uses 1/2/3/4 (not the DPCD TPS4 value 7).
    const uint8_t stateBit = (pattern == kDpTrainingPattern4) ? 4u : pattern;
    // Live R6 saw a transient TPS1 arm failure immediately after a manual
    // unplug/replug (controller READY bit/AUX NACK); one clean retry recovers
    // without touching rate/lane negotiation. Disarm the controller between
    // tries so a stale state bit cannot mask the next attempt.
    const uint32_t maxTries = (pattern == kDpTrainingPatternDisable) ? 1u : 3u;
    for (uint32_t attempt = 0; attempt < maxTries; ++attempt) {
        bool ok = true;
        if (ops_.setPattern != nullptr && !ops_.setPattern(ops_.ctx, stateBit)) {
            ++out.patternCtrlFailures;
            ok = false;
        }
        if (ok) {
            const auto status=aux_.nativeWrite(kDpcdTrainingPatternSet, &value, 1u);
            if (status!=DpAuxStatus::Ok) {
                ++out.patternAuxFailures;
                out.patternAuxError=int32_t(status);
                ok=false;
            }
        }
        if (ok) {
            out.error = DpLinkError::Ok;
            return DpLinkError::Ok;
        }
        if (ops_.setPattern != nullptr) (void)ops_.setPattern(ops_.ctx, 0u);
        if (attempt + 1u < maxTries) {
            ++out.patternRetries;
            delayUs(cfg_.shortTrainingDelays ? 1u : 500u);
        }
    }
    out.error = DpLinkError::TrainingPatternFailed;
    return out.error;
}

DpLinkError DpLinkTrainer::writeLinkConfig(uint32_t rateKbps, uint8_t lanes,
                                           bool enhanced, bool ssc,
                                           DpLinkResult &out) {
    const uint8_t bw = dpLinkRateToBwCode(rateKbps);
    if (bw == 0u) {
        out.error = DpLinkError::InvalidConfig;
        return out.error;
    }
    // drm_dp_link_configure(): bytes at DP_LINK_BW_SET / DP_LANE_COUNT_SET.
    uint8_t lc[2];
    lc[0] = bw;
    // Linux MSM dp_ctrl_on_link() always sets DP_LINK_CAP_ENHANCED_FRAMING in
    // DPCD 0x101 (bit7), while the controller CONFIGURATION_CTRL enhanced bit
    // and out.enhancedFraming are governed by the sink capability. Keeping
    // this separate matches the fork; a sink without the capability still sees
    // bit7 set, exactly as Linux drives it.
    (void)enhanced;
    lc[1] = dpLinkLaneCountSetValue(lanes, true);
    if (aux_.nativeWrite(kDpcdLinkBwSet, lc, sizeof(lc)) != DpAuxStatus::Ok) {
        out.error = DpLinkError::LinkConfigWriteFailed;
        return out.error;
    }
    // dp_ctrl_link_train(): DOWNSPREAD_CTRL then MAIN_LINK_CHANNEL_CODING_SET
    // (contiguous bytes 0x107, 0x108; DPCD_REV 1.1+ uses 8b/10b).
    uint8_t ds[2];
    ds[0] = ssc ? kDpSpreadAmp0_5 : 0u;
    ds[1] = kDpSetAnsi8b10b;
    if (aux_.nativeWrite(kDpcdDownspreadCtrl, ds, sizeof(ds)) != DpAuxStatus::Ok) {
        out.error = DpLinkError::LinkConfigWriteFailed;
        return out.error;
    }
    return DpLinkError::Ok;
}

DpLinkError DpLinkTrainer::writeLaneLevels(uint8_t voltage, uint8_t preEmphasis,
                                           DpLinkResult &out) {
    if (voltage > kDpTrainLevelMax) voltage = kDpTrainLevelMax;
    if (preEmphasis > kDpTrainLevelMax) preEmphasis = kDpTrainLevelMax;
    if (ops_.setSwing != nullptr &&
        !ops_.setSwing(ops_.ctx, voltage, preEmphasis)) {
        out.error = DpLinkError::ClockRecoveryFailed;
        return out.error;
    }
    uint8_t buf[4] = {};
    uint8_t flags = 0u;
    if (voltage >= kDpTrainLevelMax) flags |= kDpTrainMaxSwingReached;
    if (preEmphasis >= kDpTrainLevelMax) flags |= kDpTrainMaxPreEmphReached;
    const uint8_t value =
        (uint8_t)((voltage & kDpTrainVoltageSwingMask) |
                  ((preEmphasis & kDpTrainPreEmphasisMask) << kDpTrainPreEmphasisShift) |
                  flags);
    for (uint8_t i = 0; i < 4u; ++i) buf[i] = value;
    const uint8_t lanes = out.lastLanes;
    if (lanes == 0u || lanes > 4u) {
        out.error = DpLinkError::InvalidConfig;
        return out.error;
    }
    if (aux_.nativeWrite(kDpcdTrainingLane0Set, buf, lanes) != DpAuxStatus::Ok) {
        out.error = DpLinkError::LaneSetWriteFailed;
        return out.error;
    }
    out.voltageLevel = voltage;
    out.preEmphasisLevel = preEmphasis;
    return DpLinkError::Ok;
}

DpLinkError DpLinkTrainer::trainOnce(const DpDpcdInfo &caps, uint32_t rateKbps,
                                     uint8_t lanes, bool enhanced, bool ssc,
                                     uint8_t eqPattern, DpLinkResult &out,
                                     bool &crFailed, bool &eqFailed) {
    crFailed = false;
    eqFailed = false;
    out.lastRateKbps = rateKbps;
    out.lastLanes = lanes;
    out.voltageLevel = 0;
    out.preEmphasisLevel = 0;

    GK_DP_STEP(623, "dpcd-write");
    DpLinkError err = writeLinkConfig(rateKbps, lanes, enhanced, ssc, out);
    if (err != DpLinkError::Ok) return err;
    // drm_dp_alternate_scrambler_reset_cap(): DPCD 0x00d bit0; enable via
    // DP_EDP_CONFIGURATION_SET 0x10a bit0 before clock recovery (fork dp_ctrl
    // link_train lines 1728-1732).
    if ((caps.edpConfigCap & 0x01u) != 0u) {
        const uint8_t en = 0x01u;
        if (aux_.nativeWrite(kDpcdEdpConfigSet, &en, 1u) != DpAuxStatus::Ok) {
            out.error = DpLinkError::LinkConfigWriteFailed;
            return out.error;
        }
    }

    // ---------------- Clock recovery (TPS1) ----------------
    // dp_catalog_ctrl_state_ctrl(0); set_pattern_state_bit(1); TPS1+scramble off.
    // writePattern() arms both the controller state bit and DPCD 0x102.
    GK_DP_STEP(624, "tps1");
    err = writePattern(kDpTrainingPattern1, out);
    if (err != DpLinkError::Ok) return err;

    uint8_t voltage = 0u, preEmphasis = 0u;
    err = writeLaneLevels(voltage, preEmphasis, out);
    if (err != DpLinkError::Ok) return err;

    bool crOk = false;
    uint8_t oldV = voltage;
    for (uint32_t tries = 0, total = 0; tries < kClockRecoveryTries && total < 4u*kClockRecoveryTries; ++tries, ++total) {
        GK_DP_STEP(625, "cr-status");
        ++out.crAttempts;
        delayUs(clockRecoveryDelayUs(caps));
        err = readLinkStatus(out.finalLinkStatus);
        if (err != DpLinkError::Ok) return err;
        if (dpLinkClockRecoveryOk(out.finalLinkStatus, lanes)) {
            crOk = true;
            break;
        }
        // dp_ctrl_link_train_1(): if the requested voltage swing has reached
        // the maximum, do not spin; try another configuration.
        if (voltage >= kDpTrainLevelMax) {
            crFailed = true;
            out.error = DpLinkError::ClockRecoveryFailed;
            return out.error;
        }
        if (oldV != voltage) {
            tries = 0u; // Linux resets the retry counter whenever v_level moves
            oldV = voltage;
        }
        dpLinkAdjustLevels(out.finalLinkStatus, lanes, voltage, preEmphasis);
        err = writeLaneLevels(voltage, preEmphasis, out);
        if (err != DpLinkError::Ok) return err;
    }
    if (!crOk) {
        crFailed = true;
        out.error = DpLinkError::ClockRecoveryFailed;
        return out.error;
    }

    // ---------------- Channel equalization (TPS2/TPS3/TPS4) ----------------
    // dp_ctrl_link_train_2(): re-arm the controller/sink pattern; TPS4 keeps
    // scrambling enabled, TPS2/TPS3 set DP_LINK_SCRAMBLING_DISABLE (writePattern).
    GK_DP_STEP(626, "eq-pattern");
    err = writePattern(eqPattern, out);
    if (err != DpLinkError::Ok) return err;
    for (uint32_t tries = 0; tries < kChannelEqTries; ++tries) {
        GK_DP_STEP(627, "eq-status");
        ++out.eqAttempts;
        delayUs(channelEqDelayUs(caps));
        err = readLinkStatus(out.finalLinkStatus);
        if (err != DpLinkError::Ok) return err;
        if (dpLinkChannelEqOk(out.finalLinkStatus, lanes)) {
            out.trainingPattern = eqPattern;
            return DpLinkError::Ok;
        }
        dpLinkAdjustLevels(out.finalLinkStatus, lanes, voltage, preEmphasis);
        err = writeLaneLevels(voltage, preEmphasis, out);
        if (err != DpLinkError::Ok) return err;
    }
    eqFailed = true;
    out.error = DpLinkError::ChannelEqualizationFailed;
    return out.error;
}

DpLinkError DpLinkTrainer::run(const DpDpcdInfo &caps, DpLinkResult &out) {
    out = DpLinkResult{};
    if (!capsUsable(caps)) {
        out.error = DpLinkError::InvalidCaps;
        return out.error;
    }
    uint32_t rate = (cfg_.desiredRateKbps == 0u) ? caps.maxLinkRateKbps
                                                 : cfg_.desiredRateKbps;
    if (!dpLinkRateSupported(rate)) {
        out.error = DpLinkError::InvalidConfig;
        return out.error;
    }
    if (rate > caps.maxLinkRateKbps) rate = caps.maxLinkRateKbps;

    const uint8_t capLanes = normalizeLanes(caps.maxLaneCount);
    uint8_t lanes = (cfg_.desiredLanes == 0u) ? capLanes
                                              : normalizeLanes(cfg_.desiredLanes);
    if (lanes == 0u) {
        out.error = DpLinkError::InvalidConfig;
        return out.error;
    }
    if (lanes > capLanes) lanes = capLanes;

    // Linux MSM sets enhanced framing and SSC from the sink's MAX_LANE_COUNT
    // and MAX_DOWNSPREAD capability bits (dp_ctrl_link_train()).
    const bool enhanced = caps.enhancedFramingCap;
    const bool ssc = caps.downspread05;
    uint8_t eqPattern = kDpTrainingPattern2;
    if (cfg_.allowTps4 && caps.tps4Supported) eqPattern = kDpTrainingPattern4;
    else if (cfg_.allowTps3 && caps.tps3Supported) eqPattern = kDpTrainingPattern3;

    // dp_ctrl_link_lane_down_shift() resets the rate to the panel/link's
    // initially selected rate when dropping lanes.
    const uint32_t panelRate = rate;
    DpLinkError lastError = DpLinkError::ClockRecoveryFailed;
    for (uint32_t attempt = 0; attempt < kMaxTrainingAttempts; ++attempt) {
        ++out.attempts;
        if (ops_.configureLink == nullptr) {
            out.error = DpLinkError::ConfigureLinkFailed;
            return out.error;
        }
        GK_DP_STEP(600, "configure");
        ++out.configureCount;
        if (!ops_.configureLink(ops_.ctx, rate, lanes, enhanced, ssc)) {
            out.error = DpLinkError::ConfigureLinkFailed;
            return out.error;
        }
        bool crFailed = false, eqFailed = false;
        DpLinkError err = trainOnce(caps, rate, lanes, enhanced, ssc, eqPattern,
                                    out, crFailed, eqFailed);
        if (err == DpLinkError::Ok) {
            out.error = DpLinkError::Ok;
            out.trainedRateKbps = rate;
            out.trainedLanes = lanes;
            out.enhancedFraming = enhanced;
            out.ssc = ssc;
            out.trainingPattern = eqPattern;
            if (cfg_.clearPatternOnSuccess) {
                GK_DP_STEP(628, "clear-pattern");
                const DpLinkError ce = clearTrainingPattern(&out);
                if (ce != DpLinkError::Ok) {
                    out.error = ce;
                    if (ops_.resetLink) ops_.resetLink(ops_.ctx);
                    return ce;
                }
            }
            return DpLinkError::Ok;
        }
        lastError = err;
        if (err != DpLinkError::ClockRecoveryFailed &&
            err != DpLinkError::ChannelEqualizationFailed) {
            out.error = err;
            (void)clearTrainingPattern(nullptr);
            if (ops_.resetLink != nullptr) ops_.resetLink(ops_.ctx);
            return err;
        }

        // Best-effort pattern shutdown before changing the link configuration.
        (void)clearTrainingPattern(nullptr);

        if (cfg_.singleAttempt) {
            if (ops_.resetLink) ops_.resetLink(ops_.ctx);
            out.error = err;
            return err;
        }
        if (crFailed) {
            // dp_ctrl_on_link(): first downshift the rate; at RBR only, if
            // the reduced lane set shows clock recovery, reduce lanes and
            // restore the initial rate.
            const uint32_t next = dpLinkNextLowerRate(rate);
            if (next != 0u) {
                rate = next;
                ++out.fallbacks;
                continue;
            }
            if (lanes > 1u &&
                clockRecoveryAnyLanesOk(out.finalLinkStatus, lanes)) {
                lanes = (uint8_t)(lanes >> 1);
                rate = panelRate;
                ++out.fallbacks;
                continue;
            }
            out.error = DpLinkError::ClockRecoveryFailed;
            if (ops_.resetLink != nullptr) ops_.resetLink(ops_.ctx);
            return out.error;
        }
        if (eqFailed) {
            // dp_ctrl_on_link(): if CR was not OK, drop rate; otherwise drop
            // lanes (and restore the initial rate).
            if (!dpLinkClockRecoveryOk(out.finalLinkStatus, lanes)) {
                const uint32_t next = dpLinkNextLowerRate(rate);
                if (next != 0u) {
                    rate = next;
                    ++out.fallbacks;
                    continue;
                }
                out.error = DpLinkError::ChannelEqualizationFailed;
                if (ops_.resetLink != nullptr) ops_.resetLink(ops_.ctx);
                return out.error;
            }
            if (lanes > 1u) {
                lanes = (uint8_t)(lanes >> 1);
                rate = panelRate;
                ++out.fallbacks;
                continue;
            }
            out.error = DpLinkError::ChannelEqualizationFailed;
            if (ops_.resetLink != nullptr) ops_.resetLink(ops_.ctx);
            return out.error;
        }
        out.error = lastError;
        return lastError;
    }
    out.error = lastError;
    if (ops_.resetLink != nullptr) ops_.resetLink(ops_.ctx);
    return lastError;
}

DpLinkError DpLinkTrainer::clearTrainingPattern(DpLinkResult *out) {
    const uint8_t zero = kDpTrainingPatternDisable;
    DpAuxStatus rc = aux_.nativeWrite(kDpcdTrainingPatternSet, &zero, 1u);
    if (ops_.setPattern != nullptr && !ops_.setPattern(ops_.ctx, 0u))
        rc = DpAuxStatus::BusError;
    if (out != nullptr) {
        out->patternCleared = (rc == DpAuxStatus::Ok);
        if (rc != DpAuxStatus::Ok) out->error = DpLinkError::TrainingPatternFailed;
    }
    return (rc == DpAuxStatus::Ok) ? DpLinkError::Ok
                                   : DpLinkError::TrainingPatternFailed;
}

} // namespace GaokunDp
