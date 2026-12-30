// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../gpu/native/GaokunGpuPerfStats.h"
#include <cassert>
#include <cstdio>

using namespace gaokun::perfstats;

namespace {
// 19.2 MHz XOCLK_0 clock = 19,200 ticks per millisecond = 192 ticks per 10 us.
constexpr uint64_t usToXo(uint64_t us) { return (us * 192ULL) / 10ULL; }

struct SimClock {
    uint64_t us   = 0ULL;
    uint64_t xo   = 1000000ULL;
    uint64_t busy = 500000ULL;

    Interval step(uint64_t dtUs, unsigned pct, uint64_t extraBusySkew = 0ULL) {
        Interval iv{};
        iv.refUs = us;
        iv.refXo = xo;
        iv.refBusy = busy;
        const uint64_t dXo = usToXo(dtUs);
        const uint64_t dBusy = (dXo * pct) / 100ULL + extraBusySkew;
        us += dtUs;
        xo += dXo;
        busy += dBusy;
        iv.sampleUs = us;
        iv.sampleXo = xo;
        iv.sampleBusy = busy;
        return iv;
    }
};
} // namespace

int main() {
    // 1. Initial publish before any GMU sample omits utilization (utilValid=false)
    //    while still publishing pool memory and recovery count.
    Tracker tr{};
    Snapshot s{};
    assert(tr.observe({}, false, 0ULL, 128, 512ULL << 20, 0, s, true));
    assert(!s.utilValid && s.deviceUtilPct == 0);
    assert(s.inUseBytes == (128ULL << 20) && s.allocBytes == (512ULL << 20) && s.recoveryCount == 0);

    // 2. Valid GMU interval with positive midpoint skew (dBusy > dXo) clamps to 100%
    //    and lifts allocBytes when inUse > poolBytes.
    SimClock clk{};
    clk.us = 400000ULL;
    Interval iv = clk.step(200000ULL, 100u, 25ULL); // 400ms -> 600ms, +25 skew ticks
    assert(tr.observe(iv, true, iv.sampleUs, 900, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 100);
    assert(s.inUseBytes == (900ULL << 20) && s.allocBytes == s.inUseBytes && s.recoveryCount == 3);
    assert(tr.windowXoTicks == 0ULL && tr.windowBusyTicks == 0ULL && tr.hasLastSample);

    // 3. Variable-cadence time-weighting regression (2x200 ms @ 0% + 3x36 ms @ 100% = 508 ms):
    //    Unweighted sample mean would falsely report 60%; exact hardware XOCLK_0
    //    time-weighted ratio is 108 / 508 = 21.26% -> 21%.
    iv = clk.step(200000ULL, 0u); // 600ms -> 800ms
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(200000ULL, 0u); // 800ms -> 1000ms
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(36000ULL, 100u); // 1000ms -> 1036ms
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(36000ULL, 100u); // 1036ms -> 1072ms
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(36000ULL, 100u); // 1072ms -> 1108ms (>= 600ms + 500ms)
    assert(tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 21);
    assert(tr.windowXoTicks == 0ULL && tr.windowBusyTicks == 0ULL);

    // 4. Overlapping early-wakeup regression (ReadingWindow::reference() falls back to &prev):
    //    Window starts at 1108ms. Two 200ms idle polls reach 1508ms (window stays below
    //    500ms threshold: 1308ms, 1508ms). Then an early WakeSubmit fires 5ms later at
    //    1513ms with ref == &prev (1308ms, 100% busy during the 5ms tail!), followed by a
    //    second early wake 10ms later at 1523ms (still ref == &prev @ 1308ms, 100% busy!),
    //    then normal 36ms @ 100% (1559ms) and 57ms @ 100% (1616ms -> triggers publish).
    //    Total span: 400ms @ 0% + (5 + 10 + 36 + 57 = 108ms) @ 100% = 508ms -> MUST be 21%
    //    (zero double-counting of [1308ms, 1508ms], zero dropped [1508ms, 1523ms] ticks!).
    const Interval s1 = clk.step(200000ULL, 0u); // 1108ms -> 1308ms
    assert(!tr.observe(s1, true, s1.sampleUs, 128, 512ULL << 20, 3, s, false));
    const Interval s2 = clk.step(200000ULL, 0u); // 1308ms -> 1508ms
    assert(!tr.observe(s2, true, s2.sampleUs, 128, 512ULL << 20, 3, s, false));
    // Early wake 1: +5ms @ 100%, but ref points back to s1.sample (1308ms)!
    const Interval tail1 = clk.step(5000ULL, 100u); // 1508ms -> 1513ms
    const Interval overlap1{s1.sampleUs, tail1.sampleUs, s1.sampleXo, tail1.sampleXo, s1.sampleBusy, tail1.sampleBusy};
    assert(!tr.observe(overlap1, true, overlap1.sampleUs, 128, 512ULL << 20, 3, s, false));
    // Early wake 2: +10ms @ 100%, ref STILL points back to s1.sample (1308ms)!
    const Interval tail2 = clk.step(10000ULL, 100u); // 1513ms -> 1523ms
    const Interval overlap2{s1.sampleUs, tail2.sampleUs, s1.sampleXo, tail2.sampleXo, s1.sampleBusy, tail2.sampleBusy};
    assert(!tr.observe(overlap2, true, overlap2.sampleUs, 128, 512ULL << 20, 3, s, false));
    // Normal polls resume from cur = 1523ms: +36ms @ 100%, +57ms @ 100% -> 1616ms (>= 1108+500).
    iv = clk.step(36000ULL, 100u); // 1523ms -> 1559ms
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(57000ULL, 100u); // 1559ms -> 1616ms
    assert(tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 21);

    // 5. Cross-publish-boundary early wakeup MUST NOT bleed prior window's busy ticks:
    //    Just published at 1616ms (prev = 1559ms, cur = 1616ms, [1559,1616] was 100% busy).
    //    Early wake at 1621ms (+5ms @ 0% idle) with ref == &prev (1559ms) must integrate
    //    ONLY [1616ms, 1621ms] (0% busy), followed by 495ms @ 0% -> publishes 0% (not 10%!).
    const Interval postPubTail = clk.step(5000ULL, 0u); // 1616ms -> 1621ms @ 0%
    const Interval crossOverlap{iv.refUs, postPubTail.sampleUs, iv.refXo, postPubTail.sampleXo,
                                iv.refBusy, postPubTail.sampleBusy};
    assert(!tr.observe(crossOverlap, true, crossOverlap.sampleUs, 128, 512ULL << 20, 3, s, false));
    assert(tr.windowBusyTicks == 0ULL && tr.windowXoTicks == usToXo(5000ULL));
    iv = clk.step(495000ULL, 0u); // 1621ms -> 2116ms @ 0%
    assert(tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 0);

    // 6. Burst-then-idle equal-interval regression: [40%, 35%, 30%, 0%] across 4x125 ms
    //    publishes 26% (exact rounded 105/400), NEVER aliases to 0% on trailing idle tick!
    iv = clk.step(125000ULL, 40u);
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(125000ULL, 35u);
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(125000ULL, 30u);
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(125000ULL, 0u);
    assert(tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 26);

    // 7. Small non-zero hardware activity floor: 499 ms @ 0% + 1 ms with 1 busy tick -> 1%.
    iv = clk.step(499000ULL, 0u);
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(1000ULL, 0u, 1ULL); // literally 1 busy tick in 500 ms
    assert(tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 1);

    // 8. Duplicate/backward sampleUs <= lastSampleUs adds zero ticks (no double-counting).
    const uint64_t savedLastUs = tr.lastSampleUs;
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    assert(tr.windowXoTicks == 0ULL && tr.windowBusyTicks == 0ULL && tr.lastSampleUs == savedLastUs);

    // 9. Partial-window valid samples followed by 1 transient invalid at 500 ms boundary:
    //    [150ms @ 40%, 150ms @ 35%, invalid @ +200ms] -> publishes 38% (exact 112.5/300).
    iv = clk.step(150000ULL, 40u);
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    iv = clk.step(150000ULL, 35u);
    assert(!tr.observe(iv, true, iv.sampleUs, 128, 512ULL << 20, 3, s, false));
    clk.step(200000ULL, 0u);
    assert(tr.observe({}, false, clk.us, 128, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 38 && tr.windowXoTicks == 0ULL);

    // 10. Bounded invalid-sample expiry by consecutive count (kMaxInvalidHold = 3):
    //     miss 1 occurred above; miss 2 at +500 ms holds 38%; miss 3 immediately expires
    //     utilValid -> false and clears lastSample anchor.
    clk.step(500000ULL, 0u);
    assert(tr.observe({}, false, clk.us, 128, 512ULL << 20, 3, s, false));
    assert(s.utilValid && s.deviceUtilPct == 38 && tr.windowXoTicks == 0ULL);
    clk.step(50000ULL, 0u);
    assert(tr.observe({}, false, clk.us, 128, 512ULL << 20, 3, s, false));
    assert(!s.utilValid && s.deviceUtilPct == 0 && !tr.hasLastSample);

    // 11. Clean recovery on next valid sample once throttle window opens (no stale sum).
    clk.step(450000ULL, 0u);
    iv = clk.step(100000ULL, 42u);
    assert(tr.observe(iv, true, iv.sampleUs, 256, 512ULL << 20, 4, s, false));
    assert(s.utilValid && s.deviceUtilPct == 42 && s.recoveryCount == 4);

    // 12. Mid-window force=true flushes accumulated valid intervals cleanly (20% + 60% = 40%).
    iv = clk.step(100000ULL, 20u);
    assert(!tr.observe(iv, true, iv.sampleUs, 256, 512ULL << 20, 4, s, false));
    iv = clk.step(100000ULL, 60u);
    assert(tr.observe(iv, true, iv.sampleUs, 256, 512ULL << 20, 4, s, true));
    assert(s.utilValid && s.deviceUtilPct == 40 && tr.windowXoTicks == 0ULL);

    // 13. Bounded invalid-sample expiry by wall age (>= kInvalidExpireUs = 1.5 s)
    //     even on a single slow invalid poll (also clears any partial accumulator).
    iv = clk.step(100000ULL, 90u);
    assert(!tr.observe(iv, true, iv.sampleUs, 256, 512ULL << 20, 4, s, false));
    const uint64_t agedUs = iv.sampleUs + kInvalidExpireUs;
    assert(tr.observe({}, false, agedUs, 256, 512ULL << 20, 4, s, false));
    assert(!s.utilValid && s.deviceUtilPct == 0 && tr.windowXoTicks == 0ULL && !tr.hasLastSample);

    // 14. Malformed interval with busyValid=true (sampleXo <= refXo) is rejected as invalid.
    Tracker badTr{};
    assert(badTr.observe({100ULL, 200ULL, 500ULL, 500ULL, 10ULL, 10ULL}, true, 200ULL,
                         64, 512ULL << 20, 0, s, true));
    assert(!s.utilValid && s.deviceUtilPct == 0);

    // 15. Direct computeWeightedPct boundary checks (empty, non-zero floor, huge uint64_t overflow guard).
    assert(Tracker::computeWeightedPct(0ULL, 0ULL) == 0u);
    assert(Tracker::computeWeightedPct(0ULL, 9600000ULL) == 0u);
    assert(Tracker::computeWeightedPct(1ULL, 9600000ULL) == 1u);
    assert(Tracker::computeWeightedPct(2073600ULL, 9753600ULL) == 21u);
    assert(Tracker::computeWeightedPct(9600000ULL, 9600000ULL) == 100u);
    assert(Tracker::computeWeightedPct(9700000ULL, 9600000ULL) == 100u);
    assert(Tracker::computeWeightedPct(1ULL << 61, 1ULL << 62) == 50u);
    assert(Tracker::computeWeightedPct(1ULL, UINT64_MAX) == 1u);

    puts("PASS gaokun_gpu_perf_stats_host");
    return 0;
}
