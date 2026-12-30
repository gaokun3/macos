// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include "GaokunSleepDrain.h"

// Observation only. Multiple enqueuers, one consumer per block device.
// Outstanding covers dequeue, I/O and the asynchronous completion callback.
// Sampling these fields does not block new requests or prove DMA quiescence.
struct GaokunSleepIo {
    uint32_t outstanding, active[3], completed, failed;
    GaokunSleepDrain drain;
    void accept() {
        drain.acceptBlock();
        __atomic_fetch_add(&outstanding, 1u, __ATOMIC_RELAXED);
    }
    void begin(unsigned op) {
        __atomic_fetch_add(&active[op-1], 1u, __ATOMIC_RELAXED);
    }
    void finish(unsigned op, bool ok) {
        __atomic_fetch_sub(&active[op-1], 1u, __ATOMIC_RELAXED);
        if (!ok) __atomic_fetch_add(&failed, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_add(&completed, 1u, __ATOMIC_RELAXED);
        __atomic_fetch_sub(&outstanding, 1u, __ATOMIC_RELAXED);
        drain.complete(ok);
    }
    static unsigned get(const uint32_t &v) { return __atomic_load_n(&v, __ATOMIC_RELAXED); }
};
