// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace gaokun::dcvs {
// Board-local trial limits, in tenths of a degree. Not the A740 thermal
// curve. The cold HFI table includes off at index 0; never request it.
constexpr unsigned floorLevel = 1;
constexpr int warm = 600, hot = 650, cool = 550;
constexpr uint64_t idleUs = 400000;
enum Reason : unsigned { Quiet, Hold, Demand, Load, Warm, Cooling, Invalid, Shutdown };
struct Decision { unsigned level; Reason reason; };

struct Policy {
    uint64_t lastDemand;
    unsigned streak;
    bool cooling;

    Decision step(unsigned level, uint64_t now, bool submitted, unsigned busyPct,
                  unsigned sensorMask, int peak, bool valid) {
        if (!valid || sensorMask != 255 || peak <= 0 || peak > 1250 ||
            busyPct > 100 || now < lastDemand) {
            streak = 0;
            lastDemand = 0;
            cooling = true;
            return {floorLevel, Invalid};
        }
        if (peak >= hot) cooling = true;
        if (peak <= cool) cooling = false;
        if (cooling) {
            streak = 0;
            lastDemand = 0;
            return {floorLevel, Cooling};
        }
        // High GPU busy alone (e.g. a stuck CP) never starts a boost.
        if (submitted) lastDemand = now;
        if (!lastDemand || now - lastDemand >= idleUs) {
            streak = 0;
            return {floorLevel, Quiet};
        }
        if (peak >= warm && level > 4) return {4, Warm};
        if (!submitted) return {level, Hold};
        if (streak < 2) ++streak;
        if (streak < 2) return {level, Hold};
        if (level == floorLevel) return {4, Demand};
        if (peak >= warm) return {4, Warm};
        if (level == 4 && busyPct >= 50) return {5, Load};
        if (level == 5 && busyPct >= 75) return {6, Load};
        if (level == 6 && busyPct < 60) return {5, Load};
        if (level == 5 && busyPct < 35) return {4, Load};
        return {level, Hold};
    }
};
} // namespace gaokun::dcvs
