// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++17 host-testable Huawei MateBook E Go (gaokun3) EC charge threshold
// (0x02/0xE3 SBCM write & 0x02/0xE4 GBCM read) validator, readback verifier,
// and fail-safe state machine.
// Protocol verified against mainline Linux & real Huawei EC fw=0x303 (Batches 17, 23 & 34):
//   - drivers/power/supply/huawei-gaokun-battery.c:361-403 (charge_control_*_threshold
//     uses ONLY 0xE3/0xE4 RMW preserving delay=e4[1], mode=1 NO_DELAY_MODE, 0<start<end<=100;
//     factory full-charge tuple is {0x01, 0x48, 0x5F, 0x64} = 95..100%).
//   - 0xE5/0xE6 (SBAC/GBAC adaptive charge) is orthogonal and NEVER touched here.
//   - Disable semantics: omitting `gk-smart-chg` or passing `gk-smart-chg=0` ONLY disables
//     driver access to 0xE3/0xE4 (leaving whatever threshold is currently stored in EC RAM
//     untouched). To restore full charging after applying a <100% limit, apply
//     `gk-smart-chg=100` (or call `gaokun_ec_set_charge_limit(100)`) and confirm
//     `rc=0 lim=0 range=95..100` before disabling or omitting `gk-smart-chg`.
// Strictly integer-only (-mgeneral-regs-only safe for XNU kernel builds).
#pragma once

