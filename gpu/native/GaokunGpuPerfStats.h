// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ host-testable helper for AGXAccelerator PerformanceStatistics.
// Publishes only hardware-measured device GMU utilization, pool memory counters,
// and recovery count, with bounded expiry on consecutive or aged invalid samples.
#pragma once
#include <stdint.h>

namespace gaokun::perfstats {

constexpr uint64_t kPublishIntervalUs = 500000ULL;  // 2 Hz max IORegistry churn
constexpr uint32_t kMaxInvalidHold    = 3u;         // matches DCVS 3-miss recheck
constexpr uint64_t kInvalidExpireUs   = 1500000ULL; // 1.5 s max hold on stale busy

// Validated hardware XOCLK_0 / GMU busy counter interval [ref, sample] produced
// by loadPct(*ref, sample) in GaokunDcvs.inc before window.record(sample).
struct Interval {
    uint64_t refUs      = 0ULL;
    uint64_t sampleUs   = 0ULL;
    uint64_t refXo      = 0ULL;
    uint64_t sampleXo   = 0ULL;
    uint64_t refBusy    = 0ULL;
    uint64_t sampleBusy = 0ULL;
};

struct Snapshot {
    uint32_t deviceUtilPct = 0u;
    bool     utilValid     = false;
    uint64_t inUseBytes    = 0ULL;
    uint64_t allocBytes    = 0ULL;
    uint32_t recoveryCount = 0u;
};

struct Tracker {
    uint64_t lastPublishUs   = 0ULL;
    uint64_t lastValidUs     = 0ULL;
    uint64_t windowBusyTicks = 0ULL;
    uint64_t windowXoTicks   = 0ULL;
    // Last integrated validated hardware counter snapshot. Retained across
    // publish boundaries so an early-wakeup sample whose ReadingWindow
    // reference falls back to &prev integrates only the non-overlapping
    // incremental slice [lastSample, sample] without double-counting.
    uint64_t lastSampleUs    = 0ULL;
    uint64_t lastSampleXo    = 0ULL;
    uint64_t lastSampleBusy  = 0ULL;
    uint32_t lastUtilPct     = 0u;
    uint32_t invalidStreak   = 0u;
    bool     hasLastSample   = false;
    bool     hasValidUtil    = false;
    bool     initialized     = false;

    // Exact time-weighted integer utilization over accumulated non-overlapping
    // hardware XOCLK_0 (19.2 MHz) ticks during a publish window. Preserves small
    // non-zero hardware busy windows (>= 1%) so Activity Monitor's per-process
    // % GPU scaling never aliases a bursty 500 ms window to 0%.
    static uint32_t computeWeightedPct(uint64_t busyTicks, uint64_t xoTicks) {
        if (xoTicks == 0ULL || busyTicks == 0ULL) return 0u;
        if (busyTicks >= xoTicks) return 100u;
        uint64_t b = busyTicks;
        uint64_t x = xoTicks;
        while (x > (UINT64_MAX / 101ULL)) {
            b >>= 1;
            x >>= 1;
            if (b == 0ULL) b = 1ULL;
        }
        uint64_t pct = (b * 100ULL + (x / 2ULL)) / x;
        if (pct == 0ULL) pct = 1ULL;
        if (pct > 100ULL) pct = 100ULL;
        return static_cast<uint32_t>(pct);
    }

    // Advance utilization state on every DCVS sample so non-overlapping hardware
    // XOCLK_0 (busyTicks, xoTicks) deltas, invalid-sample streaks, and expiry age
    // are time-weighted across the full 500 ms IORegistry publish window.
    // Returns true if the caller should publish a new PerformanceStatistics dict.
    bool observe(const Interval &iv, bool busyValid, uint64_t nowUs,
                 uint32_t poolUsedMiB, uint64_t poolBytes, uint32_t recoveries,
                 Snapshot &out, bool force = false) {
        const bool wasValid = hasValidUtil;
        const bool ivValid = busyValid &&
                             iv.sampleUs > iv.refUs &&
                             iv.sampleXo > iv.refXo &&
                             iv.sampleBusy >= iv.refBusy;
        if (ivValid) {
            uint64_t dXo = 0ULL;
            uint64_t dBusy = 0ULL;
            bool advanceAnchor = false;

            if (!hasLastSample || iv.refUs >= lastSampleUs) {
                // Fresh non-overlapping hardware interval [ref, sample].
                dXo = iv.sampleXo - iv.refXo;
                dBusy = iv.sampleBusy - iv.refBusy;
                advanceAnchor = true;
            } else if (iv.sampleUs > lastSampleUs) {
                // Early wakeup where ReadingWindow::reference() fell back to
                // &prev (iv.refUs < lastSampleUs < iv.sampleUs): integrate ONLY
                // the non-overlapping tail [lastSample, sample].
                if (iv.sampleXo > lastSampleXo && iv.sampleBusy >= lastSampleBusy) {
                    dXo = iv.sampleXo - lastSampleXo;
                    dBusy = iv.sampleBusy - lastSampleBusy;
                    advanceAnchor = true;
                } else {
                    // Counter discontinuity across overlap: drop slice safely.
                    hasLastSample = false;
                }
            }
            // Else iv.sampleUs <= lastSampleUs: already integrated, 0 ticks added.

            if (dBusy > dXo) dBusy = dXo; // bound GMU/XO midpoint read skew
            if (dXo > 0ULL && windowXoTicks <= UINT64_MAX - dXo) {
                windowXoTicks += dXo;
                windowBusyTicks += dBusy;
            }
            if (advanceAnchor) {
                lastSampleUs = iv.sampleUs;
                lastSampleXo = iv.sampleXo;
                lastSampleBusy = iv.sampleBusy;
                hasLastSample = true;
            }
            hasValidUtil = true;
            invalidStreak = 0u;
            lastValidUs = nowUs;
        } else if (hasValidUtil) {
            ++invalidStreak;
            const bool aged = (nowUs >= lastValidUs && (nowUs - lastValidUs) >= kInvalidExpireUs);
            if (invalidStreak >= kMaxInvalidHold || aged) {
                hasValidUtil = false;
                lastUtilPct = 0u;
                windowBusyTicks = 0ULL;
                windowXoTicks = 0ULL;
                hasLastSample = false;
            }
        }

        const bool expiredNow = wasValid && !hasValidUtil;
        const bool due = force || !initialized || expiredNow ||
                         (nowUs >= lastPublishUs && (nowUs - lastPublishUs) >= kPublishIntervalUs);
        if (!due) return false;

        if (hasValidUtil && windowXoTicks > 0ULL) {
            lastUtilPct = computeWeightedPct(windowBusyTicks, windowXoTicks);
            windowBusyTicks = 0ULL;
            windowXoTicks = 0ULL;
        }

        initialized = true;
        lastPublishUs = nowUs;
        out.deviceUtilPct = hasValidUtil ? lastUtilPct : 0u;
        out.utilValid     = hasValidUtil;
        out.inUseBytes    = uint64_t(poolUsedMiB) << 20;
        out.allocBytes    = out.inUseBytes > poolBytes ? out.inUseBytes : poolBytes;
        out.recoveryCount = recoveries;
        return true;
    }
};

} // namespace gaokun::perfstats
