// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Single-use rendezvous between the desktop PM requester and the ath11k
// worker. Do not infer device, DMA or IRQ quiescence from a parked worker.
namespace GaokunWifiHold {
enum Step : uint32_t {
    Idle, Requested, Parked, Release, Returned, Confirmed,
    Missed, Expired, Stopping, Rejected
};

struct Trial {
    uint32_t state;

    Step load() const { return Step(__atomic_load_n(&state,__ATOMIC_ACQUIRE)); }
    bool move(Step from,Step to) {
        uint32_t expected=from;
        return __atomic_compare_exchange_n(&state,&expected,uint32_t(to),false,
                                           __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    }
    bool begin() { return move(Idle,Requested); }
    // Resolve a claim racing the requester's deadline without abandoning
    // a waiter. Neither participant can revive a terminal state.
    void cancel() {
        if (!move(Requested,Missed)) move(Parked,Rejected);
    }
    void stop() {
        if (!move(Requested,Stopping) && !move(Parked,Stopping) &&
            !move(Release,Stopping)) move(Returned,Stopping);
    }
    template<class Pause> bool run(Pause &pause) {
        if (!begin()) return false;
        for (unsigned i=0;i<400 && load()==Requested;++i) pause.ms(5);
        if (load()!=Parked) { cancel(); return false; }
        pause.ms(5);
        if (!move(Parked,Release)) return false;
        for (unsigned i=0;i<100 && load()==Release;++i) pause.ms(1);
        if (move(Release,Expired)) return false;
        // A healthy subsequent worker report is checked independently.
        const auto s=load();
        return s==Returned || s==Confirmed;
    }
    // Called after a normal report, outside the report and client locks.
    // Bound the wait independently if the requester stops running.
    template<class Pause> void checkpoint(Pause &pause) {
        const auto s=load();
        if (s==Returned) { move(Returned,Confirmed); return; }
        if (s!=Requested || !move(Requested,Parked)) return;
        for (unsigned i=0;i<50 && load()==Parked;++i) pause.ms(1);
        if (!move(Parked,Expired)) move(Release,Returned);
    }
};
}
