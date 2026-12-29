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
    // Guard aging: once prev + sleep would exceed maxDt (450 ms), disarm early wake.
    ReadingWindow aged{};
    aged.record({{960000, 1000000, 100000, 10, 10}, 100000}, true);
    aged.record({{8640000, 9000000, 200000, 10, 12}, 500000}, true);
    assert(aged.cur.us - aged.prev.us == 400000);
    assert(aged.canEarlyWake(50000, true));
    assert(!aged.canEarlyWake(51000, true));
    aged.reset();
    assert(!aged.canEarlyWake(50000, true) && aged.reference(600000, true) == nullptr);
    assert(pollIntervalMs(true, floorLevel, 0) == 50);
    assert(pollIntervalMs(true, 4, 0) == 36);
    assert(pollIntervalMs(true, 6, 3) == 200);
    assert(pollIntervalMs(false, floorLevel, 0) == 25);
    assert(pollIntervalMs(false, 4, 0) == 16);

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

    std::puts("PASS A690 DCVS counters, switch retirement and thermal limits");
}
