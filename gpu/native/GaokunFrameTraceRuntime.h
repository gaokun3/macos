// SPDX-License-Identifier: BSD-2-Clause-Patent
// Runtime glue between real GPU submit/fence/GOP-copy events and the
// lock-free FrameAttributionRing.  Host-safe: only <stddef.h>, <stdint.h>
// and the template header; all kernel time conversion stays in the .cpp.
#pragma once
#include "GaokunFrameTrace.h"

namespace gaokun::trace {

template <size_t Capacity = 256U>
class FrameTraceRuntime {
public:
    // Enable is written once before WindowServer traffic; hooks only read it
    // with acquire ordering.  Off means no timestamp call and no ring write.
    void enable() { __atomic_store_n(&enabled_, 1U, __ATOMIC_RELEASE); }
    bool enabled() const { return __atomic_load_n(&enabled_, __ATOMIC_ACQUIRE) != 0U; }

    // Called only after the driver accepted a submission and returns a real
    // ring fence value.  surfaceGen is anonymous (not available here); the
    // record is paired by fence sequence.
    void submit(uint32_t fenceSeq, uint64_t nowUs) {
        if (!enabled() || fenceSeq == 0U) return;
        (void)ring_.recordSubmit(0U, fenceSeq, nowUs);
    }

    // Called only on a validated completion path (observeFence/wait), with
    // the fence the caller waited for; time is the CPU observation instant,
    // an upper bound on completion, never a GPU execution timestamp.
    void fence(uint32_t fenceSeq, uint64_t nowUs) {
        if (!enabled() || fenceSeq == 0U) return;
        (void)ring_.recordFenceReady(fenceSeq, nowUs);
    }

    // Called only after a successful copy and after its final dsb, with the
    // producer-checked captured ticket.  Failed/not-checked paths never get
    // a start or end point.  The end point is recorded only if start applied.
    void copy(bool copied, bool producerChecked, uint32_t ticket,
              uint64_t startUs, uint64_t endUs) {
        if (!enabled() || !copied || !producerChecked || ticket == 0U) return;
        if (endUs < startUs) return;
        if (!ring_.recordCopyStart(0U, ticket, startUs)) return;
        (void)ring_.recordCopyEnd(0U, ticket, endUs);
    }

    // Read-only snapshot; serialized by the single session thread.  Scratch
    // arrays live in the runtime object (BSS), not on the caller's stack.
    LatencySummary snapshot() const { return ring_.summarizeWith(totals_, waits_, copies_); }

    // Testing seams: never used by the kernel bridge.
    const FrameAttributionRing<Capacity> &ring() const { return ring_; }

private:
    FrameAttributionRing<Capacity> ring_{};
    uint32_t enabled_ = 0U;
    mutable uint32_t totals_[Capacity]{};
    mutable uint32_t waits_[Capacity]{};
    mutable uint32_t copies_[Capacity]{};
};

} // namespace gaokun::trace
