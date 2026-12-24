// SPDX-License-Identifier: BSD-2-Clause-Patent
// Kernel bridge for gaokun-frame-trace=1.  Compiled only in the unified
// stable kernel (GK3_MAIN).  With the boot-arg absent enabled_ stays 0: each
// injected call still pays one call plus acquire load and returns before
// reading the clock, touching the ring or printing (not zero instructions).
// Enabled mode records only anonymous fence numbers and CPU monotonic
// microsecond observation times.
#if GK3_MAIN
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include <sys/systm.h>
#include "GaokunFrameTraceRuntime.h"

namespace {
using gaokun::trace::FrameTraceRuntime;
using gaokun::trace::LatencySummary;

constexpr unsigned kTraceCapacity = 256U;
FrameTraceRuntime<kTraceCapacity> gTrace;

inline uint64_t ticksToUs(uint64_t ticks) {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(ticks, &ns);
    return ns / 1000ULL;
}
} // namespace

extern "C" void gaokun_frame_trace_enable(void) { gTrace.enable(); }

// Injected after a successful NativeAdrenoRing::submitFramed and before the
// display submit counter is published.  A rejected/poisoned submission never
// reaches this call.
extern "C" void gaokun_frame_trace_submit(uint32_t fenceSeq) {
    if (!gTrace.enabled()) return;
    gTrace.submit(fenceSeq, ticksToUs(mach_absolute_time()));
}

// Injected only where NativeAdrenoRing::observeFence/wait or the GOP
// producer-ready confirmation (gpuWrote ready, the same poll that authorises
// the copy) have validated the ticket against the observed ring value.
// Repeated observations are ignored by the ring after the first stage write.
extern "C" void gaokun_frame_trace_fence(uint32_t fenceSeq) {
    if (!gTrace.enabled()) return;
    gTrace.fence(fenceSeq, ticksToUs(mach_absolute_time()));
}

// Injected once per copied frame, after the final dsb and before any other
// bookkeeping.  gateTarget is the producer ticket captured for this request.
extern "C" void gaokun_frame_trace_copy(bool copied, bool producerChecked,
                                            uint32_t ticket, uint64_t startTicks) {
    if (!gTrace.enabled() || !copied || !producerChecked || !ticket) return;
    const uint64_t endTicks = mach_absolute_time();
    gTrace.copy(copied, producerChecked, ticket, ticksToUs(startTicks), ticksToUs(endTicks));
}

// Called from the existing two-second session worker.  Rows are fixed text.
// complete/partial/order are a snapshot of the current 256-slot window;
// evict counts every rolling rollout since enable (mostly complete old
// frames); eP counts only overwritten records that were not valid complete
// observations.  completeFrames==0 prints unavailable, never percentiles.
extern "C" unsigned gaokun_frame_trace_sample(char (*rows)[96]) {
    if (!rows || !gTrace.enabled()) return 0;
    const LatencySummary s = gTrace.snapshot();
    snprintf(rows[0], 96,
             "FT0 on=1 acc=%u complete=%u partial=%u evict=%u",
             s.acceptedFrames, s.completeFrames, s.unpairedFrames, s.droppedFrames);
    snprintf(rows[1], 96, "FT1 rej=%u,%u wrap=%u skip=%u eP=%u ord=%u",
             s.busyRejects, s.staleRejects, s.wrapEvents, s.contentionSkips,
             s.evictedPartial, s.orderRejects);
    if (s.completeFrames == 0U) {
        snprintf(rows[2], 96, "FT2 unavailable complete=0");
        return 3U;
    }
    snprintf(rows[2], 96, "FT2 p50=%u p95=%u p99=%u max=%u",
             s.p50TotalUs, s.p95TotalUs, s.p99TotalUs, s.maxTotalUs);
    snprintf(rows[3], 96, "FT3 gpu50=%u copy50=%u",
             s.p50GpuWaitUs, s.p50CopyUs);
    return 4U;
}
#endif
