// SPDX-License-Identifier: BSD-2-Clause-Patent
// CACHE_FLUSH_TS only signals progress. WaitFence always rechecks the CP
// timestamp and takes the normal Submit::wait path for reference retirement.
#include <kern/clock.h>
#include <kern/thread.h>
#include <kern/sched_prim.h>
#include <kern/cpu_data.h>
#include <IOKit/IOLib.h>
#if GK3_DISPLAY_IRQ
#include "GaokunDisplayWake.inc"
#endif

namespace {
uint32_t flushEpoch, sleeping, wakeCount, elapsedCount, raceCount;
void signalFlush() {
    __atomic_add_fetch(&flushEpoch,1u,__ATOMIC_RELEASE);
#if GK3_DISPLAY_IRQ
    signalPanel(false);
#endif
    if(__atomic_load_n(&sleeping,__ATOMIC_ACQUIRE))
        thread_wakeup(reinterpret_cast<event_t>(&flushEpoch));
}
}
extern "C" uint32_t gaokun_flush_epoch(void);
extern "C" bool gaokun_await_flush(uint32_t,uint64_t);
extern "C" void gaokun_wait_sample(char *,size_t);
extern "C" uint32_t gaokun_flush_epoch(void) {
    return __atomic_load_n(&flushEpoch,__ATOMIC_ACQUIRE);
}
extern "C" bool gaokun_await_flush(uint32_t prior,uint64_t remainingUs) {
    if(!remainingUs || !preemption_enabled() || !ml_get_interrupts_enabled())return false;
    // The CP can coalesce events. Bound each sleep by both the caller's
    // unspent budget and one millisecond. Never sleep under the submit lock.
    const uint32_t slice=remainingUs<1000?uint32_t(remainingUs):1000u;
    __atomic_add_fetch(&sleeping,1u,__ATOMIC_ACQ_REL);
    auto rc=assert_wait_timeout(reinterpret_cast<event_t>(&flushEpoch),THREAD_UNINT,
                                slice,NSEC_PER_USEC);
    if(rc==THREAD_WAITING) {
        // Register, then close the race with the last unsuccessful poll.
        if(gaokun_flush_epoch()!=prior) {
            clear_wait(current_thread(),THREAD_AWAKENED);
            __atomic_add_fetch(&raceCount,1u,__ATOMIC_RELAXED);
            rc=THREAD_AWAKENED;
        } else {
            rc=thread_block(nullptr);
            if(rc==THREAD_AWAKENED)__atomic_add_fetch(&wakeCount,1u,__ATOMIC_RELAXED);
            if(rc==THREAD_TIMED_OUT)__atomic_add_fetch(&elapsedCount,1u,__ATOMIC_RELAXED);
        }
    }
    __atomic_sub_fetch(&sleeping,1u,__ATOMIC_RELEASE);
    return rc==THREAD_AWAKENED || rc==THREAD_TIMED_OUT;
}
extern "C" void gaokun_wait_sample(char *row,size_t length) {
    snprintf(row,length,"GPU flushIRQ=%u wakes=%u expired=%u races=%u",gaokun_flush_epoch(),
        __atomic_load_n(&wakeCount,__ATOMIC_RELAXED),__atomic_load_n(&elapsedCount,__ATOMIC_RELAXED),
        __atomic_load_n(&raceCount,__ATOMIC_RELAXED));
}
