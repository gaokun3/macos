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

struct Snapshot {
    uint32_t deviceUtilPct = 0u;
    bool     utilValid     = false;
    uint64_t inUseBytes    = 0ULL;
    uint64_t allocBytes    = 0ULL;
    uint32_t recoveryCount = 0u;
};

struct Tracker {
    uint64_t lastPublishUs  = 0ULL;
    uint64_t lastValidUs    = 0ULL;
    uint32_t lastUtilPct    = 0u;
    uint32_t invalidStreak  = 0u;
    bool     hasValidUtil   = false;
    bool     initialized    = false;

    // Advance utilization state on every DCVS sample so invalid-sample streaks
    // and expiry age are tracked accurately independent of IORegistry throttling.
    // Returns true if the caller should publish a new PerformanceStatistics dict.
    bool observe(unsigned busyPct, bool busyValid, uint64_t nowUs,
                 uint32_t poolUsedMiB, uint64_t poolBytes, uint32_t recoveries,
                 Snapshot &out, bool force = false) {
        const bool wasValid = hasValidUtil;
        if (busyValid) {
            lastUtilPct = busyPct > 100u ? 100u : uint32_t(busyPct);
            hasValidUtil = true;
            invalidStreak = 0u;
            lastValidUs = nowUs;
        } else if (hasValidUtil) {
            ++invalidStreak;
            const bool aged = (nowUs >= lastValidUs && (nowUs - lastValidUs) >= kInvalidExpireUs);
            if (invalidStreak >= kMaxInvalidHold || aged) {
                hasValidUtil = false;
                lastUtilPct = 0u;
            }
        }

        const bool expiredNow = wasValid && !hasValidUtil;
        const bool due = force || !initialized || expiredNow ||
                         (nowUs >= lastPublishUs && (nowUs - lastPublishUs) >= kPublishIntervalUs);
        if (!due) return false;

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
