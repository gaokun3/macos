// SPDX-License-Identifier: BSD-2-Clause-Patent
// osfmk/kern/queue.h is already in scope when the board driver is built.
#define enqueue(queue, elt) enqueue_tail(queue, elt)
#include "GaokunSleepIo.h"
#undef enqueue
#include <atomic>
#include <cassert>
#include <cstdio>
#include <thread>
#include <initializer_list>

using D = GaokunSleepDrain;

template<class Callback> struct Clock {
    Callback callback;
    uint64_t now = 0;
    bool online = true;
    bool ready() const { return online; }
    uint64_t us() const { return now; }
    void wait() { now += 2000; callback(*this); }
};

template<class Callback> static D::Result run(D &gate, Callback callback) {
    Clock<Callback> c{callback};
    const auto result = gate.probe(c);
    assert(!gate.running());
    return result;
}

struct PauseClock {
    D &gate;
    enum Scenario { Normal, Enqueue, Stalled, Preempt, Urgent, Disconnect, OldWork, Error, Late } scenario;
    uint64_t now = 100000;
    unsigned waits = 0;
    bool online = true;
    uint64_t us() const { return now; }
    bool ready() const { return online; }
    void waitOne() {
        ++waits;
        if (scenario == OldWork && waits == 1) gate.complete(true);
        if (scenario == OldWork && waits == 2) gate.endLog(true);
        if (scenario == Error && waits == 1) gate.complete(false);
        if (scenario != Stalled) now += 1000;
    }
    void wait() {
        assert(gate.armed());
        assert(!gate.blocks() && !gate.logging());
        assert(gate.pauseProbe(*this) == D::Busy);
        assert(gate.probe(*this) == D::Busy);
        if (scenario == Urgent) {
            gate.startLog();
            assert(!gate.armed() && gate.logging());
            gate.endLog(true);
        } else if (scenario == Enqueue || scenario == Stalled || scenario == Preempt) {
            assert(gate.deferPeriodic(*this));
            gate.acceptBlock();
            gate.acceptBlock();
            gate.beforeDispatch(*this);
            assert(waits == 2);
            assert(!gate.armed() || !gate.deferPeriodic(*this));
            gate.complete(true);
            gate.beforeDispatch(*this);
            assert(waits == 2);
            gate.complete(true);
        }
        if (scenario == Preempt) now += 30000;
        if (scenario == Late) {
            now += 2100;
            gate.acceptBlock();
            gate.beforeDispatch(*this);
            assert(!waits);
            gate.complete(true);
        }
        if (scenario == Disconnect) online = false;
        now += 2000;
    }
};
static void pauseTests() {
    for (auto scenario : {PauseClock::Normal, PauseClock::Enqueue, PauseClock::Stalled,
            PauseClock::Preempt, PauseClock::Urgent, PauseClock::Disconnect, PauseClock::OldWork,
            PauseClock::Error, PauseClock::Late}) {
        D d = {};
        PauseClock c{d,scenario};
        if (scenario == PauseClock::OldWork) { d.acceptBlock(); d.startLog(); }
        if (scenario == PauseClock::Error) d.acceptBlock();
        const auto result=d.pauseProbe(c);
        assert(!d.running() && !d.armed() && !d.logging() && !d.blocks());
        assert(d.delayed() == d.resumed());
        assert(d.pauseTotal(result) == 1);
        if (scenario == PauseClock::Error) assert(result==D::Failed && d.failed());
        else if (scenario == PauseClock::Preempt) assert(result==D::Timeout && d.resumed()==1);
        else if (scenario == PauseClock::Disconnect) assert(result==D::Offline);
        else if (scenario == PauseClock::Urgent || scenario == PauseClock::Stalled)
            assert(result==D::Interrupted);
        else assert(result==D::Quiet);
        if (scenario == PauseClock::Enqueue) assert(d.resumed()==1 && d.deferred()==1);
        if (scenario == PauseClock::OldWork) assert(c.waits==2);
        if (!d.failed()) {
            PauseClock retry{d,PauseClock::Normal};
            assert(d.pauseProbe(retry)==D::Quiet);
        }
    }
    D d = {};
    d.acceptBlock();
    PauseClock c{d,PauseClock::Stalled};
    assert(d.pauseProbe(c) == D::Timeout && c.waits == 20);
    assert(!d.armed() && !d.running() && d.blocks() == 1);
    d.complete(true);
    puts("PASS bounded pause, FIFO dispatch, journal priority, stalled clock and recovery");
}

