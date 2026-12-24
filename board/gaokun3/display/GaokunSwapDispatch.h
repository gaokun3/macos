// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// GopFramebuffer 2bb3503f0 fenceTick already restarts the family queue under
// the display gate. As in caihong d573282 PadDpuWriteback, defer only the kick:
// the family continues to own the validated requests, mappings and retirement.
// Never store a request, a borrowed IOSurface or a CP sequence in this token.
namespace gkswap {
enum Counter : unsigned { Enabled, Posted, Kicked, Merged, Fallback, DelayUs, RunUs, Count };
struct Dispatch {
    // One writer under the existing IOMFB work-loop gate. Only the independent
    // journal counters below cross into the session thread.
    bool pending=false, running=false, stopped=false;
    uint64_t postedAt=0;
    static void add(uint64_t &value,uint64_t delta=1) {
        __atomic_fetch_add(&value,delta,__ATOMIC_RELAXED);
    }

    template<class Arm,class Wake>
    bool defer(uint64_t *stats,bool eligible,uint64_t now,Arm arm,Wake wake) {
        if(running || stopped)return false;
        if(pending) {
            add(stats[Merged]);
            return true;
        }
        if(!eligible || !__atomic_load_n(&stats[Enabled],__ATOMIC_ACQUIRE))return false;
        // The ordinary fence pair must be idle. Arm the fallback before the
        // software wake so even a coalesced interrupt cannot strand a head.
        if(!arm()) {
            stopped=true;
            add(stats[Fallback]);
            return false;
        }
        postedAt=now;
        pending=true;
        add(stats[Posted]);
        wake();
        return true;
    }

    template<class Clock,class Cancel,class Kick>
    bool service(uint64_t *stats,bool irq,Clock clock,Cancel cancel,Kick kick) {
        if(!pending)return false;
        const auto begin=clock();
        pending=false;
        running=true;
        if(irq)cancel();
        else {
            // Lost/delayed software wake. Drain the real queue once and
            // revert to inline dispatch for the rest of this display's life.
            stopped=true;
            add(stats[Fallback]);
        }
        add(stats[DelayUs],begin-postedAt);
        kick(); // re-fetch the head; re-check validation, due time and producer
        add(stats[RunUs],clock()-begin);
        add(stats[Kicked]);
        running=false;
        return true;
    }
    void cancel() {pending=false;stopped=true;}
};
} // namespace gkswap
