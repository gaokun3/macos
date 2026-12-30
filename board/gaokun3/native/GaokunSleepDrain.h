// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// A revocable software reservation, NOT a DMA or power-off fence. One word
// orders both producers against the observer. An arrival invalidates even a
// nearly finished probe before it publishes work. Enqueue never waits.
// A single logger is serialized by recording. The low 25 bits count block
// requests, including those waiting for their completion callback to return.
class GaokunSleepDrain {
    static constexpr uint32_t owner = 1u << 31, valid = 1u << 30;
    static constexpr uint32_t fault = 1u << 29, journal = 1u << 28;
    static constexpr uint32_t pauseBit = 1u << 27, admin = 1u << 26;
    static constexpr uint32_t sleeping = 1u << 25, count = sleeping - 1;
    uint32_t napClean, napInterrupted;
    uint64_t resumeUs;
    uint32_t pauseTotals[6], delayedBlocks, deferredTicks, resumedBlocks;
    uint32_t state;
    uint32_t totals[6];
    uint64_t flushUntil;
    uint32_t flushTotals[6], flushCompleted;

    void reportFlush(unsigned result) {
        __atomic_fetch_add(&flushTotals[result],1u,__ATOMIC_RELAXED);
        __atomic_store_n(&flushUntil,0u,__ATOMIC_RELEASE);
    }