#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL)
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace gaokun_ec {

constexpr uint8_t kEcSmartChargeGroup       = 0x02U;
constexpr uint8_t kEcSmartChargeDataWrite   = 0xE3U; // SBCM: 4B {mode, delay, start, end}
constexpr uint8_t kEcSmartChargeDataRead    = 0xE4U; // GBCM: 4B readback

constexpr size_t  kSmartChargeDataBytes     = 4U;

constexpr uint8_t kSmartChargeModeNoDelay   = 0x01U;
constexpr uint8_t kSmartChargeModeDelay     = 0x04U;
constexpr uint8_t kSmartChargeDefaultDelay  = 0x48U; // 72h factory delay preserved in RMW

// Safe write bounds: never permit programmed thresholds below 50% or start >= end.
constexpr uint8_t kSmartChargeMinEndPct     = 50U;
constexpr uint8_t kSmartChargeMaxEndPct     = 100U;
constexpr uint8_t kSmartChargeHysteresis    = 5U;
constexpr uint8_t kSmartChargeMinStartPct   = kSmartChargeMinEndPct - kSmartChargeHysteresis;

// Bounded retries for read-only 0xE4 probes and failed 100% recovery attempts.
constexpr uint32_t kSmartChargeMaxProbeRetries = 4U;

enum class SmartChargeResult : int {
    Ok             = 0,
    BusError       = -5,
    InvalidArg     = -22,
    NotEnabled     = -45,
    VerifyMismatch = -71,
};

struct SmartChargeConfig {
    bool    limitActive = false; // true iff endPct < 100
    uint8_t mode        = kSmartChargeModeNoDelay;
    uint8_t delayHours  = kSmartChargeDefaultDelay;
    uint8_t startPct    = 95U;
    uint8_t endPct      = 100U;
};

struct SmartChargeReadback {
    bool    valid = false;
    uint8_t data[kSmartChargeDataBytes] = {};
};

struct SmartChargeApplyOutcome {
    SmartChargeResult   result            = SmartChargeResult::Ok;
    bool                wroteEc           = false; // primary 0xE3 write was attempted
    bool                rollbackAttempted = false; // <100% failure triggered rollback 0xE3
    bool                rollbackVerified  = false; // rollback 0xE3 + 0xE4 decode/match(95..100) passed
    SmartChargeConfig   verified{};                // valid when result==Ok or rollbackVerified
    SmartChargeReadback lastReadback{};
};

struct SmartChargeState {
    bool                featureEnabled = false;
    bool                hwVerified     = false;
    bool                limitActive    = false;
    uint8_t             startPct       = 95U;
    uint8_t             endPct         = 100U;
    int                 lastError      = 0;
    uint32_t            applyCount     = 0U;
    uint32_t            verifyFailures = 0U;
    SmartChargeReadback lastReadback{};
};

// Parse `gk-smart-chg` boot-arg fail-closed:
//   0        -> driver disabled (zero 0xE3/0xE4 bus traffic; does NOT alter EC RAM)
//   1        -> driver enabled (read-only boot probe + runtime set_charge_limit)
//   50..100  -> driver enabled + apply initial threshold target at boot (100 restores full charge)
//   other    -> rejected fail-closed (driver disabled, never risk bricking charging)
inline void parseSmartChargeBootArg(uint32_t rawArg, bool &outEnabled, uint8_t &outBootTargetPct) {
    outEnabled = false;
    outBootTargetPct = 0U;
    if (rawArg == 1U) {
        outEnabled = true;
    } else if (rawArg >= kSmartChargeMinEndPct && rawArg <= kSmartChargeMaxEndPct) {
        outEnabled = true;
        outBootTargetPct = static_cast<uint8_t>(rawArg);
    }
}

// Strict programmed-range invariant: 45 <= start < end <= 100 (never start == end!).
constexpr bool isValidSmartChargeWriteRange(uint8_t startPct, uint8_t endPct) {
    return endPct >= kSmartChargeMinEndPct &&
           endPct <= kSmartChargeMaxEndPct &&
           startPct >= kSmartChargeMinStartPct &&
           startPct < endPct;
}

// Hardware readback invariant (per Linux huawei-gaokun-battery.c): 0 < start < end <= 100.
constexpr bool isValidSmartChargeHwRange(uint8_t startPct, uint8_t endPct) {
    return startPct > 0U && startPct < endPct && endPct <= kSmartChargeMaxEndPct;
}

// Map single target limit percentage (50..100) into Huawei EC 0xE3 NO_DELAY_MODE parameters.
// Rejects out-of-range targets (< 50 or > 100) rather than silently clamping.
constexpr bool planChargeLimit(uint8_t targetEndPct, SmartChargeConfig &out,
                               uint8_t preservedDelay = kSmartChargeDefaultDelay) {
    if (targetEndPct < kSmartChargeMinEndPct || targetEndPct > kSmartChargeMaxEndPct) {
        return false;
    }
    const uint8_t delay = (preservedDelay != 0U) ? preservedDelay : kSmartChargeDefaultDelay;
    out.mode       = kSmartChargeModeNoDelay;
    out.delayHours = delay;
    if (targetEndPct == kSmartChargeMaxEndPct) {
        out.limitActive = false;
        out.startPct    = 95U;
        out.endPct      = 100U;
    } else {
        out.limitActive = true;
        out.startPct    = static_cast<uint8_t>(targetEndPct - kSmartChargeHysteresis);
        out.endPct      = targetEndPct;
    }
    return isValidSmartChargeWriteRange(out.startPct, out.endPct);
}

inline void encodeSmartChargeData(const SmartChargeConfig &cfg, uint8_t out4[kSmartChargeDataBytes]) {
    out4[0] = cfg.mode;
    out4[1] = cfg.delayHours;
    out4[2] = cfg.startPct;
    out4[3] = cfg.endPct;
}

inline bool decodeSmartChargeData(const uint8_t raw[kSmartChargeDataBytes], SmartChargeConfig &out) {
    if (!raw) return false;
    const uint8_t mode  = raw[0];
    const uint8_t delay = raw[1];
    const uint8_t start = raw[2];
    const uint8_t end   = raw[3];
    if (mode != kSmartChargeModeNoDelay && mode != kSmartChargeModeDelay) return false;
    if (!isValidSmartChargeHwRange(start, end)) return false;
    out.mode        = mode;
    out.delayHours  = delay;
    out.startPct    = start;
    out.endPct      = end;
    out.limitActive = (end < kSmartChargeMaxEndPct);
    return true;
}

// Strict readback match across all 4 tuple bytes (mode, delay, start, end).
// Live fw=0x303 Batch 34 confirmed delay byte (0x48) reads back verbatim.
constexpr bool matchesDesiredReadback(const SmartChargeConfig &want,
                                      const SmartChargeConfig &actual) {
    return actual.mode == want.mode &&
           actual.delayHours == want.delayHours &&
           actual.startPct == want.startPct &&
           actual.endPct == want.endPct &&
           actual.limitActive == want.limitActive;
}

// Read-only probe of current EC 0xE4 (GBCM) threshold tuple (never touches 0xE5/0xE6).
template <class ReadDataFn>
inline SmartChargeResult probeCurrentSmartCharge(ReadDataFn &&readData,
                                                 SmartChargeConfig &out,
                                                 SmartChargeReadback *rawOut = nullptr) {
    uint8_t raw[kSmartChargeDataBytes] = {};
    if (readData(raw) != 0) return SmartChargeResult::BusError;
    if (rawOut) {
        rawOut->valid = true;
        for (size_t i = 0U; i < kSmartChargeDataBytes; ++i) rawOut->data[i] = raw[i];
    }
    if (!decodeSmartChargeData(raw, out)) return SmartChargeResult::VerifyMismatch;
    return SmartChargeResult::Ok;
}

// Strict Linux-aligned 0xE4 -> 0xE3 -> 0xE4 RMW charge limit write with verified rollback:
//   - Never touches 0xE5/0xE6 (SBAC/GBAC adaptive charge is orthogonal on fw=0x303).
//   - Validates pre-read via decodeSmartChargeData():
//       * For narrowing (50..99%): rejects bus failure (BusError) OR corrupt pre-read
//         (VerifyMismatch, e.g. ff a5 00 00) with ZERO 0xE3 writes (outcome.wroteEc=false).
//       * For 100% recovery: preserves delay ONLY if pre-read decodes validly and non-zero;
//         otherwise falls back cleanly to kSmartChargeDefaultDelay (0x48) so recovery is
//         never blocked or poisoned by corrupt pre-read bytes.
//   - Verifies all 4 readback bytes (mode, delay, start, end) against want.
//   - On ANY write/readback/verify failure while narrowing (<100%), issues rollback 0xE3
//     {0x01, delay, 95, 100}, checks writeData() return code, reads back 0xE4, and sets
//     outcome.rollbackVerified=true ONLY when 0xE4 decodes and matches {0x01, delay, 95, 100}.
template <class ReadDataFn, class WriteDataFn>
inline SmartChargeResult applyChargeLimitSafe(uint8_t targetEndPct,
                                              ReadDataFn &&readData,
                                              WriteDataFn &&writeData,
                                              SmartChargeApplyOutcome &outcome) {
    outcome = {};
    SmartChargeConfig want{};
    if (!planChargeLimit(targetEndPct, want)) {
        outcome.result = SmartChargeResult::InvalidArg;
        return outcome.result;
    }

    uint8_t delay = kSmartChargeDefaultDelay;
    uint8_t curE4[kSmartChargeDataBytes] = {};
    const int preRc = readData(curE4);
    if (preRc == 0) {
        outcome.lastReadback.valid = true;
        for (size_t i = 0U; i < kSmartChargeDataBytes; ++i) outcome.lastReadback.data[i] = curE4[i];
        SmartChargeConfig preCfg{};
        if (decodeSmartChargeData(curE4, preCfg)) {
            if (preCfg.delayHours != 0U) delay = preCfg.delayHours;
        } else if (want.limitActive) {
            outcome.result = SmartChargeResult::VerifyMismatch;
            return outcome.result;
        }
    } else if (want.limitActive) {
        outcome.result = SmartChargeResult::BusError;
        return outcome.result;
    }

    (void)planChargeLimit(targetEndPct, want, delay);
    uint8_t payload[kSmartChargeDataBytes] = {};
    encodeSmartChargeData(want, payload);

    auto rollbackFullCharge = [&]() {
        if (!want.limitActive) return;
        outcome.rollbackAttempted = true;
        SmartChargeConfig fullWant{};
        (void)planChargeLimit(kSmartChargeMaxEndPct, fullWant, delay);
        uint8_t fullTuple[kSmartChargeDataBytes] = {};
        encodeSmartChargeData(fullWant, fullTuple);
        if (writeData(fullTuple) != 0) return;
        uint8_t rbFull[kSmartChargeDataBytes] = {};
        if (readData(rbFull) != 0) return;
        outcome.lastReadback.valid = true;
        for (size_t i = 0U; i < kSmartChargeDataBytes; ++i) outcome.lastReadback.data[i] = rbFull[i];
        SmartChargeConfig rbActual{};
        if (decodeSmartChargeData(rbFull, rbActual) &&
            matchesDesiredReadback(fullWant, rbActual)) {
            outcome.rollbackVerified = true;
            outcome.verified = rbActual;
        }
    };

    outcome.wroteEc = true;
    if (writeData(payload) != 0) {
        rollbackFullCharge();
        outcome.result = SmartChargeResult::BusError;
        return outcome.result;
    }

    uint8_t rbData[kSmartChargeDataBytes] = {};
    if (readData(rbData) != 0) {
        rollbackFullCharge();
        outcome.result = SmartChargeResult::BusError;
        return outcome.result;
    }
    outcome.lastReadback.valid = true;
    for (size_t i = 0U; i < kSmartChargeDataBytes; ++i) outcome.lastReadback.data[i] = rbData[i];

    SmartChargeConfig actual{};
    if (!decodeSmartChargeData(rbData, actual) || !matchesDesiredReadback(want, actual)) {
        rollbackFullCharge();
        outcome.result = SmartChargeResult::VerifyMismatch;
        return outcome.result;
    }

    outcome.verified = actual;
    outcome.result = SmartChargeResult::Ok;
    return outcome.result;
}

inline size_t formatSmartChargeStatus(const SmartChargeState &st, char *buf, size_t cap) {
    if (!buf || cap == 0U) return 0U;
    const int n = snprintf(
        buf, cap,
        "en=%u ver=%u lim=%u range=%u..%u rc=%d apply=%u fail=%u rb=(%u:%02x,%02x,%02x,%02x)",
        st.featureEnabled ? 1U : 0U, st.hwVerified ? 1U : 0U,
        st.limitActive ? 1U : 0U, unsigned(st.startPct), unsigned(st.endPct),
        st.lastError, st.applyCount, st.verifyFailures,
        st.lastReadback.valid ? 1U : 0U,
        unsigned(st.lastReadback.data[0]), unsigned(st.lastReadback.data[1]),
        unsigned(st.lastReadback.data[2]), unsigned(st.lastReadback.data[3]));
    return (n > 0 && static_cast<size_t>(n) < cap) ? static_cast<size_t>(n) : 0U;
}

// Bounded retry/backoff scheduler for read-only 0xE4 probes and failed 100% recovery retries
// on ecBatteryThread (250 ms/tick).
struct SmartChargeProbeScheduler {
    uint32_t attempts = 0U;
    uint32_t nextAllowedTick = 0U;

    void reset() {
        attempts = 0U;
        nextAllowedTick = 0U;
    }

    void scheduleAfter(uint32_t tick, uint32_t delayTicks = 20U) {
        attempts = 0U;
        nextAllowedTick = tick + delayTicks;
    }

    constexpr bool shouldProbe(uint32_t tick, bool alreadyDone) const {
        return !alreadyDone && attempts < kSmartChargeMaxProbeRetries && tick >= nextAllowedTick;
    }

    void recordResult(uint32_t tick, bool ok) {
        if (ok) {
            attempts = 0U;
            nextAllowedTick = tick;
            return;
        }
        ++attempts;
        const uint32_t shift = attempts > 3U ? 3U : attempts;
        nextAllowedTick = tick + (10U << shift); // 20 (5s), 40 (10s), 80 (20s)
    }
};

} // namespace gaokun_ec
