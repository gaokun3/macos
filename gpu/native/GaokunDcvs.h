// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace gaokun::telemetry {
struct Counters {
    uint64_t xo, cp, busy;
    uint32_t table, done;
    uint32_t retired = 0;
    uint64_t skew = 0;
    uint32_t resetFence = 0;

    void observeTable(uint32_t fence, uint32_t marker = 0) {
        if (fence > table) table = fence;
        if (fence <= done && fence > retired) retired = fence;
        if (fence == marker) resetFence = fence;
    }
    // The CP can have finished the next table prologue while its IB is
    // still running. Only accept a known switch on this single FIFO.
    bool confirmsReset(uint32_t marker) const {
        return marker == resetFence && marker >= retired &&
               (marker <= done || marker - done == 1);
    }
};
} // namespace gaokun::telemetry

namespace gaokun::dcvs {
// Board-local trial limits, in tenths of a degree. Not the A740 thermal
// curve. The cold HFI table includes off at index 0; never request it.
constexpr unsigned floorLevel = 1;
constexpr int warm = 600, hot = 650, cool = 550;
constexpr uint64_t idleUs = 400000;
enum Reason : unsigned { Quiet, Hold, Demand, Load, Warm, Cooling, Invalid, Shutdown };
struct Decision { unsigned level; Reason reason; };

struct Reading { telemetry::Counters c; uint64_t us; };

// Two-anchor telemetry window so an early input/submit wakeup from the idle
// floor can still validate full [minDt, maxDt] CP/XO/GMU counter deltas
// against the older anchor without relaxing any loadPct() invariant.
struct ReadingWindow {
    Reading cur{};
    Reading prev{};

    void reset() {
        cur = {};
        prev = {};
    }

    const Reading *reference(uint64_t nowUs, bool checkCp, uint64_t maxDt = 500000) const {
        const uint64_t minDt = checkCp ? 30000u : 10000u;
        if (cur.us && nowUs > cur.us) {
            const uint64_t dt = nowUs - cur.us;
            if (dt >= minDt && dt <= maxDt) return &cur;
        }
        if (prev.us && nowUs > prev.us) {
            const uint64_t dt = nowUs - prev.us;
            if (dt >= minDt && dt <= maxDt) return &prev;
        }
        return nullptr;
    }

    bool canEarlyWake(uint64_t sleepUs, bool checkCp, uint64_t maxDt = 450000) const {
        const uint64_t minDt = checkCp ? 30000u : 10000u;
        if (!cur.us || !prev.us || cur.us <= prev.us) return false;
        const uint64_t span = cur.us - prev.us;
        return span >= minDt && span + sleepUs <= maxDt;
    }

