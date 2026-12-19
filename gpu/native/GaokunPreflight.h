// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunPreflight.h: Off-lock preflight state machine for NativeAdreno BoAlloc
// and non-zero WaitFence on Huawei MateBook E Go (Adreno 690 / macOS 27.3).
//
// The native pool has a shared, unsynchronized free list. Only a privately
// reserved range can leave the lock. The host IPC model below is separate.
#pragma once
#include <stddef.h>
#include <stdint.h>
#if !defined(KERNEL) && !defined(GK3_MAIN)
#include <stdio.h>
#endif
#include <string.h>

namespace gkpreflight {

constexpr unsigned kDisabled = 0U;
constexpr unsigned kEnabled  = 1U;

enum Kind : uint32_t {
    KindNone      = 0U,
    KindBoAlloc   = 1U,
    KindWaitFence = 2U,
};

enum Outcome : uint32_t {
    BypassNotReady = 0U,
    BypassZeroPoll = 1U,
    BypassUnneeded = 2U,
    Adopted        = 3U,
    WaitCompleted  = 4U,
    WaitTimedOut   = 5U,
    WaitFailed     = 6U,
    RejectedClosed = 7U,
    RejectedQuota  = 8U,
    RejectedParams = 9U,
    PrepareFailed  = 10U,
};

enum Metric : unsigned {
    AllocAttempt = 0,
    AllocAdopted,
    AllocReclaimed,
    AllocPrepFail,
    WaitAttempt,
    WaitDone,
    WaitTimeout,
    WaitErr,
    BypassEarly,
    BypassPoll,
    RaceClosed,
    QuotaDenied,
    ClearKiB,
    ClearUs,
    WaitSkipped,
    MetricsCount
};

struct Gate {
    uint32_t mode;
    uint32_t ready;
    uint64_t totals[MetricsCount];

    void reset() {
        __atomic_store_n(&mode, kDisabled, __ATOMIC_RELEASE);
        __atomic_store_n(&ready, 0U, __ATOMIC_RELEASE);
        for (unsigned i = 0; i < MetricsCount; ++i)
            __atomic_store_n(&totals[i], 0ULL, __ATOMIC_RELAXED);
    }
    void setRequested(unsigned req) {
        __atomic_store_n(&mode, req == kEnabled ? kEnabled : kDisabled, __ATOMIC_RELEASE);
    }
    void publishReady() {
        __atomic_store_n(&ready, 1U, __ATOMIC_RELEASE);
    }
    void revokeReady() {
        __atomic_store_n(&ready, 0U, __ATOMIC_RELEASE);
    }
    bool active() const {
        return __atomic_load_n(&mode, __ATOMIC_ACQUIRE) == kEnabled &&
               __atomic_load_n(&ready, __ATOMIC_ACQUIRE) == 1U;
    }
    void add(Metric m, uint64_t n = 1ULL) {
        __atomic_fetch_add(&totals[m], n, __ATOMIC_RELAXED);
    }
    uint64_t read(Metric m) const {
        return __atomic_load_n(&totals[m], __ATOMIC_RELAXED);
    }
};

extern Gate gate;
// Only the global pool owner manipulates the ticket under g.lock. The
// caller retains the IOUserClient, never an entry pointer, across clear().
struct Ticket {
    size_t offset, bytes, padded;
    void *address;
    bool cleared;

    static bool eligible(uint64_t size, unsigned align, unsigned contiguous) {
        return !contiguous && align >= 12 && align <= 24 && size >= 65536 &&
               size <= (256ULL << 20) && !(size & 4095);
    }
    bool matches(size_t size) const {
        return address && cleared && size == bytes && padded == ((bytes+16383)&~size_t(16383));
    }
    template<class Prepare, class Drop, class Zero, class Take, class Commit, class Reclaim>
    bool run(Gate &g, Prepare prepare, Drop drop, Zero zero, Take take, Commit commit, Reclaim reclaim) {
        *this = {};
        if (!g.active() || !prepare(*this)) return false;
        g.add(AllocAttempt);
        drop();
        zero(address, padded);
        cleared = true;
        take();
        g.add(ClearKiB, padded >> 10);
        if (g.active() && commit(*this)) {
            g.add(AllocAdopted);
        } else {
            reclaim(*this);
            g.add(AllocReclaimed);
        }
        *this = {};
        return true;
    }
};

// A CPU read can only defer an intermediate poll, never complete a job.
// After one deferral or an IRQ the owner must dispatch again under g.lock.
inline bool deferPoll(uint64_t fence, uint32_t current, uint64_t remainingUs,
                      bool irqChanged, bool alreadyDeferred) {
    return fence && fence <= UINT32_MAX && current && current < fence &&
           remainingUs > 1000 && !irqChanged && !alreadyDeferred;
}

#if !defined(KERNEL) && !defined(GK3_MAIN)
// Host reference model for client teardown and quota races.
struct ClientState {
    uint32_t live;
    uint32_t activeIpc;
    uint64_t usedBytes;
    uint64_t quotaBytes;