    void enter(bool log) {
        uint32_t old = load();
        for (;;) {
            // A saturation or double acquisition invalidates this boot's
            // diagnostics permanently. Continue the original I/O path.
            uint32_t next = old & ~valid;
            // Panic, shutdown and non-periodic logs revoke the hold before I/O.
            if (log) next = (next & ~pauseBit) | ((old & journal) ? fault : journal);
            else if ((old & count) == count) next |= fault;
            else ++next;
            if (__atomic_compare_exchange_n(&state, &old, next, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;
        }
    }
    uint32_t load() const { return __atomic_load_n(&state, __ATOMIC_ACQUIRE); }

public:
    enum Result : unsigned { Quiet, Interrupted, Timeout, Failed, Busy, Offline };
    void acceptBlock() { enter(false); }
    void complete(bool ok) {
        if (!ok) __atomic_fetch_or(&state, fault, __ATOMIC_RELEASE);
        __atomic_fetch_sub(&state, 1u, __ATOMIC_RELEASE);
    }
    void startLog() { enter(true); }
    void endLog(bool ok) {
        if (!ok) __atomic_fetch_or(&state, fault, __ATOMIC_RELEASE);
        __atomic_fetch_and(&state, ~journal, __ATOMIC_RELEASE);
    }
    unsigned blocks() const { return load() & count; }
    bool blockIdle() const { return (load() & ~admin)==0 && !flushTicket(); }
    bool idle() const { return load()==0 && !flushTicket(); }

    // The single disk worker acquires this bit before touching the SQ0
    // descriptor. Keep it set on uncertain completion, even after timeout.
    bool adminActive() const { return (load() & admin) != 0; }
    bool beginAdmin() {
        uint32_t old = load();
        if (old & (owner | admin)) return false;
        return __atomic_compare_exchange_n(&state, &old, old | admin, false,
                                           __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    void endAdmin() { __atomic_fetch_and(&state, ~admin, __ATOMIC_RELEASE); }

    // All other CPUs are quiesced. Record any block or log arrival even
    // if its completion runs before the first resume sample. No waiting,
    // no hardware access and no inhibition of panic-time writes.
    bool beginNap() {
        uint32_t empty = 0;
        return !flushTicket() && __atomic_compare_exchange_n(&state, &empty,
            owner | valid | sleeping, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }
    void endNap(bool entered) {
        if (!(load() & sleeping)) return;
        const uint32_t old = __atomic_fetch_and(&state, ~(owner | valid | sleeping), __ATOMIC_ACQ_REL);
        if (entered) {
            uint32_t *counter = old == (owner | valid | sleeping) ? &napClean : &napInterrupted;
            __atomic_fetch_add(counter, 1u, __ATOMIC_RELAXED);
        }
    }
    unsigned cleanNaps() const { return __atomic_load_n(&napClean, __ATOMIC_ACQUIRE); }
    unsigned interruptedNaps() const { return __atomic_load_n(&napInterrupted, __ATOMIC_ACQUIRE); }
    bool logging() const { return load() & journal; }
    bool running() const { return load() & owner; }
    bool failed() const { return load() & fault; }
    unsigned total(Result r) const { return __atomic_load_n(&totals[r], __ATOMIC_RELAXED); }

    bool armed() const { return (load() & pauseBit) != 0; }
    unsigned pauseTotal(Result r) const { return __atomic_load_n(&pauseTotals[r], __ATOMIC_RELAXED); }
    unsigned delayed() const { return __atomic_load_n(&delayedBlocks, __ATOMIC_RELAXED); }
    unsigned deferred() const { return __atomic_load_n(&deferredTicks, __ATOMIC_RELAXED); }
    unsigned resumed() const { return __atomic_load_n(&resumedBlocks, __ATOMIC_RELAXED); }

    // Arm one normal NVMe Flush for at most three seconds. No device
    // pointers or requests are handed to the observer. Only the actual
    // consumer can acquire a reservation, with its own request counted.
    uint64_t flushTicket() const { return __atomic_load_n(&flushUntil,__ATOMIC_ACQUIRE); }
    unsigned flushTotal(Result r) const { return __atomic_load_n(&flushTotals[r],__ATOMIC_RELAXED); }
    unsigned flushed() const { return __atomic_load_n(&flushCompleted,__ATOMIC_RELAXED); }
    template<class Clock> bool requestFlush(Clock &clock) {
        if (failed() || running() || !clock.ready()) return false;
        const uint64_t now=clock.us();
        uint64_t old=flushTicket();
        if (old && now<old) return false;
        if (!__atomic_compare_exchange_n(&flushUntil,&old,now+3000000u,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
        if (old) __atomic_fetch_add(&flushTotals[Timeout],1u,__ATOMIC_RELAXED);
        return true;
    }
    template<class Clock> bool beginFlush(Clock &clock) {
        uint64_t until=flushTicket();
        if (!until || until==UINT64_MAX ||
            !__atomic_compare_exchange_n(&flushUntil,&until,UINT64_MAX,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return false;
        if (!clock.ready()) { reportFlush(Offline); return false; }
        if (clock.us()>=until) { reportFlush(Timeout); return false; }
        uint32_t expected=1u;
        if (!__atomic_compare_exchange_n(&state,&expected,owner|valid|1u,false,
                                         __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
            reportFlush((expected & fault) ? Failed : Busy);
            return false;
        }
        return true;
    }
    // Same worker, no queue lock held. Preserve the device's result. Any
    // arrival, even a journal write that already ended, invalidates valid.
    template<class Clock> Result endFlush(Clock &clock, bool ok) {
        Result result=Failed;
        if (ok) {
            __atomic_fetch_add(&flushCompleted,1u,__ATOMIC_RELAXED);
            if (!clock.ready()) result=Offline;
            else {
                const uint64_t start=clock.us();
                __atomic_store_n(&resumeUs,start+2000u,__ATOMIC_RELEASE);
                uint32_t expected=owner|valid|1u;
                result=Interrupted;
                if (__atomic_compare_exchange_n(&state,&expected,owner|valid|1u|pauseBit,false,
                                                __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) {
                    result=Timeout;
                    if (clock.us()-start<=500u) {
                        clock.wait();
                        const uint64_t elapsed=clock.us()-start;
                        if (elapsed>=2000u && elapsed<=20000u)
                            result=clock.ready() ? Quiet : Offline;
                    }
                }
            }
        }
        const uint32_t last=__atomic_fetch_and(&state,~(owner|valid|pauseBit),__ATOMIC_ACQ_REL);
        if (last & fault) result=Failed;
        else if (result==Quiet && last!=(owner|valid|pauseBit|1u)) result=Interrupted;
        reportFlush(result);
        return result;
    }

    // Only periodic console/HUD sampling may be deferred. Stream bytes
    // stay pending. All other writers retain the original nonblocking path.
    template<class Clock> bool deferPeriodic(Clock &clock) {
        if (!armed() || clock.us() >= __atomic_load_n(&resumeUs, __ATOMIC_ACQUIRE)) return false;
        __atomic_fetch_add(&deferredTicks, 1u, __ATOMIC_RELAXED);
        return true;
    }

    // Single consumer after dequeue, with no device lock held. This request
    // is already counted, so no later hold can start until it completes.
    // Do not wait for the observer to run, even if the clock stalls.
    template<class Clock> void beforeDispatch(Clock &clock) {
        if (!armed()) return;
        const uint64_t deadline = __atomic_load_n(&resumeUs, __ATOMIC_ACQUIRE);
        if (clock.us() >= deadline) return;
        __atomic_fetch_add(&delayedBlocks, 1u, __ATOMIC_RELAXED);
        for (unsigned i=0; i<2 && armed() && clock.us()<deadline; ++i)
            clock.waitOne();
        if (clock.us() < deadline)
            __atomic_fetch_and(&state, ~pauseBit, __ATOMIC_RELEASE);
        __atomic_fetch_add(&resumedBlocks, 1u, __ATOMIC_RELAXED);
    }

    // Claim only an empty block queue and inactive journal. New requests
    // can queue normally. The first worker delays dispatch until the fixed
    // deadline. This does not flush a cache, disable DMA or power down.
    template<class Clock> Result pauseProbe(Clock &clock) {
        auto report = [this](Result result) {
            __atomic_fetch_add(&pauseTotals[result], 1u, __ATOMIC_RELAXED);
            return result;
        };
        uint32_t old = load();
        if (old & owner) return report(Busy);
        if (old & fault) return report(Failed);
        if (!clock.ready()) return report(Offline);
        if (!__atomic_compare_exchange_n(&state, &old, old | owner, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return report(Busy);
        const uint64_t start = clock.us();
        Result result = Timeout;
        for (unsigned n=0; n<20; ++n) {
            if (failed()) { result = Failed; break; }
            if (!clock.ready()) { result = Offline; break; }
            const uint64_t now = clock.us();
            if (now-start >= 18000) break;
            __atomic_store_n(&resumeUs, now+2000, __ATOMIC_RELEASE);
            uint32_t expected = owner;
            if (__atomic_compare_exchange_n(&state, &expected, owner | pauseBit, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                // A preemption before publication must not count as a hold.
                const uint64_t published = clock.us();
                if (published-now > 500) break;
                clock.wait();
                const uint64_t end = clock.us();
                if (end-start > 20000 || end-now < 2000) break;
                result = clock.ready() ? Quiet : Offline;
                break;
            }
            clock.waitOne();
        }
        const uint32_t last = __atomic_fetch_and(&state, ~(owner | pauseBit), __ATOMIC_ACQ_REL);
        if (last & fault) result = Failed;
        else if (result == Quiet && !(last & pauseBit)) result = Interrupted;
        return report(result);
    }

    // Thread context only. The caller holds no storage or logging locks.
    // Wait up to 20 ms for outstanding work and require >=1 ms of quiet.
    // Deadline bounds the accepted result, even if the caller is preempted.
    template<class Clock> Result probe(Clock &clock) {
        auto report = [this](Result result) {
            __atomic_fetch_add(&totals[result], 1u, __ATOMIC_RELAXED);
            return result;
        };
        uint32_t old = load();
        if (old & owner) return report(Busy);
        if (old & fault) return report(Failed);
        if (!clock.ready()) return report(Offline);
        if (!__atomic_compare_exchange_n(&state, &old, old | owner | valid, false,
                                         __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return report(Busy);
        const auto start = clock.us();
        Result result = Timeout;
        for (unsigned i = 0; i < 21; ++i) {
            const uint32_t current = load();
            if (current & fault) { result = Failed; break; }
            if (!(current & valid)) { result = Interrupted; break; }
            if (!clock.ready()) { result = Offline; break; }
            const auto now = clock.us();
            if (now - start >= 20000) break;
            if (current == (owner | valid)) {
                clock.wait();
                const auto end = clock.us();
                if (end - start > 20000 || end - now < 1000) break;
                if (!clock.ready()) { result = Offline; break; }
                uint32_t expected = owner | valid;
                if (__atomic_compare_exchange_n(&state, &expected, 0u, false,
                                                __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
                    return report(Quiet);
                result = (expected & fault) ? Failed : Interrupted;
                break;
            }
            clock.wait();
        }
        __atomic_fetch_and(&state, ~(owner | valid), __ATOMIC_RELEASE);
        return report(result);
    }
};
