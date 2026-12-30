// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunNap.h"
#include "GaokunNvmeSmart.h"

// Only the internal disk worker submits/reaps SMART and prepares a nap
// after a flush. Other CPUs may cancel a ticket but cannot prepare one.
// Keep admin ownership separate from PollState, which forgets pending on
// timeout even when a late controller DMA is still possible.
class GaokunSmartDrain {
    unsigned admin, completed;
public:
    enum State : unsigned { Idle, Pending, Uncertain };
    State state() const {
        return State(__atomic_load_n(&admin, __ATOMIC_ACQUIRE));
    }
    unsigned completions() const {
        return __atomic_load_n(&completed, __ATOMIC_RELAXED);
    }
    bool ready(bool shutdown) const {
        return !shutdown && state() == Idle;
    }
    static bool paused(unsigned phase) {
        return phase == GaokunNap::Prepared || phase == GaokunNap::Armed ||
               phase == GaokunNap::Queued || phase == GaokunNap::Continuing ||
               phase == GaokunNap::Waiting;
    }
    bool begin(unsigned phase) {
        if (paused(phase) || state() != Idle) return false;
        __atomic_store_n(&admin, unsigned(Pending), __ATOMIC_RELEASE);
        return true;
    }
    void finish(GaokunNvmeSmart::ReadStatus rc, bool submitted) {
        using Status = GaokunNvmeSmart::ReadStatus;
        if (state() != Pending || rc == Status::Pending) return;
        const bool matched = rc == Status::Ok || rc == Status::CommandError;
        if (matched)
            __atomic_fetch_add(&completed, 1u, __ATOMIC_RELAXED);
        const bool safe = matched || (rc == Status::NotReady && !submitted);
        __atomic_store_n(&admin, unsigned(safe ? Idle : Uncertain), __ATOMIC_RELEASE);
    }
};