    void init(uint64_t quota) {
        __atomic_store_n(&live, 1U, __ATOMIC_RELEASE);
        __atomic_store_n(&activeIpc, 0U, __ATOMIC_RELEASE);
        usedBytes = 0ULL;
        quotaBytes = quota;
    }
    bool enterIpc() {
        __atomic_fetch_add(&activeIpc, 1U, __ATOMIC_ACQ_REL);
        if (__atomic_load_n(&live, __ATOMIC_ACQUIRE) == 0U) {
            __atomic_fetch_sub(&activeIpc, 1U, __ATOMIC_ACQ_REL);
            return false;
        }
        return true;
    }
    void leaveIpc() {
        __atomic_fetch_sub(&activeIpc, 1U, __ATOMIC_ACQ_REL);
    }
    void markClosed() {
        __atomic_store_n(&live, 0U, __ATOMIC_RELEASE);
    }
    bool isLive() const {
        return __atomic_load_n(&live, __ATOMIC_ACQUIRE) != 0U;
    }
    uint32_t inFlight() const {
        return __atomic_load_n(&activeIpc, __ATOMIC_ACQUIRE);
    }
};

// Explicitly initialized context passed between off-lock preflight and in-lock
// consumer. Call `reset()` immediately after raw IONew/malloc allocation.
struct Context {
    uint32_t kind;
    uint32_t flags;
    uint64_t bytes;
    uint32_t fence;
    uint64_t timeoutNs;
    void *preparedObj;
    int32_t waitStatus;
    uint8_t prepared;
    uint8_t adopted;
    uint8_t reclaimed;
    uint8_t reserved;

