// SPDX-License-Identifier: BSD-2-Clause-Patent
// Backpressure for per-process (non-compositor) GPU submissions on the single
// non-preemptive Adreno 690 CP FIFO ring.
//
// Without a depth limit, a heavy WebGL/Metal app can enqueue several tens of
// milliseconds of work ahead of WindowServer, exhausting LivePanel::catchUp()'s
// 32 ms ScanFence budget and starving desktop presentation until the app exits.
// Keeping per-process submissions behind an idle ring bounds FIFO latency to at
// most one foreign job while still letting the CPU encode frame N+1 during
// frame N and never throttling the compositor itself.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace gkpace {

// Upper bound on a single per-process backpressure wait so a wedged GPU ring
// can never hang a submitter indefinitely (WaitFence / ring poison handle it).
constexpr uint32_t kForeignBudgetUs = 250000u;

inline bool fencePassed(uint32_t observed, uint32_t target) {
    return static_cast<int32_t>(observed - target) >= 0;
}

inline bool ringBusy(uint32_t observed, uint32_t submitted) {
    return submitted != 0u && !fencePassed(observed, submitted);
}

inline uint32_t waitLeftUs(uint64_t arrival, uint64_t now,
                           uint32_t budget = kForeignBudgetUs) {
    if (!budget || now < arrival || now - arrival >= budget) return 0u;
    return budget - static_cast<uint32_t>(now - arrival);
}

enum class Probe : uint8_t { Idle, Busy, Abort };
enum class Status : uint8_t { Idle, BudgetExhausted, CannotSleep, Aborted };

struct Result {
    Status status = Status::Idle;
    unsigned sleeps = 0u;
};

// Called with g.lock held.
// - busy(epoch) checks connection/ring/submit/VM health, yields to any active
//   display handoff/scanFence (beforeSubmit), rechecks health, captures the
//   flush epoch BEFORE sampling the hardware fence, and returns:
//     Probe::Idle  - healthy and no uncompleted ring work ahead
//     Probe::Busy  - healthy and ring work still in flight (epoch populated)
//     Probe::Abort - connection closing/draining, ring/submit/VM poisoned, or
//                    fence read failed; caller must NOT dispatch.
// - pause(epoch, leftUs) drops g.lock, notifies display gate waiters, sleeps
//   bounded by leftUs on the flush epoch, reacquires g.lock, and returns false
//   only if the caller cannot sleep.
// The deadline is captured BEFORE the first busy() call so any display wait
// inside beforeSubmit() counts against the same budget, and re-checked after
// each pause() before starting another blocking busy()/beforeSubmit() probe.
//
// Escape-hatch contract for callers:
// - Status::Aborted: connection closing/draining or ring/submit/VM poisoned ->
//   caller MUST NOT dispatch (return kIOReturnNotReady).
// - Status::BudgetExhausted / Status::CannotSleep: the one-foreign-job FIFO
//   bound relinquishes after kForeignBudgetUs (or in a non-sleepable context)
//   so a wedged/stalled ring cannot livelock callers; the caller still rechecks
//   connection lifetime and poison under g.lock before falling through to
//   core_->dispatch().
template <class Clock, class Busy, class Pause>
inline Result throttleForeign(Clock now, Busy busy, Pause pause,
                              uint32_t budget = kForeignBudgetUs) {
    const uint64_t arrival = now();
    uint32_t epoch = 0u;
    const Probe first = busy(epoch);
    if (first == Probe::Abort) return {Status::Aborted, 0u};
    if (first == Probe::Idle) return {Status::Idle, 0u};
    if (!budget) return {Status::BudgetExhausted, 0u};
    unsigned sleeps = 0u;
    for (;;) {
        const uint32_t left = waitLeftUs(arrival, now(), budget);
        if (!left) return {Status::BudgetExhausted, sleeps};
        if (!pause(epoch, left)) return {Status::CannotSleep, sleeps};
        ++sleeps;
        // Do not start another blocking busy()/beforeSubmit() once budget is spent.
        if (!waitLeftUs(arrival, now(), budget)) return {Status::BudgetExhausted, sleeps};
        const Probe next = busy(epoch);
        if (next == Probe::Abort) return {Status::Aborted, sleeps};
        if (next == Probe::Idle) return {Status::Idle, sleeps};
    }
}

} // namespace gkpace
