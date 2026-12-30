// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace GaokunQueueSample {
// Each polled queue has one producer and at most one batch in flight.
// Count doorbell pairs, not commands. Q1 batches can contain four reads.
// Software observations only. Matching totals do not prove hardware idle.
struct Pairs {
    uint32_t submitted, consumed;
    void record(bool completion) {
        uint32_t *p=completion ? &consumed : &submitted;
        __atomic_fetch_add(p,1u,__ATOMIC_RELEASE);
    }
    uint64_t load() const {
        const uint32_t cq=__atomic_load_n(&consumed,__ATOMIC_ACQUIRE);
        return (uint64_t(cq)<<32)|__atomic_load_n(&submitted,__ATOMIC_ACQUIRE);
    }
};

struct Trace {
    Pairs disk, log;
    uint64_t frozen[2];
    uint32_t taken;

    // Called only on the pre-PSCI path. Publish the pair once, so that
    // readers never mix a pre-sleep sample and a later one.
    __attribute__((noinline)) void capture() {
        if (__atomic_load_n(&taken,__ATOMIC_RELAXED)) return;
        frozen[0]=disk.load();
        frozen[1]=log.load();
        __atomic_store_n(&taken,1u,__ATOMIC_RELEASE);
    }
    bool snapshot(uint64_t &q1,uint64_t &q2) const {
        if (!__atomic_load_n(&taken,__ATOMIC_ACQUIRE)) return false;
        q1=frozen[0];
        q2=frozen[1];
        return true;
    }
};
}
