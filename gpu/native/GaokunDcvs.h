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
constexpr int warm = 600, warmMid = 625, hot = 650, cool = 550;
// Policy inactivity threshold (350 ms) before returning to floorLevel.
// Bridges typical 200-300 ms interactive focus/click spacing without cold-dropping
// to 305 MHz between consecutive clicks, while still returning promptly at idle.
constexpr uint64_t idleUs = 350000;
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
    // Latched when a continuous low-busy stream demotes 2 -> floorLevel via Load,
    // cleared on idle (Quiet), user input, thermal/invalid reset, or promotion.
    // Prevents 1 <-> 2 oscillation on steady light animations (e.g. blinking cursor).
    bool settledLow;

    Decision step(unsigned level, uint64_t now, bool submitted, unsigned busyPct,
                  unsigned sensorMask, int peak, bool valid, bool input = false) {
        if (!valid || sensorMask != 255 || peak <= 0 || peak > 1250 ||
            busyPct > 100 || now < lastDemand) {
            lowSamples = 0;
            lastDemand = 0;
            cooling = true;
            settledLow = false;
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
            settledLow = false;
            return {floorLevel, Cooling};
        }
        // High GPU busy alone (e.g. a stuck CP) never starts a boost.
        if (submitted) lastDemand = now;
        if (!lastDemand || now - lastDemand >= idleUs) {
            lowSamples = 0;
            settledLow = false;
            return {floorLevel, Quiet};
        }
        // Progressive thermal cap: >=62.5 C caps at Level 3 (500 MHz),
        // >=60.0 C caps at Level 4 (547 MHz). Never bump upward while warm.
        unsigned cap = 6u;
        if (peak >= warmMid) cap = 3u;
        else if (peak >= warm) cap = 4u;
        if (level > cap) {
            lowSamples = 0;
            settledLow = false;
            return {cap, Warm};
        }
        // Full-ladder asymmetric step-down (6->5->4->3->2->1) so low-busy
        // desktop animations (cursor blink, status bar) never hover at Level 4.
        // Active user input resets the L2 -> floorLevel demotion streak so a
        // touch/trackpad contact never drops to Level 1 on the input sample
        // itself (thermal caps above have already run and are never bypassed).
        const bool low = (level == 6 && busyPct < 42) ||
                         (level == 5 && busyPct < 32) ||
                         (level == 4 && busyPct < 24) ||
                         (level == 3 && busyPct < 18) ||
                         (level == 2 && busyPct < 12 && !input);
        lowSamples = low ? lowSamples + 1 : 0;
        if (lowSamples >= 3) {
            lowSamples = 0;
            if (level <= 2) {
                settledLow = true;
                return {floorLevel, Load};
            }
            return {level - 1, Load};
        }
        if (!submitted) return {level, peak >= warm && level == cap ? Warm : Hold};
        unsigned want = level;
        Reason why = Hold;
        if (level == floorLevel) {
            if (!settledLow || input) {
                // Fresh wake from idle/quiet or explicit user input: instant boost.
                settledLow = false;
                want = busyPct >= 60 ? 5u : ((busyPct >= 25 || (input && busyPct >= 15)) ? 4u : 2u);
                why = Demand;
            } else if (busyPct >= 60) {
                settledLow = false;
                want = 5u;
                why = Load;
            } else if (busyPct >= 30) {
                settledLow = false;
                want = 4u;
                why = Load;
            } else if (busyPct >= 20) {
                // Sustained stream demoted 2->1 (<12%): require >=20% hysteresis
                // margin before re-promoting 1->2 so steady light streams stay at floor.
                settledLow = false;
                want = 2u;
                why = Load;
            } else {
                return {floorLevel, Hold};
            }
        } else {
            settledLow = false;
            if (busyPct >= 75 && level < 6) {
                want = level + 2u > 6u ? 6u : level + 2u;
                why = Load;
            } else if (level == 2 && busyPct >= 40) {
                want = 4u;
                why = Load;
            } else if (busyPct >= 52 && level < 6) {
                want = level + 1u;
                why = Load;
            } else if (level == 4 && busyPct >= 44) {
                // Interleaved UI/compositor focus switches sit in 44..51% busy;
                // at L5 (615/547 MHz) 44% scales to ~39%, well above L5's <32%
                // demotion threshold so 4 <-> 5 cannot oscillate.
                want = 5u;
                why = Load;
            } else if (level == 2 && busyPct >= 28) {
                want = 3u;
                why = Load;
            } else if (level == 3 && busyPct >= 40) {
                want = 4u;
                why = Load;
            }
        }
        if (want > cap) return {cap, Warm};
        return {want, why};
    }
};
} // namespace gaokun::dcvs