static void flushTests() {
    for (unsigned i=0; i<12; ++i) {
        D d={};
        unsigned waits=0;
        auto action=[&](auto &clock) {
            ++waits;
            assert(d.armed() && d.running() && d.blocks()==1);
            if(i==1) d.acceptBlock();
            if(i==2) { d.startLog(); d.endLog(true); }
            if(i==3) clock.online=false;
            if(i==4) clock.now+=22000;
        };
        Clock<decltype(action)> c{action};
        assert(!d.beginFlush(c));
        assert(d.requestFlush(c) && !d.requestFlush(c));
        if(i==5) c.now+=3000000;
        if(i==6) c.online=false;
        if(i==7) d.startLog();
        if(i==8) d.acceptBlock();
        d.acceptBlock();
        const bool claimed=d.beginFlush(c);
        assert(claimed==(i<5 || i>=9));
        if(i==7) d.endLog(true);
        if(claimed) {
            assert(!d.beginFlush(c) && !d.requestFlush(c));
            assert(d.running() && !d.armed());
            if(i==9) { d.startLog(); d.endLog(true); }
            if(i==10) { d.acceptBlock(); d.complete(true); }
            d.endFlush(c,i!=11);
        }
        assert(!d.flushTicket() && !d.armed() && !d.running());
        assert(d.flushed()==unsigned(claimed && i!=11));
        assert(waits==unsigned(i<5));
        const D::Result results[]={D::Quiet,D::Interrupted,D::Interrupted,D::Offline,D::Timeout,
            D::Timeout,D::Offline,D::Busy,D::Busy,D::Interrupted,D::Interrupted,D::Failed};
        assert(d.flushTotal(results[i])==1);
        d.complete(i!=11);
        if(i==1 || i==8) d.complete(true);
        assert(d.failed()==(i==11) && !d.blocks() && !d.logging());
        c.online=true;
        assert(d.requestFlush(c)==(i!=11));
        if (i==0) {
            c.now+=3000001;
            assert(d.requestFlush(c) && d.flushTotal(D::Timeout)==1);
        }
    }
    puts("PASS NVMe flush, overlap, revocation, failure and expiry");
}
int main() {
    D shared{};
    assert(shared.beginAdmin() && !shared.beginAdmin());
    assert(!shared.beginNap() && shared.adminActive());
    shared.endAdmin();
    assert(shared.beginNap() && !shared.beginAdmin() && !shared.beginNap());
    shared.endNap(false);
    assert(shared.idle() && !shared.cleanNaps() && !shared.interruptedNaps());
    assert(shared.beginNap());
    shared.endNap(true);
    shared.endNap(true);
    assert(shared.cleanNaps()==1 && shared.idle());
    assert(shared.beginNap());
    shared.acceptBlock();
    shared.complete(true);
    shared.endNap(true);
    assert(shared.idle() && shared.interruptedNaps()==1);
    assert(shared.beginNap());
    shared.startLog();
    shared.endNap(true);
    assert(shared.logging() && shared.interruptedNaps()==2);
    shared.endLog(true);
    assert(shared.idle() && shared.beginAdmin());
    shared.endAdmin();
    flushTests();
    pauseTests();
    GaokunSleepIo io = {};
    auto &gate = io.drain;
    const auto noop = [](auto &) {};
    assert(run(gate, noop) == D::Quiet);
    assert(run(gate, [&](auto &clock) {
        assert(gate.running());
        assert(gate.probe(clock) == D::Busy);
        assert(gate.running());
    }) == D::Quiet);
    assert(gate.total(D::Busy) == 1);
    io.accept();
    io.begin(2);
    gate.startLog();
    assert(run(gate, [&](auto &clock) {
        if (clock.now == 2000) io.finish(2, true);
        if (clock.now == 4000) gate.endLog(true);
    }) == D::Quiet);
    assert(!gate.blocks() && !gate.logging());
    // A full submission and completion between reads must revoke the probe.
    for (unsigned op = 1; op <= 3; ++op) {
        assert(run(gate, [&](auto &) {
            io.accept(); io.begin(op); io.finish(op, true);
        }) == D::Interrupted);
    }
    assert(run(gate, [&](auto &) {
        gate.startLog(); gate.endLog(true);
    }) == D::Interrupted);
    assert(gate.total(D::Interrupted) == 4);
    io.accept();
    assert(run(gate, noop) == D::Timeout);
    assert(gate.blocks() == 1);
    io.begin(3); io.finish(3, true);
    gate.startLog();
    assert(run(gate, noop) == D::Timeout);
    assert(gate.logging());
    gate.endLog(true);
    assert(run(gate, [](auto &c) { c.now = 25000; }) == D::Timeout);
    assert(run(gate, [](auto &c) { c.now = 0; }) == D::Timeout);
    assert(run(gate, [](auto &c) { c.online = false; }) == D::Offline);
    assert(run(gate, noop) == D::Quiet);
    assert(gate.total(D::Timeout) == 4 && gate.total(D::Quiet) == 4);
    for (bool log : {false, true}) {
        D bad = {};
        if (log) bad.startLog(); else bad.acceptBlock();
        assert(run(bad, [&](auto &) {
            if (log) bad.endLog(false); else bad.complete(false);
        }) == D::Failed);
        assert(bad.failed() && run(bad, noop) == D::Failed);
        bad.acceptBlock(); bad.complete(true);
        assert(!bad.blocks() && !bad.logging());
    }

    // Force a different thread to complete a whole operation inside each
    // reservation. Never rely on scheduler timing to make the race visible.
    std::atomic<unsigned> request{0}, ack{0};
    const unsigned rounds = 20000;
    std::thread producer([&] {
        for (unsigned i=1; i<=rounds; ++i) {
            while (request.load() != i) std::this_thread::yield();
            if (i & 1) { gate.startLog(); gate.endLog(true); }
            else { io.accept(); io.begin(1); io.finish(1, true); }
            ack.store(i);
        }
    });
    for (unsigned i=1; i<=rounds; ++i) {
        assert(run(gate, [&](auto &) {
            request.store(i);
            while (ack.load() != i) std::this_thread::yield();
        }) == D::Interrupted);
    }
    producer.join();
    assert(!gate.blocks() && !gate.logging() && !gate.failed());
    assert(run(gate, noop) == D::Quiet);
    puts("PASS block + journal drain, timeout, failure, recovery and 20000 interleavings");
}
