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
    assert(policy.step(4,150000,true,35,255,410,true).level==5);
    assert(policy.step(5,200000,true,75,255,410,true).level==6);
    assert(policy.step(6,250000,true,75,255,warm,true).level==4);
    assert(policy.step(4,300000,true,75,255,hot,true).level==1);
    assert(policy.step(1,350000,true,75,255,cool+1,true).level==1);
    assert(policy.step(1,400000,true,75,255,cool,true).level==5);
    assert(policy.step(5,450000,true,75,254,420,true).reason==Invalid);
    assert(policy.step(4,500000,true,75,255,420,false).level==1);
    assert(policy.step(1,510000,true,60,255,420,true).reason==Cooling);
    assert(policy.step(1,530000,true,60,255,420,true).reason==Cooling);
    assert(policy.step(1,550000,true,60,255,420,true).level==5);
    assert(policy.step(5,550000+idleUs,false,75,255,420,true).level==1);

    Policy burst{};
    uint64_t now=0;
    unsigned level=1;
    auto tick=[&](unsigned busy, bool demand=true, int temp=410) {
        now+=50000;
        level=burst.step(level,now,demand,busy,255,temp,true).level;
        return level;
    };
    assert(tick(10)==4 && tick(60)==6);
    assert(tick(44)==6 && tick(44)==6 && tick(45)==6);
    assert(tick(10)==6 && tick(10)==6 && tick(10)==5);
    assert(tick(19)==5 && tick(19)==5 && tick(20)==5);
    assert(tick(0)==5 && tick(0)==5 && tick(0)==4);
    assert(tick(70)==6 && tick(0)==6 && tick(0)==6);
    assert(tick(0,false)==5 && tick(0)==5);
    assert(tick(0,false)==5 && tick(0)==4);
    assert(tick(70)==6 && tick(0,false)==6);
    assert(tick(0,false,warm)==4 && tick(95,true,warm)==4);
    assert(tick(95,true,hot)==1 && tick(95,true,cool+1)==1);
    assert(tick(95,false,cool)==1 && tick(95)==5 && tick(95)==6);
    assert(burst.step(level,now+idleUs-1,false,99,255,410,true).level==6);
    assert(burst.step(level,now+idleUs,false,99,255,410,true).level==1);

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

    std::puts("PASS A690 DCVS counters, switch retirement and thermal limits");
}
