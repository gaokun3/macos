// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../gpu/native/GaokunDcvs.h"
#include <cassert>
#include <cstdio>

int main() {
    using namespace gaokun::dcvs;
    const Reading a{{960000,40000000,480000,10,12},50000};
    Reading b{{1920000,60000000,1200000,10,16},100000};
    unsigned pct=0;
    assert(loadPct(a,b,pct) && pct==75);
    b.c.cp=100000;
    assert(!loadPct(a,b,pct)); // unrelated rollback
    b.c.table=17;
    assert(!loadPct(a,b,pct)); // WPTR posted, switch still queued
    b.c.observeTable(12);
    assert(!loadPct(a,b,pct)); // already retired before the interval
    b.c.observeTable(15);
    b.c.observeTable(18);
    assert(b.c.table==18 && b.c.retired==15);
    assert(loadPct(a,b,pct) && pct==75); // two newer switches still queued
    b.c.retired=0;
    b.c.table=15;
    assert(loadPct(a,b,pct) && pct==75);
    Reading c{{2880000,53000,1920000,19,20},150000};
    assert(loadPct(b,c,pct) && pct==75);
    b.c.table=17;
    c.c.table=21;
    assert(loadPct(b,c,pct)); // queued at b, retired before c
    {
        // From an A690 trace. The table-3706 IB straddles the sample.
        // Its tail is too large for a second reset, but the delta fits.
        Reading start{{960000,32000000,480000,0,3703},50000};
        start.c.observeTable(3703,3703);
        Reading mid{{1920000,3669163,1200000,0,3705},100000};
        mid.c.observeTable(3704,3706);
        mid.c.observeTable(3706,3706);
        assert(start.c.confirmsReset(3703) && mid.c.confirmsReset(3706));
        assert(loadPct(start,mid,pct) && pct==75);
        Reading end{{2900104,36339340,2108913,0,3713},151047};
        end.c.observeTable(3706,3706);
        assert(end.c.confirmsReset(3706) && loadPct(mid,end,pct) && pct==92);
        auto stale = end.c;
        stale.observeTable(3708,3706);
        assert(!stale.confirmsReset(3706)); // stale marker after a newer retirement
        end.c.cp=1;
        assert(!loadPct(mid,end,pct)); // only the timestamp advanced
        end.c.cp=mid.c.cp+36000000;
        assert(!loadPct(mid,end,pct)); // impossible cycle delta
        end.c.cp=mid.c.cp+1;
        end.c.resetFence=3704;
        assert(!loadPct(mid,end,pct));

        Reading pending{{1920000,100000,1200000,0,3703},100000};
        pending.c.observeTable(3703,3703);
        pending.c.observeTable(3704,3703);
        assert(pending.c.confirmsReset(3703) && !loadPct(start,pending,pct));
        assert(!pending.c.confirmsReset(3704)); // no matching marker observed
        pending.c.observeTable(3704,3704);
        assert(pending.c.confirmsReset(3704) && loadPct(start,pending,pct));
        pending.c.cp=0;
        assert(!loadPct(start,pending,pct));
        pending.c.cp=35000000;
        assert(!loadPct(start,pending,pct));
        pending.c.observeTable(3705,3705);
        assert(!pending.c.confirmsReset(3705)); // skipped an unfinished submission
        pending.c.done=UINT32_MAX;
        pending.c.observeTable(UINT32_MAX,UINT32_MAX);
        assert(pending.c.confirmsReset(UINT32_MAX));
    }
    b.c.cp=0;
    b.c.table=15;
    assert(!loadPct(a,b,pct));
    b.c.cp=35000000;
    assert(!loadPct(a,b,pct)); // implausible post-reset clock
    b.c.cp=100000;
    b.c.done=11;
    assert(!loadPct(a,b,pct));
    b.c.done=16;
    b.c.busy=1440001;
    assert(!loadPct(a,b,pct));
    b.c.busy=479999;
    assert(!loadPct(a,b,pct));
    b.c.busy=1200000;
    b.c.xo=1800000;
    assert(!loadPct(a,b,pct));
    b.c.xo=1920000;
    b.us=a.us;
    assert(!loadPct(a,b,pct));
    Qualification check{};
    assert(!check.observe(true,true));
    assert(!check.observe(true,false));
    assert(!check.observe(false,true));
    assert(!check.observe(true,false));
    assert(!check.observe(true,false));
    assert(!check.observe(true,false));
    assert(check.observe(true,true));
    assert(!check.observe(false,false));
    assert(!check.observe(true,false));
    assert(!check.observe(true,true));
    assert(check.observe(true,false));
    Policy policy{};
    assert(policy.step(1,50000,false,99,255,410,true).level==1);
    assert(policy.step(1,100000,true,30,255,410,true).level==4);
    assert(policy.step(4,150000,true,52,255,410,true).level==5);
    assert(policy.step(5,200000,true,75,255,410,true).level==6);
    assert(policy.step(6,250000,true,75,255,warm,true).level==4);
    assert(policy.step(4,270000,true,75,255,warmMid,true).level==3);
    assert(policy.step(3,300000,true,75,255,hot,true).level==1);
    assert(policy.step(1,350000,true,75,255,cool+1,true).level==1);
    assert(policy.step(1,400000,true,75,255,cool,true).level==5);
    assert(policy.step(5,450000,true,75,254,420,true).reason==Invalid);
    assert(policy.step(4,500000,true,75,255,420,false).level==1);
    assert(policy.step(1,510000,true,60,255,420,true).reason==Cooling);
    assert(policy.step(1,530000,true,60,255,420,true).reason==Cooling);
    assert(policy.step(1,550000,true,60,255,420,true).level==5);
    assert(policy.step(5,550000+idleUs,false,75,255,420,true).level==1);

    // Full 6-level ladder: micro-load wakes to Level 2 (410 MHz), progressive step-up,
    // full step-down 6->5->4->3->2->1 without hovering at Level 4, sustained low-load
    // hysteresis (no 1<->2 oscillation), and Warm non-escalation.
    Policy burst{};
    uint64_t now=0;
    unsigned level=1;
    auto tick=[&](unsigned busy, bool demand=true, int temp=410, bool input=false) {
        now+=32000;
        level=burst.step(level,now,demand,busy,255,temp,true,input).level;
        return level;
    };
    // Micro-submit (<25% busy) wakes to Level 2 (410 MHz), not Level 4 (547 MHz).
    assert(tick(10)==2 && tick(30)==3 && tick(40)==4 && tick(75)==6);
    // Asymmetric step-down: 3 consecutive low samples per tier across ALL levels 6->5->4->3->2->1.
    assert(tick(41)==6 && tick(41)==6 && tick(42)==6); // reset at boundary 42%
    assert(tick(10)==6 && tick(10)==6 && tick(10)==5);
    assert(tick(31)==5 && tick(31)==5 && tick(32)==5); // reset at boundary 32%
    assert(tick(10)==5 && tick(10)==5 && tick(10)==4);
    // Regression: blinking cursor submitting every 32 ms (< idleUs) at 5% busy
    // must step all the way down 4 -> 3 -> 2 -> 1 (no Level 4 hover dead-zone!).
    assert(tick(5)==4 && tick(5)==4 && tick(5)==3);
    assert(tick(5)==3 && tick(5)==3 && tick(5)==2);
    assert(tick(5)==2 && tick(5)==2 && tick(5)==1);
    // Sustained low-load hysteresis: continuing light submits (<20% busy, no input)
    // must stay settled at floorLevel (1) instead of oscillating 1 <-> 2.
    assert(tick(5)==1 && tick(10)==1 && tick(19)==1);
    // Real sustained load >=20% promotes 1->2, and Warm (60.0 C) must NEVER bump Level 2 upward!
    assert(tick(20)==2);
    assert(tick(10,true,warm)==2);
    assert(tick(95,true,warm)==4); // heavy submit clamped at Warm cap 4
    assert(tick(95,true,warmMid)==3); // 62.5 C caps at Level 3
    assert(tick(95,true,hot)==1 && tick(95,true,cool+1)==1);
    assert(tick(95,false,cool)==1 && tick(95)==5 && tick(95)==6);
    assert(burst.step(level,now+idleUs-1,false,99,255,410,true).level==6);
    assert(burst.step(level,now+idleUs,false,99,255,410,true).level==1);

    // Regression: 10 s sustained 5% light stream (both 41 C and 60 C) must converge
    // monotonically to floorLevel (1) with ZERO steady-state 1 <-> 2 oscillation,
    // while user input, a real burst, or a post-idle fresh wake still boosts immediately.
    const int steadyTemps[2] = {410, warm};
    for (int temp : steadyTemps) {
        Policy steady{};
        unsigned lv = 4, changes = 0;
        for (unsigned i = 1; i <= 312; ++i) {
            auto d = steady.step(lv, i * 32000ULL, true, 5, 255, temp, true);
            changes += d.level != lv;
            lv = d.level;
        }
        assert(lv == floorLevel && changes == 3); // only 4 -> 3 -> 2 -> 1, 0 oscillation!
        // User input wakes immediately even at 5% busy.
        auto inWake = steady.step(lv, 313 * 32000ULL, true, 5, 255, temp, true, true);
        assert(inWake.level == 2 && inWake.reason == Demand);
        lv = inWake.level;
        // Settle back to floorLevel (3 low samples at 5%).
        for (unsigned i = 314; i <= 316; ++i)
            lv = steady.step(lv, i * 32000ULL, true, 5, 255, temp, true).level;
        assert(lv == floorLevel);
        // Real burst (>=30% / >=60%) wakes immediately without input (clamped by Warm cap).
        auto midBurst = steady.step(lv, 317 * 32000ULL, true, 30, 255, temp, true);
        assert(midBurst.level == 4);
        // Return via Quiet (> idleUs) clears settledLow so a fresh submit wakes immediately.
        auto quiet = steady.step(midBurst.level, 317 * 32000ULL + idleUs, false, 0, 255, temp, true);
        assert(quiet.level == floorLevel && quiet.reason == Quiet);
        auto fresh = steady.step(quiet.level, 317 * 32000ULL + idleUs + 32000ULL, true, 5, 255, temp, true);
        assert(fresh.level == 2 && fresh.reason == Demand);
    }

    // Regression: active user input on the 3rd low-busy sample at L2 must NOT
    // drop L2 -> L1 on the input sample itself, and sustained input across 312
    // samples must stay smoothly at L2 without 2 <-> 1 oscillation; releasing
    // input still settles cleanly to L1, and thermal limits are never bypassed.
    {
        Policy third{};
        assert(third.step(2, 36000ULL, true, 5, 255, 410, true, false).level == 2);
        assert(third.step(2, 72000ULL, true, 5, 255, 410, true, false).level == 2);
        auto onInput = third.step(2, 108000ULL, true, 5, 255, 410, true, true);
        assert(onInput.level == 2);
        // Thermal hot limit still forces floorLevel even when input=true.
        assert(third.step(2, 144000ULL, true, 5, 255, hot, true, true).level == floorLevel);
    }
    {
        Policy touch{};
        unsigned lv = 4, changes = 0, inputDrops = 0;
        for (unsigned i = 1; i <= 312; ++i) {
            auto d = touch.step(lv, i * 32000ULL, true, 5, 255, 410, true, true);
            if (d.level != lv) ++changes;
            if (lv == 2 && d.level == floorLevel) ++inputDrops;
            lv = d.level;
        }
        assert(lv == 2 && changes == 2 && inputDrops == 0); // only 4 -> 3 -> 2, 0 drops to L1!
        // Releasing input while 5% stream continues settles cleanly to L1 and stays there.
        for (unsigned i = 313; i <= 325; ++i) {
            auto d = touch.step(lv, i * 32000ULL, true, 5, 255, 410, true, false);
            if (d.level != lv) ++changes;
            lv = d.level;
        }
        assert(lv == floorLevel && changes == 3); // one clean 2 -> 1 drop, then steady L1!
    }

    // Two-anchor ReadingWindow: early input/submit wakeups from the idle floor
    // must always resolve a valid [30 ms, 500 ms] CP counter baseline.
    ReadingWindow win{};
    assert(!win.canEarlyWake(50000, true));
    const Reading w0{{960000, 1000000, 100000, 10, 10}, 100000};
    win.record(w0, true);
    assert(!win.canEarlyWake(50000, true));
    assert(win.reference(110000, true) == nullptr);
    const Reading w1{{1920000, 2000000, 200000, 10, 12}, 150000};
    assert(win.reference(w1.us, true) == &win.cur);
    assert(loadPct(*win.reference(w1.us, true), w1, pct, true) && pct == 10);
    win.record(w1, true);
    assert(win.canEarlyWake(50000, true));
    // Early wakeup 2 ms after w1: cur is too close (2 ms < 30 ms), prev (w0) gives 52 ms.
    const Reading wEarly{{1958400, 2050000, 200000, 10, 12}, 152000};
    const Reading *refEarly = win.reference(wEarly.us, true);
    assert(refEarly == &win.prev && wEarly.us - refEarly->us == 52000);
    assert(loadPct(*refEarly, wEarly, pct, true) && pct == 10);
    win.record(wEarly, true);
    assert(win.prev.us == w0.us && win.cur.us == wEarly.us);
    // Repeated burst early wakeup 3 ms later still resolves cleanly against prev (55 ms).
    const Reading wBurst{{2016000, 2100000, 220000, 10, 13}, 155000};
    assert(win.reference(wBurst.us, true) == &win.prev);
    assert(loadPct(*win.reference(wBurst.us, true), wBurst, pct, true));
    win.record(wBurst, true);
    // Active 36 ms poll after early wake uses the fresh cur anchor (36 ms >= 30 ms).
    const Reading wActive{{2707200, 16000000, 670000, 10, 16}, 191000};
    assert(win.reference(wActive.us, true) == &win.cur);
    assert(loadPct(*win.reference(wActive.us, true), wActive, pct, true) && pct >= 60);
    win.record(wActive, true);
    assert(win.prev.us == wBurst.us && win.cur.us == wActive.us);
    // Guard aging: once prev + sleep would exceed maxDt (900 ms), disarm early wake.
    // Also verify 200 ms quiet polling stays armed reliably and resolves +2 ms early wake via prev!
    ReadingWindow quietWin{};
    const Reading q0{{1920000, 1000000, 100000, 10, 10}, 100000};
    const Reading q1{{5760000, 2000000, 200000, 10, 10}, 300000}; // +200 ms quiet poll
    quietWin.record(q0, false);
    quietWin.record(q1, false);
    assert(quietWin.canEarlyWake(200000, false));
    const Reading qWake{{5798400, 2010000, 210000, 10, 10}, 302000}; // +2 ms WakeSubmit
    const Reading *qRef = quietWin.reference(qWake.us, false);
    assert(qRef == &quietWin.prev && qWake.us - qRef->us == 202000);
    assert(loadPct(*qRef, qWake, pct, false) && pct == 2);

    ReadingWindow aged{};
    aged.record({{960000, 1000000, 100000, 10, 10}, 100000}, true);
    aged.record({{16320000, 9000000, 200000, 10, 12}, 900000}, true);
    assert(aged.cur.us - aged.prev.us == 800000);
    assert(aged.canEarlyWake(100000, true));
    assert(!aged.canEarlyWake(101000, true));
    aged.reset();
    assert(!aged.canEarlyWake(50000, true) && aged.reference(1000000, true) == nullptr);
    assert(pollIntervalMs(true, floorLevel, 0) == 50);
    assert(pollIntervalMs(true, floorLevel, 0, true, true) == 200);
    assert(pollIntervalMs(true, 4, 0) == 36);
    assert(pollIntervalMs(true, 6, 3) == 200);
    assert(pollIntervalMs(false, floorLevel, 0) == 50);
    assert(pollIntervalMs(false, floorLevel, 0, true, true) == 200);
    assert(pollIntervalMs(false, 4, 0, false, true) == 36);
    assert(pollIntervalMs(false, 4, 0, false, false) == 16);

    // Interactive focus-switch regressions:
    // 1. Explicit user input from floorLevel wakes to L4 at >=15% busy (L2 below 15%)
    //    and still obeys thermal caps (warmMid -> L3).
    {
        Policy wake{};
        auto lowIn = wake.step(floorLevel, 50000ULL, true, 14, 255, 410, true, true);
        assert(lowIn.level == 2 && lowIn.reason == Demand);
        Policy wakeHi{};
        auto hiIn = wakeHi.step(floorLevel, 50000ULL, true, 15, 255, 410, true, true);
        assert(hiIn.level == 4 && hiIn.reason == Demand);
        Policy wakeWarm{};
        auto warmIn = wakeWarm.step(floorLevel, 50000ULL, true, 15, 255, warmMid, true, true);
        assert(warmIn.level == 3 && warmIn.reason == Warm);
    }
    // 2. Direct L2 -> L4 promotion at >=40% busy (L2 -> L3 at 28..39%, hold below 28%)
    //    and monotonic 0..100% sweep across all levels and thermal caps (no 51/52 or 74/75 inversion).
    {
        Policy climb{};
        assert(climb.step(2, 50000ULL, true, 27, 255, 410, true).level == 2);
        assert(climb.step(2, 86000ULL, true, 28, 255, 410, true).level == 3);
        assert(climb.step(2, 122000ULL, true, 40, 255, 410, true).level == 4);

        const int temps[] = {410, warm, warmMid, hot};
        const unsigned caps[] = {6u, 5u, 3u, floorLevel};
        for (size_t t = 0; t < 4; ++t) {
            for (unsigned lv = floorLevel; lv <= 6u; ++lv) {
                unsigned prev = 0u;
                for (unsigned busy = 0u; busy <= 100u; ++busy) {
                    Policy fresh{};
                    auto d = fresh.step(lv, 50000ULL, true, busy, 255, temps[t], true);
                    assert(d.level <= caps[t]);
                    assert(d.level >= prev);
                    if (t == 0 && lv == 2u) {
                        if (busy < 28u) assert(d.level == 2u);
                        else if (busy < 40u) assert(d.level == 3u);
                        else assert(d.level == 4u); // covers 40..51, 51/52, 52..74, 74/75, 75..100
                    }
                    prev = d.level;
                }
            }
        }
    }
    // 3. Interleaved focus-switch L4 -> L5 promotion at >=44% busy (hold at 43%)
    //    with zero 4 <-> 5 oscillation when equivalent work scales down to 39% at L5.
    {
        Policy focus{};
        assert(focus.step(4, 50000ULL, true, 43, 255, 410, true).level == 4);
        auto up = focus.step(4, 86000ULL, true, 44, 255, 410, true);
        assert(up.level == 5 && up.reason == Load);
        unsigned lv = up.level, changes = 0;
        for (unsigned i = 1; i <= 100; ++i) {
            auto d = focus.step(lv, 86000ULL + i * 36000ULL, true, 39, 255, 410, true);
            changes += (d.level != lv);
            lv = d.level;
        }
        assert(lv == 5 && changes == 0);
        // 300 ms inter-click pause holds L5 (< idleUs = 350 ms), while 350 ms returns to floor.
        assert(focus.step(lv, 86000ULL + 100 * 36000ULL + 300000ULL, false, 0, 255, 410, true).level == 5);
        auto quiet = focus.step(lv, 86000ULL + 100 * 36000ULL + idleUs, false, 0, 255, 410, true);
        assert(quiet.level == floorLevel && quiet.reason == Quiet);
    }

    // 4. Frame-budget DCVS solver (R2) regressions:
    // 4a. FenceCompleteCounter seqlock (contention + 32-bit wrap), FenceTracker seed/wrap,
    //     no denom=1 fabrication on waits==0, and overflow clamp.
    {
        FenceTracker tr{};
        tr.seed(500u, 2500000u, 40u);
        auto zero = tr.sample(500u, 2500000u, 40u, 120u, true);
        assert(zero.waits == 0u && zero.sumUs == 0u && zero.over8 == 0u && frameAvgUs(zero) == 0u);
        // 32-bit wraparound across UINT32_MAX -> 0
        tr.seed(UINT32_MAX - 1u, UINT32_MAX - 100u, UINT32_MAX);
        auto wrapped = tr.sample(1u, 7899u, 0u, 120u, true);
        assert(wrapped.waits == 3u && wrapped.sumUs == 8000u && wrapped.over8 == 1u);
        assert(frameAvgUs(wrapped) == 8000u / 3u);
        // Zero completions must NEVER fabricate denom=1 even if sumUs were non-zero.
        FrameSample bogus{0u, 9400u, 0u, 120u, true};
        assert(frameAvgUs(bogus) == 0u);
        // Extreme sum clamp prevents uint64/uint32 overflow
        FrameSample huge{1u, UINT32_MAX, 1u, 120u, true};
        assert(frameAvgUs(huge) == kFrameUsClampMax);
        assert(levelForMhz(270u) == 1u && levelForMhz(547u) == 4u &&
               levelForMhz(607u) == 6u && levelForMhz(9999u) == 6u);

        // FenceCompleteCounter seqlock: odd-seq contention (both seed and mid-run) + 32-bit wrap.
        FenceCompleteCounter fc{};
        fc.seq = UINT32_MAX - 1u; // even (0xfffffffe)
        fc.completed = UINT32_MAX;
        fc.sumUs = UINT32_MAX - 1000u;
        fc.over8 = UINT32_MAX;
        // Odd seq simulates active writer: snapshot() must fail cleanly, seed stays uninitialized.
        fc.seq = UINT32_MAX; // odd
        FenceCompleteSnapshot snap{};
        assert(!fc.snapshot(snap));
        FenceTracker tr2{};
        tr2.seed(fc);
        assert(!tr2.initialized);
        // Restore even seq -> first sample seeds baseline without emitting a boot-history spike.
        fc.seq = UINT32_MAX - 1u;
        auto first = tr2.sample(fc, 120u, true);
        assert(tr2.initialized && first.waits == 0u && first.sumUs == 0u && first.over8 == 0u);
        // Record two waits across 32-bit wrap (8500 us >= 8000 + 2500 us < 8000).
        fc.record(8500u);
        fc.record(2500u);
        assert(fc.seq == 2u);
        // Mid-run odd-seq contention leaves prev* untouched and returns empty sample.
        fc.seq = 3u;
        auto torn = tr2.sample(fc, 120u, true);
        assert(torn.waits == 0u && torn.sumUs == 0u && torn.over8 == 0u);
        // Next consistent poll captures the full wrapped delta cleanly.
        fc.seq = 2u;
        auto full = tr2.sample(fc, 120u, true);
        assert(full.waits == 2u && full.sumUs == 11000u && full.over8 == 1u);
        assert(frameAvgUs(full) == 5500u);
    }

    // 4a-2. PR #102 window-boundary regressions via real FenceCompleteCounter + FenceTracker:
    //   (i) Upward bias: Wait 1 (33-37 ms, 4 ms) crosses into poll 2 + Wait 2 (54-58 ms, 4 ms)
    //       in poll 2 -> poll 2 sees 2 completions / 8000 us (avg 4000 us) -> stays L3 (NO false L6!).
    //   (ii) Downward bias: Wait 1 (38-45.4 ms, 7.4 ms) completes in poll 2 while Wait 2 starts
    //        at 71 ms (unfinished at 72 ms) -> poll 2 sees 1 completion / 7400 us -> boosts L6!
    {
        // (i) Upward bias replay (120 Hz, L3, busy=22%, 46 C, 36 ms polls)
        FenceCompleteCounter fc{};
        FenceTracker tr{};
        tr.seed(fc);
        Policy p{};
        uint64_t t = 100000ULL;
        // Poll 1 at t=36 ms: Wait 1 started at 33 ms (not yet complete) -> 0 completions
        auto f1 = tr.sample(fc, 120u, true);
        assert(f1.waits == 0u && f1.sumUs == 0u);
        auto d1 = p.step(3u, t, true, 22u, 255u, 460, true, false, f1);
        assert(d1.level == 3u && !p.frameBoosted);
        // Between poll 1 and poll 2: Wait 1 completes at 37 ms (4000 us) & Wait 2 completes at 58 ms (4000 us)
        fc.record(4000u);
        fc.record(4000u);
        // Poll 2 at t=72 ms: 2 completions, sum=8000 us -> avg=4000 us (< 5600 target) -> stays L3!
        t += 36000ULL;
        auto f2 = tr.sample(fc, 120u, true);
        assert(f2.waits == 2u && f2.sumUs == 8000u && f2.over8 == 0u && frameAvgUs(f2) == 4000u);
        auto d2 = p.step(d1.level, t, true, 22u, 255u, 460, true, false, f2);
        assert(d2.level == 3u && !p.frameBoosted && p.overBudgetUntilUs == 0ULL);
    }
    {
        // (ii) Downward bias replay (120 Hz, L3, busy=22%, 46 C, 36 ms polls)
        FenceCompleteCounter fc{};
        FenceTracker tr{};
        tr.seed(fc);
        Policy p{};
        uint64_t t = 100000ULL;
        // Poll 1 at t=36 ms: idle / 0 completions
        auto f1 = tr.sample(fc, 120u, true);
        auto d1 = p.step(3u, t, true, 22u, 255u, 460, true, false, f1);
        assert(d1.level == 3u);
        // Wait 1 (38-45.4 ms) completes with 7400 us; Wait 2 starts at 71 ms (unfinished at 72 ms -> not recorded).
        fc.record(7400u);
        t += 36000ULL;
        auto f2 = tr.sample(fc, 120u, true);
        assert(f2.waits == 1u && f2.sumUs == 7400u && f2.over8 == 0u && frameAvgUs(f2) == 7400u);
        auto d2 = p.step(d1.level, t, true, 22u, 255u, 460, true, false, f2);
        assert(d2.level == 6u && d2.reason == Demand && p.frameBoosted);
    }

    // 4b. swiftui_settings (#233 reproduction): L3 500 MHz, busy=20%, 40 ms frame spacing
    //     straddling 36 ms polls, 9.41 ms / over8=1 -> climbs to L6 and holds rock-solid without deaf.
    {
        Policy p{};
        unsigned lv = 3u;
        uint64_t t = 100000ULL;
        auto d0 = p.step(lv, t, true, 20u, 255u, 480, true, false, {1u, 9410u, 1u, 120u, true});
        assert(d0.level == 6u && d0.reason == Demand && p.frameBoosted);
        lv = d0.level;
        // 40 consecutive polls (~1.44 s): alternating inter-frame gap (!submitted, 0 waits)
        // and completed 7.35 ms frame at L6 (~20% busy) must NEVER drop below L6 or fire deaf!
        for (unsigned i = 1; i <= 40; ++i) {
            t += 36000ULL;
            const bool frameTick = (i % 2 == 0);
            FrameSample fs = frameTick ? FrameSample{1u, 7350u, 0u, 120u, true}
                                       : FrameSample{0u, 0u, 0u, 120u, true};
            auto d = p.step(lv, t, frameTick, 20u, 255u, 480, true, false, fs);
            assert(d.level == 6u && p.deafUntilUs == 0ULL);
            lv = d.level;
        }
        // True idle (>= idleUs without submit) returns cleanly to L1 and clears lastFrameUs.
        auto quiet = p.step(lv, t + idleUs, false, 0u, 255u, 480, true, false, {0u, 0u, 0u, 120u, true});
        assert(quiet.level == floorLevel && quiet.reason == Quiet && p.lastFrameUs == 0u);
    }

    // 4c. finder_like (#233 reproduction): L2 410 MHz, busy=22%, 6.87 ms -> climbs to L5/L6,
    //     then predictive step-down hysteresis stabilizes at L5 (606 MHz) with 0 sawtooth!
    {
        Policy p{};
        unsigned lv = 2u;
        uint64_t t = 100000ULL;
        auto d0 = p.step(lv, t, true, 22u, 255u, 470, true, false, {1u, 6870u, 1u, 120u, true});
        assert(d0.level == 6u);
        lv = d0.level;
        // At L6 (640 MHz), 6.87ms * (410/640) = 4.40 ms -> after 320 ms hold expires, steps L6 -> L5
        // where 4.40ms * (640/606) = 4.65 ms (which at L4=547 MHz would be 5.15 ms > 4.80 ms downUs).
        unsigned changes = 0u;
        for (unsigned i = 1; i <= 50; ++i) {
            t += 36000ULL;
            const uint32_t fUs = (lv == 6u) ? 4400u : 4650u;
            auto d = p.step(lv, t, true, 22u, 255u, 470, true, false, {1u, fUs, 0u, 120u, true});
            if (d.level != lv) ++changes;
            lv = d.level;
        }
        assert(lv == 5u && changes == 1u); // single clean 6 -> 5 step, ZERO 5<->4<->3 sawtooth!
    }

    // 4d. glass control (#233): light 120 Hz frames (2.58 ms, over8=0, busy=15%) step down cleanly!
    {
        Policy p{};
        unsigned lv = 6u;
        uint64_t t = 100000ULL;
        for (unsigned i = 1; i <= 25; ++i) {
            t += 36000ULL;
            auto d = p.step(lv, t, true, 15u, 255u, 470, true, false, {2u, 5160u, 0u, 120u, true});
            lv = d.level;
        }
        assert(lv == 2u); // stepped 6 -> 5 -> 4 -> 3 -> 2 without over-boosting
    }

    // 4e. Idle blinking cursor (500 ms > idleUs, busy=3%, 400 us frame, input=false):
    //     must NEVER bounce to L4 (547 MHz); wakes only to L2 and settles cleanly to L1.
    {
        Policy p{};
        unsigned lv = floorLevel;
        uint64_t t = 100000ULL;
        for (unsigned blink = 0; blink < 10; ++blink) {
            t += 500000ULL;
            auto q = p.step(lv, t - 50000ULL, false, 0u, 255u, 460, true, false, {0u, 0u, 0u, 120u, true});
            assert(q.level == floorLevel && q.reason == Quiet);
            auto w = p.step(q.level, t, true, 3u, 255u, 460, true, false, {1u, 400u, 0u, 120u, true});
            assert(w.level == 2u && !p.frameBoosted);
            lv = w.level;
        }
    }

    // 4f. P0-B3 input floor trim:
    //   (i) Default L1 (270 MHz): light cursor glide (input=true, 10% busy, 1.5 ms frame)
    //       MUST NOT pin L4 (547 MHz) for 380 ms; settles to L1 and stays L1 while input continues,
    //       while a real heavy frame (7.4 ms) STILL boosts immediately to L6 via FenceTracker!
    //   (ii) Tuned L2 (410 MHz): brief 80 ms cold-wake hold, then decays cleanly to L1.
    //   (iii) Tuned L4 (547 MHz): legacy 380 ms hold preserved for live A/B comparison.
    {
        static_assert(kInteractiveFloorLv == floorLevel, "P0-B3 default input floor must be L1 (270 MHz)");
        Policy p{};
        uint64_t t = 100000ULL;
        auto d0 = p.step(floorLevel, t, true, 10u, 255u, 460, true, true, {1u, 1500u, 0u, 120u, true});
        assert(d0.level == 2u && !p.frameBoosted && p.inputHoldUntilUs == 0ULL);
        unsigned lv = d0.level;
        // 3 consecutive light cursor frames decay 2 -> 1 even with input=true, and stay at L1!
        for (unsigned i = 1; i <= 10; ++i) {
            t += 36000ULL;
            auto d = p.step(lv, t, true, 10u, 255u, 460, true, true, {1u, 1500u, 0u, 120u, true});
            lv = d.level;
        }
        assert(lv == floorLevel && p.settledLow);
        // Real heavy drag/scroll frame immediately boosts L1 -> L6 via FenceTracker!
        t += 36000ULL;
        auto heavy = p.step(lv, t, true, 18u, 255u, 460, true, true, {1u, 7400u, 0u, 120u, true});
        assert(heavy.level == 6u && heavy.reason == Demand && p.frameBoosted);

        // Tuned L2 brief 80 ms hold (live A/B option)
        Policy p2{};
        p2.setInputFloorLevel(2u);
        uint64_t t2 = 100000ULL;
        auto b0 = p2.step(floorLevel, t2, true, 10u, 255u, 460, true, true, {0u, 0u, 0u, 120u, true});
        assert(b0.level == 2u && p2.inputHoldUntilUs == t2 + kInputFloorHoldUs);
        assert(kInputFloorHoldUs == 80000ULL);
        unsigned lv2 = b0.level;
        // Held within 80 ms (36 ms, 72 ms), decays cleanly to L1 once 80 ms expires!
        for (unsigned i = 1; i <= 2; ++i) {
            t2 += 36000ULL;
            auto d = p2.step(lv2, t2, true, 10u, 255u, 460, true, false, {1u, 1500u, 0u, 120u, true});
            assert(d.level == 2u);
            lv2 = d.level;
        }
        for (unsigned i = 1; i <= 5; ++i) {
            t2 += 36000ULL;
            lv2 = p2.step(lv2, t2, true, 10u, 255u, 460, true, false, {1u, 1500u, 0u, 120u, true}).level;
        }
        assert(lv2 == floorLevel);

        // Tuned L4 legacy 380 ms hold (live A/B baseline)
        Policy p4{};
        p4.setInputFloorLevel(4u);
        uint64_t t4 = 100000ULL;
        auto l0 = p4.step(floorLevel, t4, true, 10u, 255u, 460, true, true, {0u, 0u, 0u, 120u, true});
        assert(l0.level == 4u && p4.frameBoosted && p4.inputHoldUntilUs == t4 + kLegacyInputFloorHoldUs);
        unsigned lv4 = l0.level;
        for (unsigned i = 1; i <= 9; ++i) {
            t4 += 36000ULL;
            auto d = p4.step(lv4, t4, true, 10u, 255u, 460, true, false, {1u, 1500u, 0u, 120u, true});
            assert(d.level == 4u);
            lv4 = d.level;
        }
        for (unsigned i = 1; i <= 20; ++i) {
            t4 += 36000ULL;
            lv4 = p4.step(lv4, t4, true, 10u, 255u, 460, true, false, {1u, 1500u, 0u, 120u, true}).level;
        }
        assert(lv4 == floorLevel);
    }

    // 4g. 60 Hz mode: 8.5 ms frame with over8=1 MUST NOT trigger 120 Hz boost,
    //     while 11.5 ms boosts L5 and 15.0 ms boosts L6.
    {
        Policy p{};
        uint64_t t = 100000ULL;
        auto ok60 = p.step(2u, t, true, 15u, 255u, 460, true, false, {1u, 8500u, 1u, 60u, true});
        assert(ok60.level == 2u && !p.frameBoosted);
        auto heavy60 = p.step(2u, t + 36000ULL, true, 15u, 255u, 460, true, false, {1u, 11500u, 1u, 60u, true});
        assert(heavy60.level == 5u && p.frameBoosted);
        auto miss60 = p.step(5u, t + 72000ULL, true, 15u, 255u, 460, true, false, {1u, 15000u, 1u, 60u, true});
        assert(miss60.level == 6u && p.frameBoosted);
    }

    // 4h. Non-GPU-bound stall deaf backoff (8 polls at L6 with busy=5% & 18 ms wait -> 1 s backoff).
    {
        Policy p{};
        unsigned lv = 6u;
        uint64_t t = 100000ULL;
        for (unsigned i = 1; i <= 7; ++i) {
            t += 36000ULL;
            auto d = p.step(lv, t, true, 5u, 255u, 470, true, false, {1u, 18000u, 1u, 120u, true});
            assert(d.level == 6u && p.deafUntilUs == 0ULL);
            lv = d.level;
        }
        // 8th stalled poll arms 1.0 s deaf backoff and releases overBudget hold
        t += 36000ULL;
        auto trig = p.step(lv, t, true, 5u, 255u, 470, true, false, {1u, 18000u, 1u, 120u, true});
        assert(p.deafUntilUs == t + kDeafBackoffUs);
        lv = trig.level;
        // During deaf window, GPU steps down cleanly via busyPct=5% instead of pinning L6!
        for (unsigned i = 1; i <= 15; ++i) {
            t += 36000ULL;
            auto d = p.step(lv, t, true, 5u, 255u, 470, true, false, {1u, 18000u, 1u, 120u, true});
            lv = d.level;
        }
        assert(lv < 6u && lv <= 2u);
        // After 1.0 s deaf backoff expires, real GPU work can boost again cleanly.
        t += kDeafBackoffUs;
        auto rearmed = p.step(lv, t, true, 25u, 255u, 470, true, false, {1u, 9000u, 1u, 120u, true});
        assert(rearmed.level == 6u);
    }

    // 4h-2. PR #102 non-consecutive deafStreak regression: alternating 18 ms slow waits with
    //       healthy no-wait polls (haveFrame=false, busy=90%) at L6 for 20 rounds must reset
    //       deafStreak on every no-wait poll and NEVER trip the 1.0 s deaf backoff!
    {
        Policy p{};
        unsigned lv = 6u;
        uint64_t t = 100000ULL;
        for (unsigned round = 0; round < 20; ++round) {
            t += 36000ULL;
            auto slow = p.step(lv, t, true, 5u, 255u, 470, true, false, {1u, 18000u, 1u, 120u, true});
            assert(slow.level == 6u && p.deafStreak == 1u && p.deafUntilUs == 0ULL);
            lv = slow.level;
            t += 36000ULL;
            auto healthy = p.step(lv, t, true, 90u, 255u, 470, true, false, {0u, 0u, 0u, 120u, true});
            assert(healthy.level == 6u && p.deafStreak == 0u && p.deafUntilUs == 0ULL);
            lv = healthy.level;
        }
    }

    // 4h-3. P0-B3 strengthened GiveUpNs=1s backoff:
    //   (i) 120 Hz CPU-bound 9.0 ms deadline miss (< 12 ms legacy threshold, busy=6%) at L6
    //       cleanly triggers 1.0 s deaf backoff on 8th consecutive poll and decays L6 -> L1/L2!
    //   (ii) Same under LPM (softCap=L3): 8 consecutive CPU-bound polls at L3 trigger deaf
    //        backoff and release L3 -> L1 instead of pinning L3 forever!
    {
        Policy p{};
        unsigned lv = 6u;
        uint64_t t = 100000ULL;
        for (unsigned i = 1; i <= 7; ++i) {
            t += 36000ULL;
            auto d = p.step(lv, t, true, 6u, 255u, 470, true, false, {1u, 9000u, 1u, 120u, true});
            assert(d.level == 6u && p.deafUntilUs == 0ULL);
            lv = d.level;
        }
        t += 36000ULL;
        lv = p.step(lv, t, true, 6u, 255u, 470, true, false, {1u, 9000u, 1u, 120u, true}).level;
        assert(p.deafUntilUs == t + kDeafBackoffUs);
        for (unsigned i = 1; i <= 15; ++i) {
            t += 36000ULL;
            lv = p.step(lv, t, true, 6u, 255u, 470, true, false, {1u, 9000u, 1u, 120u, true}).level;
        }
        assert(lv <= 2u);

        Policy pLpm{};
        unsigned lvLpm = kLowPowerMaxLevel;
        uint64_t tLpm = 100000ULL;
        for (unsigned i = 1; i <= 7; ++i) {
            tLpm += 36000ULL;
            auto d = clampDecisionForLowPower(
                pLpm.step(lvLpm, tLpm, true, 6u, 255u, 470, true, false,
                          {1u, 9000u, 1u, 120u, true}, kLowPowerMaxLevel),
                true);
            assert(d.level == kLowPowerMaxLevel && pLpm.deafUntilUs == 0ULL);
            lvLpm = d.level;
        }
        tLpm += 36000ULL;
        lvLpm = clampDecisionForLowPower(
            pLpm.step(lvLpm, tLpm, true, 6u, 255u, 470, true, false,
                      {1u, 9000u, 1u, 120u, true}, kLowPowerMaxLevel),
            true).level;
        assert(pLpm.deafUntilUs == tLpm + kDeafBackoffUs);
        for (unsigned i = 1; i <= 10; ++i) {
            tLpm += 36000ULL;
            lvLpm = clampDecisionForLowPower(
                pLpm.step(lvLpm, tLpm, true, 6u, 255u, 470, true, false,
                          {1u, 9000u, 1u, 120u, true}, kLowPowerMaxLevel),
                true).level;
        }
        assert(lvLpm == floorLevel);
    }

    // 4i. Thermal wall ABSOLUTE priority over frame-budget + inputHold!
    {
        Policy p{};
        const FrameSample hotFrame{1u, 15000u, 1u, 120u, true};
        auto w1 = p.step(2u, 100000ULL, true, 30u, 255u, warm, true, true, hotFrame);
        assert(w1.level == 4u && w1.reason == Warm);
        auto w2 = p.step(4u, 136000ULL, true, 30u, 255u, warmMid, true, true, hotFrame);
        assert(w2.level == 3u && w2.reason == Warm);
        auto w2Hold = p.step(3u, 172000ULL, true, 30u, 255u, warmMid, true, true, hotFrame);
        assert(w2Hold.level == 3u && !p.frameBoosted);
        auto w3 = p.step(3u, 208000ULL, true, 30u, 255u, hot, true, true, hotFrame);
        assert(w3.level == floorLevel && w3.reason == Cooling);
    }

    // 4j. Completion on !submitted poll from settledLow at L1 + gk-dcvs-frame=0 rollback + edge guards.
    {
        Policy p{};
        p.lastDemand = 100000ULL;
        p.settledLow = true;
        auto midDone = p.step(floorLevel, 136000ULL, false, 10u, 255u, 460, true, false, {1u, 9000u, 1u, 120u, true});
        assert(midDone.level == 6u && midDone.reason == Demand && !p.settledLow && p.frameBoosted);
        // Rollback (frame.enabled == false): heavy frame ignored, identical to legacy busy-only policy.
        Policy off{};
        auto r = off.step(2u, 100000ULL, true, 20u, 255u, 460, true, false, {1u, 12000u, 1u, 120u, false});
        assert(r.level == 2u && !off.frameBoosted && off.lastFrameUs == 0u);
        // Out-of-range level and UINT64_MAX timestamp saturation safety.
        Policy sat{};
        auto s0 = sat.step(0u, UINT64_MAX - 10ULL, true, 20u, 255u, 460, true, true, {1u, 9000u, 1u, 120u, true});
        assert(s0.level == 6u && sat.overBudgetUntilUs == UINT64_MAX && sat.inputHoldUntilUs == 0ULL);
        sat.setInputFloorLevel(4u);
        auto s1 = sat.step(0u, UINT64_MAX - 10ULL, true, 20u, 255u, 460, true, true, {1u, 9000u, 1u, 120u, true});
        assert(s1.level == 6u && sat.overBudgetUntilUs == UINT64_MAX && sat.inputHoldUntilUs == UINT64_MAX);
        auto s2 = sat.step(99u, UINT64_MAX, true, 20u, 255u, 460, true, false, {1u, 9000u, 1u, 120u, true});
        assert(s2.level == 6u);
    }

    // 5. Low Power Mode soft ceiling (kLowPowerMaxLevel = L3 = 500 MHz):
    //    - Heavy load clamped to L3 when LPM ON; immediate L6 -> L3 drop even on Hold;
    //    - LPM OFF immediately restores full L5/L6 climb;
    //    - Stricter thermal walls (WarmMid 62.5 C -> L3, Cooling 65.0 C -> L1), Quiet, and Invalid
    //      are strictly preserved (LPM never raises floorLevel);
    //    - Defensive cap bounds prevent Level 0 or >6;
    //    - Frame-budget + interactive boosts are strictly capped to L3 under LPM ON
    //      and restore L6 immediately when LPM turns OFF.
    {
        static_assert(kLowPowerMaxLevel == 3u, "LPM GPU ceiling must be L3 (500 MHz SVS_L1)");
        Policy lpm{};
        uint64_t t = 50000ULL;
        // Heavy load with LPM ON clamps promotion to L3 (500 MHz).
        auto d1 = clampDecisionForLowPower(lpm.step(floorLevel, t, true, 90, 255, 450, true), true);
        assert(d1.level == kLowPowerMaxLevel);
        t += 36000ULL;
        auto d2 = clampDecisionForLowPower(lpm.step(d1.level, t, true, 95, 255, 450, true), true);
        assert(d2.level == kLowPowerMaxLevel);
        // LPM OFF immediately releases L3 -> L5 -> L6 under sustained load.
        t += 36000ULL;
        auto d3 = clampDecisionForLowPower(lpm.step(d2.level, t, true, 95, 255, 450, true), false);
        assert(d3.level == 5u);
        t += 36000ULL;
        auto d4 = clampDecisionForLowPower(lpm.step(d3.level, t, true, 95, 255, 450, true), false);
        assert(d4.level == 6u);
        // Toggling LPM ON while busy at L6 (even on Hold without a new submit) clamps 6 -> 3 immediately.
        t += 36000ULL;
        auto dHold = clampDecisionForLowPower(lpm.step(6u, t, false, 95, 255, 450, true), true);
        assert(dHold.level == kLowPowerMaxLevel && dHold.reason == Hold);
        // Thermal caps remain strictly authoritative under LPM:
        // Warm (60.0 C) -> L3 (tighter than L4); WarmMid (62.5 C) -> L3 Warm; Hot (65.0 C) -> L1 Cooling.
        t += 36000ULL;
        auto dWarm = clampDecisionForLowPower(lpm.step(4u, t, true, 95, 255, warm, true), true);
        assert(dWarm.level == kLowPowerMaxLevel);
        t += 36000ULL;
        auto dMid = clampDecisionForLowPower(lpm.step(3u, t, true, 95, 255, warmMid, true), true);
        assert(dMid.level == 3u && dMid.reason == Warm);
        t += 36000ULL;
        auto dHot = clampDecisionForLowPower(lpm.step(3u, t, true, 95, 255, hot, true), true);
        assert(dHot.level == floorLevel && dHot.reason == Cooling);
        // Invalid & Quiet remain at floorLevel (1), never raised.
        assert(clampDecisionForLowPower({floorLevel, Invalid}, true).level == floorLevel);
        assert(clampDecisionForLowPower({floorLevel, Quiet}, true).level == floorLevel);
        assert(clampDecisionForLowPower({2u, Load}, true).level == 2u);
        // Defensive bounds: cap=0 never emits Level 0 (off); cap>6 stays <=6.
        assert(clampDecisionForLowPower({6u, Load}, true, 0u).level == floorLevel);
        assert(clampDecisionForLowPower({6u, Load}, true, 99u).level == 6u);

        // Frame-budget (9 ms 120 Hz over-budget + interactive drag) vs LPM:
        // LPM ON caps boost strictly to L3; LPM OFF immediately restores L6; Cooling/Quiet still L1.
        Policy fbLpm{};
        uint64_t ft = 100000ULL;
        const FrameSample over9{1u, 9000u, 1u, 120u, true};
        auto capped = clampDecisionForLowPower(
            fbLpm.step(2u, ft, true, 20u, 255u, 460, true, true, over9), true);
        assert(capped.level == kLowPowerMaxLevel);
        ft += 36000ULL;
        auto restored = clampDecisionForLowPower(
            fbLpm.step(capped.level, ft, true, 20u, 255u, 460, true, false, over9), false);
        assert(restored.level == 6u && restored.reason == Demand);
        ft += 36000ULL;
        auto cooled = clampDecisionForLowPower(
            fbLpm.step(restored.level, ft, true, 20u, 255u, hot, true, true, over9), true);
        assert(cooled.level == floorLevel && cooled.reason == Cooling);
        auto quieted = clampDecisionForLowPower(
            fbLpm.step(3u, ft + idleUs, false, 0u, 255u, 460, true, false, {0u, 0u, 0u, 120u, true}), true);
        assert(quieted.level == floorLevel && quieted.reason == Quiet);
    }

    std::puts("PASS A690 DCVS counters, switch retirement, thermal limits, frame-budget solver and LPM cap");
}
