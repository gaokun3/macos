// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunSmartDrain.h"
#include "GaokunSleepIo.h"
static GaokunSleepIo gSleepIo{};
#include "GaokunPowerPolicy.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

#define GK3_MAIN 1
using Status = GaokunNvmeSmart::ReadStatus;
using Drain = GaokunSmartDrain;
using Nap = GaokunNap;
struct Bus {};
struct IOLock {};
using AbsoluteTime = uint64_t;
constexpr unsigned THREAD_UNINT=0, kMillisecondScale=1;
static GaokunNvmeSmart::SmartCache gNvmeSmartCache{};
static unsigned nvmeSmartQuiesce, delay;
static Drain smartDrain{};
static Nap ticket{};
static uint64_t now=1000;
static uint64_t nvmeNowUs() { return now; }
static unsigned smartNapPhase() { return ticket.phase(now); }
uint32_t gaokun_pm_p0_mask() { return 0; }
static void IOLockSleep(IOLock *, void *, unsigned) { delay=0; }
static void clock_interval_to_deadline(unsigned ms, unsigned, AbsoluteTime *d) { *d=ms; }
static void IOLockSleepDeadline(IOLock *, void *, AbsoluteTime d, unsigned) { delay=d; }

namespace GaokunNvme {
template<class T> struct Queue {
    unsigned calls=0;
    Status result=Status::Pending;
    bool ready=true;
    Status submitSmartLog(GaokunNvmeSmart::SmartPending &pending, uint64_t) {
        assert(smartDrain.state()==Drain::Pending && !pending.active);
        if (!ready) return Status::NotReady;
        ++calls;
        pending.active=true;
        return Status::Pending;
    }
    Status reapSmartLog(const GaokunNvmeSmart::SmartPending &p, uint64_t,
                        uint8_t *, uint32_t *) {
        assert(p.active && smartDrain.state()==Drain::Pending);
        return result;
    }
};
}
#include "poller.inc"

int main() {
    GaokunNvme::Queue<Bus> q;
    NvmeSmartPoller worker{};
    worker.init(true);
    assert(worker.dueNow());
    worker.submit(q);
    worker.reap(q);
    assert(!smartDrain.ready(false));
    assert(gSleepIo.drain.adminActive() && !gSleepIo.drain.beginNap());
    assert(!gSleepIo.drain.idle() && gSleepIo.drain.blockIdle());
    assert(worker.inFlight() && smartDrain.state()==Drain::Pending);
    worker.sleep(nullptr,nullptr);
    assert(delay==1);
    q.result=Status::Ok;
    worker.reap(q);
    assert(smartDrain.ready(false) && !smartDrain.ready(true));
    assert(smartDrain.completions()==1 && !worker.inFlight());
    now+=11000000;
    auto paused=[&] {
        assert(!worker.dueNow());
        worker.submit(q);
        assert(q.calls==1);
        worker.sleep(nullptr,nullptr);
        assert(delay==250);
    };
    assert(gSleepIo.drain.beginNap());
    paused();
    gSleepIo.drain.endNap(false);
    assert(gSleepIo.drain.idle() && worker.dueNow());
    assert(ticket.prepare(now));
    paused();
    ticket.cancelPreparation();
    assert(worker.dueNow());
    assert(ticket.prepare(now) && ticket.arm(now));
    paused();
    now+=5000001;
    assert(worker.dueNow());
    ticket.cancelPreparation();
    assert(ticket.prepare(now) && ticket.arm(now) && ticket.queue(now));
    paused();
    assert(ticket.continueSleep(now));
    paused();
    assert(ticket.enter(now,true));
    now+=120000000;
    paused();
    ticket.finish();
    assert(worker.dueNow());
    worker.submit(q);
    assert(q.calls==2);
    q.result=Status::CommandError;
    worker.reap(q);
    assert(smartDrain.state()==Drain::Idle);
    now+=11000000;
    q.ready=false;
    worker.submit(q);
    assert(!worker.active() && smartDrain.state()==Drain::Idle);

    assert(smartDrain.completions()==2);
    q.ready=true;
    for (Status bad : {Status::BadCqe, Status::Timeout, Status::NotReady}) {
        smartDrain={};
        gSleepIo={};
        worker.init(true);
        worker.submit(q);
        q.result=bad;
        worker.reap(q);
        assert(!worker.inFlight() && smartDrain.state()==Drain::Uncertain);
        smartDrain.finish(Status::Ok,true);
        assert(smartDrain.state()==Drain::Uncertain);
        assert(!smartDrain.begin(Nap::Idle));
        assert(gSleepIo.drain.adminActive() && !gSleepIo.drain.beginNap());
        assert(!smartDrain.ready(false) && smartDrain.completions()==0);
    }
    smartDrain={};
    gSleepIo={};
    worker.init(true);
    worker.submit(q);
    nvmeSmartQuiesce=1;
    assert(!worker.inFlight() && smartDrain.state()==Drain::Pending);
    puts("PASS SMART ownership, delayed CQE, rollback, expiry, wake and late DMA");
}
