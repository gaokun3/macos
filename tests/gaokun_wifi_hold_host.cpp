// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>
#include <initializer_list>
#include "GaokunWifiHold.h"
using namespace GaokunWifiHold;
struct Clock {
    unsigned calls=0;
    void ms(unsigned) { ++calls; }
};
struct Timer {
    void ms(unsigned n) { std::this_thread::sleep_for(std::chrono::milliseconds(n)); }
};
int main() {
    Clock c;
    Trial absent{};
    assert(!absent.run(c) && absent.load()==Missed && c.calls==400);
    absent.checkpoint(c);
    assert(!absent.begin() && absent.load()==Missed);

    Trial stranded{};
    c.calls=0;
    assert(stranded.begin());
    stranded.checkpoint(c);
    assert(stranded.load()==Expired && c.calls==50);
    assert(!stranded.move(Parked,Release));

    Trial late{};
    assert(late.begin() && late.move(Requested,Parked));
    late.cancel();
    assert(late.load()==Rejected && !late.begin());
    for (Step s:{Requested,Parked,Release,Returned}) {
        Trial t{uint32_t(s)};
        t.stop();
        t.checkpoint(c);
        assert(t.load()==Stopping && !t.begin());
    }
    Trial t{};
    Timer timer;
    std::thread worker([&]{
        while (t.load()==Idle) std::this_thread::yield();
        assert(!t.begin());
        t.checkpoint(timer);
    });
    bool ok=t.run(timer);
    worker.join();
    assert(ok && t.load()==Returned && !t.begin());
    t.checkpoint(c);
    assert(t.load()==Confirmed);
    std::puts("PASS one-shot worker pause, return, later report, cancellation and timeouts");
}