    void record(const Reading &sample, bool checkCp) {
        const uint64_t minDt = checkCp ? 30000u : 10000u;
        if (!cur.us || sample.us < cur.us) {
            cur = sample;
            prev = {};
            return;
        }
        if (sample.us - cur.us >= minDt) {
            prev = cur;
            cur = sample;
            return;
        }
        if (prev.us && sample.us > prev.us && sample.us - prev.us >= minDt)
            cur = sample;
    }
};

constexpr unsigned pollIntervalMs(bool checkCp, unsigned level, unsigned misses) {
    if (misses >= 3) return 200u;
    if (checkCp) return level == floorLevel ? 50u : 36u;
    return level == floorLevel ? 25u : 16u;
}

// The Gen6 table prologue resets CP counter SRAM before the user IB.
// GMU busy and XO run independently. Count a proven reset once, even if
// its render timestamp does not arrive until the next sample.
inline bool loadPct(const Reading &a,const Reading &b,unsigned &pct,bool checkCp=true) {
    if(!a.us || b.us<=a.us || b.c.xo<=a.c.xo || b.c.busy<a.c.busy ||
       b.c.done<a.c.done || b.c.table<a.c.table)return false;
    const uint64_t dt=b.us-a.us, ticks=b.c.xo-a.c.xo;
    if(a.c.skew>19200 || b.c.skew>19200 || dt<(checkCp?30000u:10000u) || dt>10000000 || ticks>200000000 ||
       ticks*1000<dt*192*98 || ticks*1000>dt*192*102)return false;
    const uint64_t active=b.c.busy-a.c.busy;
    // The GMU busy read falls between two XO reads. Bound the midpoint
    // error explicitly, including full saturation at the 16 ms cadence.
    if(active>ticks+(a.c.skew+1)/2+(b.c.skew+1)/2)return false;
    if(!checkCp) {
        pct=active>=ticks ? 100 : unsigned(active*100/ticks);
        return true;
    }
    if(b.c.resetFence<a.c.resetFence)return false;
    const auto previous=a.c.resetFence>a.c.done ? a.c.resetFence : a.c.done;
    const auto retired=[&](uint32_t table) {
        return table>previous && table<=b.c.done;
    };
    const uint64_t maxCycles=ticks*696900/19200;
    if(b.c.resetFence>previous || retired(a.c.table) || retired(b.c.table) || retired(b.c.retired)) {
        // The new value is only the post-reset tail, never a cycle delta.
        if(!b.c.cp || b.c.cp>maxCycles)return false;
    } else if(b.c.cp<a.c.cp || (active && b.c.cp==a.c.cp) ||
              b.c.cp-a.c.cp>maxCycles)return false;
    pct=active>=ticks ? 100 : unsigned(active*100/ticks);
    return true;
}

// Cold start and recovery both require three consecutive trustworthy pairs
// with actual GPU work. An idle interval alone cannot authorize a boost.
struct Qualification {
    unsigned good;
    bool progress;

    bool observe(bool valid, bool active) {
        if (!valid) {
            good = 0;
            progress = false;
            return false;
        }
        if (good < 3) ++good;
        progress |= active;
        return good == 3 && progress;
    }
};

struct Policy {
    uint64_t lastDemand;
    unsigned lowSamples, rearm;
    bool cooling;

    Decision step(unsigned level, uint64_t now, bool submitted, unsigned busyPct,
                  unsigned sensorMask, int peak, bool valid) {
        if (!valid || sensorMask != 255 || peak <= 0 || peak > 1250 ||
            busyPct > 100 || now < lastDemand) {
            lowSamples = 0;
            lastDemand = 0;
            cooling = true;
            rearm = 3;
            return {floorLevel, Invalid};
        }
        if (peak >= hot) cooling = true;
        if (rearm && peak > cool) rearm = 3;
        if (peak <= cool) {
            if (rearm) --rearm;
            if (!rearm) cooling = false;
        }
        if (cooling) {
            lowSamples = 0;
            lastDemand = 0;
            return {floorLevel, Cooling};
        }
        // High GPU busy alone (e.g. a stuck CP) never starts a boost.
        if (submitted) lastDemand = now;
        if (!lastDemand || now - lastDemand >= idleUs) {
            lowSamples = 0;
            return {floorLevel, Quiet};
        }
        if (peak >= warm) {
            lowSamples = 0;
            return {submitted || level > 4 ? 4u : level, Warm};
        }
        // A short gap in compositing can span a 50 ms sampling interval.
        // Count quiet samples too, so a low-rate animation cannot hold a
        // high vote indefinitely by submitting on every other interval.
        const bool low = (level == 6 && busyPct < 45) || (level == 5 && busyPct < 20);
        lowSamples = low ? lowSamples + 1 : 0;
        if (lowSamples == 3) {
            lowSamples = 0;
            return {level - 1, Load};
        }
        if (!submitted) return {level, Hold};
        if (level == floorLevel) return {busyPct >= 60 ? 5u : 4u, Demand};
        if (level < 6 && busyPct >= 60) return {6, Load};
        if (level == 4 && busyPct >= 35) return {5, Load};
        return {level, Hold};
    }
};
} // namespace gaokun::dcvs
