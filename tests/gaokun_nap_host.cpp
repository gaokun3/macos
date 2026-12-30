// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunNap.h"
#include "GaokunSleepDrain.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>

using N = GaokunNap;
using D = GaokunSleepDrain;

struct Clock {
    uint64_t now=100;
    bool ready() const { return true; }
    uint64_t us() const { return now; }
    void wait() { now+=2000; }
};

static void observed(N &nap,D &d,Clock &c,bool ok) {
    assert(d.requestFlush(c) && !d.idle());
    d.acceptBlock();
    assert(d.beginFlush(c));
    if (ok) nap.flushed();
    const auto result=d.endFlush(c,ok);
    assert(result==(ok ? D::Quiet : D::Failed));
    if (result==D::Quiet) assert(nap.prepare(c.us()));
    assert(!d.idle());
    d.complete(ok);
}

int main() {
    Clock c;
    N n{};
    D d{};
    assert(d.idle() && n.phase(0)==N::Idle);
    assert(!n.arm(1) && !n.queue(2) && !n.enter(3,true));
    assert(!n.prepare(UINT64_MAX));
    n.writeStarted();
    assert(!n.prepare(4));
    observed(n,d,c,true);
    assert(d.idle() && !n.dirty() && !n.allows(c.now,true,false));
    n.writeStarted();
    n.flushed();
    assert(!n.arm(c.now));
    observed(n,d,c,true);
    assert(n.phase(c.now+2999999)==N::Prepared);
    assert(n.phase(c.now+3000000)==N::Expired && !n.arm(c.now+3000000));
    c.now+=3000000;
    observed(n,d,c,true);
    assert(n.arm(c.now) && !n.arm(c.now));
    assert(!n.allows(c.now,false,false) && !n.allows(c.now,true,true));
    assert(n.allows(c.now+4999999,true,false));
    assert(!n.queue(c.now+5000000) && !n.prepare(c.now+5000001));
    N failed{};
    D broken{};
    failed.writeStarted();
    observed(failed,broken,c,false);
    assert(failed.dirty() && broken.failed() && !broken.idle() && !failed.arm(c.now));
    N stale{};
    assert(!stale.continueSleep(0));
    assert(stale.prepare(1) && stale.arm(2) && stale.queue(3));
    assert(!stale.continueSleep(30000003) && !stale.enter(30000003,true));
    for (int scenario=0;scenario<6;++scenario) {
        N a{};
        D io{};
        assert(a.prepare(1) && a.arm(2));
        a.writeStarted();
        assert(!a.queue(3));
        a.flushed();
        std::atomic<unsigned> accepted{0};
        auto submit=[&]{ if (a.queue(4)) ++accepted; };
        std::thread t(submit);
        submit();
        t.join();
        assert(accepted==1 && !a.allows(5,true,false) && !a.allows(5,false,true));
        assert(a.allows(5,true,true) && !a.allows(30000004,true,true));
        assert(!a.enter(6,true));
        std::atomic<unsigned> forwards{0};
        auto follow=[&]{ if (a.continueSleep(7)) ++forwards; };
        std::thread f(follow);
        follow();
        f.join();
        assert(forwards==1 && !a.continueSleep(8) && !a.queue(8));
        assert(a.allows(8,true,true) && !a.allows(8,true,false) && !a.allows(8,false,true));
        assert(a.phase(30000003)==N::Continuing && a.phase(30000004)==N::Expired);
        if (scenario==1 || scenario==5) a.writeStarted();
        if (scenario==2) io.startLog();
        if (scenario==3) io.acceptBlock();
        if (scenario==5) a.flushed();
        const bool pass=scenario==0 || scenario==5;
        assert(a.enter(scenario==4?30000004:30000003,io.idle())==pass);
        assert(!a.enter(30000005,true));
        a.finish();
        assert(a.phase(30000006)==(pass?N::Returned:N::Rejected));
        assert(!a.prepare(30000007) && !a.arm(30000008) && !a.queue(30000009));
    }
    N native{};
    for (unsigned i=1;i<=1000;i++) {
        assert(native.prepare(1));
        native.cancelPreparation();
        assert(!native.arm(2));
        assert(native.prepare(3) && native.arm(4));
        native.cancelPreparation();
        assert(!native.queue(5));
        assert(native.prepare(6) && native.arm(7) && native.queue(8));
        native.cancelPreparation();
        assert(native.continueSleep(9) && native.enter(10,true));
        native.finish();
        assert(!native.recycle(UINT32_MAX/8,[]{return true;},true));
        assert(native.recycle(i,[]{return true;},true));
    }
    N repeat{};
    assert(!repeat.recycle(1,[]{return true;}));
    for (unsigned cycle=0; cycle<3; ++cycle) {
        assert(repeat.previous()==cycle && repeat.phase(0)==N::Idle);
        assert(!repeat.arm(1) && !repeat.queue(1));
        repeat.flushed();
        assert(repeat.prepare(1) && repeat.arm(2) && repeat.queue(3));
        assert(repeat.continueSleep(4) && repeat.enter(5,true));
        assert(!repeat.recycle(cycle+1,[]{return true;}));
        repeat.finish();
        repeat.writeStarted();
        assert(!repeat.recycle(0,[]{return true;}));
        assert(!repeat.recycle(cycle+2,[]{return true;}));
        assert(!repeat.recycle(cycle+1,[]{return false;}));
        assert(repeat.phase(0)==N::Returned);
        std::atomic<unsigned> wins{0}, checks{0};
        auto retire=[&]{
            if (repeat.recycle(cycle+1,[&]{ ++checks; return true; })) ++wins;
        };
        std::thread contender(retire);
        retire();
        contender.join();
        assert(wins==(cycle<2) && checks==wins);
        assert(repeat.dirty() && !repeat.prepare(6));
    }
    assert(repeat.phase(0)==N::Returned && repeat.previous()==2);
    puts("PASS three independent cycles, preserved write tracking and single retirement");
    puts("PASS timed sleep admission, competing requests, expiry and final I/O check");
}