    void reset() {
        memset(this, 0, sizeof(*this));
    }
    void initAlloc(uint64_t reqBytes, uint32_t reqFlags) {
        reset();
        kind  = KindBoAlloc;
        bytes = reqBytes;
        flags = reqFlags;
    }
    void initWait(uint32_t reqFence, uint64_t reqTimeoutNs) {
        reset();
        kind      = KindWaitFence;
        fence     = reqFence;
        timeoutNs = reqTimeoutNs;
    }
};

// Off-lock BoAlloc preflight + in-lock adoption with guaranteed single-reclaim.
// Callbacks:
//   prepareFn(uint64_t bytes, uint32_t flags) -> void* (nullptr on failure)
//   lockFn() / unlockFn()                     -> acquires/releases IOKit client lock
//   adoptFn(void *obj, uint64_t bytes, uint32_t flags) -> bool (true if adopted)
//   reclaimFn(void *obj)                      -> frees unadopted obj (called off-lock)
template <class PrepareFn, class LockFn, class UnlockFn, class AdoptFn, class ReclaimFn>
Outcome runBoAllocPreflight(Gate &gate,
                            ClientState &client,
                            Context &ctx,
                            uint64_t reqBytes,
                            uint32_t reqFlags,
                            PrepareFn prepareFn,
                            LockFn lockFn,
                            UnlockFn unlockFn,
                            AdoptFn adoptFn,
                            ReclaimFn reclaimFn) {
    ctx.initAlloc(reqBytes, reqFlags);
    if (!gate.active()) {
        gate.add(BypassEarly);
        return BypassNotReady;
    }
    if (reqBytes == 0U) return BypassUnneeded;
    if (!client.enterIpc()) {
        gate.add(RaceClosed);
        return RejectedClosed;
    }

    gate.add(AllocAttempt);
    void *obj = prepareFn(reqBytes, reqFlags);
    if (!obj) {
        gate.add(AllocPrepFail);
        client.leaveIpc();
        return PrepareFailed;
    }
    ctx.preparedObj = obj;
    ctx.prepared = 1U;

    Outcome out = RejectedParams;
    lockFn();
    if (!client.isLive()) {
        gate.add(RaceClosed);
        out = RejectedClosed;
    } else if (ctx.kind != KindBoAlloc || ctx.bytes != reqBytes || ctx.flags != reqFlags) {
        out = RejectedParams;
    } else if (reqBytes > client.quotaBytes || client.usedBytes > client.quotaBytes - reqBytes) {
        gate.add(QuotaDenied);
        out = RejectedQuota;
    } else if (adoptFn(obj, reqBytes, reqFlags)) {
        client.usedBytes += reqBytes;
        ctx.adopted = 1U;
        ctx.preparedObj = nullptr;
        gate.add(AllocAdopted);
        out = Adopted;
    } else {
        out = RejectedParams;
    }
    unlockFn();

    // Guaranteed single reclaim off-lock if adoption did not take ownership.
    if (!ctx.adopted && ctx.preparedObj && !ctx.reclaimed) {
        reclaimFn(ctx.preparedObj);
        ctx.preparedObj = nullptr;
        ctx.reclaimed = 1U;
        gate.add(AllocReclaimed);
    }

    client.leaveIpc();
    return out;
}

// Off-lock non-zero WaitFence preflight + in-lock liveness revalidation.
// waitFn(uint32_t fence, uint64_t timeoutNs) returns:
//   0  -> completed
//   1  -> timed out
//  <0  -> error code
template <class WaitFn, class LockFn, class UnlockFn>
Outcome runWaitFencePreflight(Gate &gate,
                              ClientState &client,
                              Context &ctx,
                              uint32_t fence,
                              uint64_t timeoutNs,
                              WaitFn waitFn,
                              LockFn lockFn,
                              UnlockFn unlockFn) {
    ctx.initWait(fence, timeoutNs);
    if (!gate.active()) {
        gate.add(BypassEarly);
        return BypassNotReady;
    }
    if (timeoutNs == 0ULL) {
        gate.add(BypassPoll);
        return BypassZeroPoll;
    }
    if (!client.enterIpc()) {
        gate.add(RaceClosed);
        return RejectedClosed;
    }

    gate.add(WaitAttempt);
    const int32_t rc = waitFn(fence, timeoutNs);
    ctx.waitStatus = rc;

    Outcome out = WaitFailed;
    lockFn();
    if (!client.isLive()) {
        gate.add(RaceClosed);
        out = RejectedClosed;
    } else if (rc == 0) {
        gate.add(WaitDone);
        out = WaitCompleted;
    } else if (rc > 0) {
        gate.add(WaitTimeout);
        out = WaitTimedOut;
    } else {
        gate.add(WaitErr);
        out = WaitFailed;
    }
    unlockFn();

    client.leaveIpc();
    return out;
}

inline size_t formatLine(const Gate &g, char *buf, size_t n) {
    if (!buf || n == 0U) return 0U;
    const int w = snprintf(
        buf, n,
        "PF mode=%u rdy=%u bo=%llu/%llu/%llu wait=%llu/%llu/%llu/%llu race=%llu q=%llu byp=%llu/%llu",
        __atomic_load_n(&g.mode, __ATOMIC_ACQUIRE),
        __atomic_load_n(&g.ready, __ATOMIC_ACQUIRE),
        (unsigned long long)g.read(AllocAttempt),
        (unsigned long long)g.read(AllocAdopted),
        (unsigned long long)g.read(AllocReclaimed),
        (unsigned long long)g.read(WaitAttempt),
        (unsigned long long)g.read(WaitDone),
        (unsigned long long)g.read(WaitTimeout),
        (unsigned long long)g.read(WaitErr),
        (unsigned long long)g.read(RaceClosed),
        (unsigned long long)g.read(QuotaDenied),
        (unsigned long long)g.read(BypassEarly),
        (unsigned long long)g.read(BypassPoll));
    if (w < 0) {
        buf[0] = '\0';
        return 0U;
    }
    return static_cast<size_t>(w) >= n ? (n - 1U) : static_cast<size_t>(w);
}

#endif
} // namespace gkpreflight
