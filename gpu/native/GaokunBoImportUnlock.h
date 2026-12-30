// SPDX-License-Identifier: BSD-2-Clause-Patent
// Off-lock BoImport staging policy & orchestration (R4 g.lock reduction).
//
// Runs IOMemoryDescriptor::withAddressRange(), prepare(), span allocation, and
// physical-segment walking into a caller-private NativeAdrenoMemory OUTSIDE
// g.lock, taking g.lock only for the O(1) slot adoption & handle publication
// (and unwinding staged.release() outside g.lock on racing close or full table).
// Any staged import whose IOMemoryDescriptor::complete() fails during either
// prepare failure or off-lock unwind is transferred under g.lock into a bounded
// persistent quarantine bank (kMaxOffLockQuarantined) whose reservation budget
// guarantees no stack-drop leak and rejects new off-lock imports once full.
// Default-on; pass boot-arg gk-import-unlock=0 to restore legacy locked importBo.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace gkimp {

enum Stat : unsigned {
    Ok = 0u,
    Unwind = 1u,
    PrepFail = 2u,
    LockedFallback = 3u,
    Quarantined = 4u,
    QuarantineFull = 5u,
    Count = 6u,
};

constexpr uint64_t kMaxImportBytes = 1ULL << 28; // NativeAdrenoAbiMaxBoBytesShift (256 MiB)
constexpr uint32_t kMaxOffLockQuarantined = 64u;
static_assert(kMaxOffLockQuarantined < 0x8000u, "quarantine cap must fit in 16-bit packed counters");

constexpr bool validImportRequest(uint64_t address, uint64_t bytes,
                                  uint64_t maxBytes = kMaxImportBytes) {
    return address != 0ULL && bytes != 0ULL && ((address | bytes) & 4095ULL) == 0ULL &&
           bytes <= maxBytes && address <= ~0ULL - bytes;
}

inline void bump(volatile uint32_t *stats, Stat which) {
    if (stats && which < Count)
        __atomic_add_fetch(&stats[which], 1u, __ATOMIC_RELAXED);
}

// Atomic reservation tracker guaranteeing (quarantined + inflight <= cap).
// Every reserved off-lock import that hits a complete() failure is therefore
// mathematically guaranteed a free slot in the persistent quarantine bank, and
// once quarantined == cap all new off-lock imports fail fast with kNoResources.
struct QuarantineBudget {
    uint32_t state = 0u; // [31:16] = quarantined, [15:0] = inflight

    uint32_t quarantined() const {
        return __atomic_load_n(&state, __ATOMIC_ACQUIRE) >> 16;
    }

    uint32_t inflight() const {
        return __atomic_load_n(&state, __ATOMIC_ACQUIRE) & 0xFFFFu;
    }

    bool tryReserve(uint32_t cap = kMaxOffLockQuarantined) {
        uint32_t cur = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
        for (;;) {
            const uint32_t q = cur >> 16;
            const uint32_t inf = cur & 0xFFFFu;
            if (q + inf >= cap) return false;
            const uint32_t next = cur + 1u;
            if (__atomic_compare_exchange_n(&state, &cur, next, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return true;
            }
        }
    }

    void finish(bool becameQuarantined) {
        if (becameQuarantined) {
            // Atomically convert 1 inflight reservation into 1 quarantined slot.
            __atomic_fetch_add(&state, (1u << 16) - 1u, __ATOMIC_ACQ_REL);
        } else {
            __atomic_fetch_sub(&state, 1u, __ATOMIC_RELEASE);
        }
    }
};

struct Mode {
    // 0 = uninitialized, 1 = disabled (gk-import-unlock=0), 2 = enabled (default).
    unsigned state = 0u;

    template <class Parse>
    bool enabled(Parse parse) {
        const unsigned cached = __atomic_load_n(&state, __ATOMIC_ACQUIRE);
        if (cached)
            return cached == 2u;
        unsigned val = 1u;
        (void)parse("gk-import-unlock", &val, sizeof(val));
        const unsigned resolved = val != 0u ? 2u : 1u;
        __atomic_store_n(&state, resolved, __ATOMIC_RELEASE);
        return resolved == 2u;
    }
};

// Orchestrates off-lock BoImport without holding g.lock across VM wiring or
// span kalloc. Callbacks:
//   canStart()                        - advisory atomic live_ && !draining_ check
//   prepare(uint32_t &prepStage)      - runs staged.importTask(...) off-lock
//   lock()                            - acquires g.lock
//   adopt(prepRc, prepStage, adopted) - under g.lock: verifies live_ && !draining_
//                                       and calls core_->adoptImportedBo(...)
//   unlock()                          - releases g.lock + notifies display gate
//   needsUnwind()                     - true iff staged.backed() && !staged.quarantined()
//   isQuarantined()                   - true iff staged.quarantined()
//   releaseStaged()                   - runs staged.release() off-lock, returning Status
//   quarantineStaged()                - under g.lock: transfers quarantined staged into
//                                       the persistent quarantine bank (returns bool)
template <class Status, Status kOk, Status kNotReady, Status kBadArg, Status kNoResources,
          class CanStart, class Prepare, class Lock, class Adopt,
          class Unlock, class NeedsUnwind, class IsQuarantined,
          class ReleaseStaged, class QuarantineStaged>
inline Status runOffLock(uint64_t address, uint64_t bytes, uint64_t maxBytes,
                         volatile uint32_t *stats,
                         QuarantineBudget &budget,
                         CanStart canStart, Prepare prepare, Lock lock,
                         Adopt adopt, Unlock unlock,
                         NeedsUnwind needsUnwind, IsQuarantined isQuarantined,
                         ReleaseStaged releaseStaged, QuarantineStaged quarantineStaged,
                         uint32_t quarantineCap = kMaxOffLockQuarantined) {
    if (!validImportRequest(address, bytes, maxBytes)) {
        bool adopted = false;
        lock();
        const Status rc = adopt(kBadArg, 1u, adopted);
        unlock();
        bump(stats, PrepFail);
        return rc;
    }
    if (!canStart())
        return kNotReady;

    if (!budget.tryReserve(quarantineCap)) {
        bool adopted = false;
        lock();
        const Status rc = adopt(kNoResources, 2u, adopted);
        unlock();
        bump(stats, QuarantineFull);
        return rc;
    }

    uint32_t prepStage = 0u;
    const Status prepRc = prepare(prepStage);

    bool adopted = false;
    bool becameQuarantined = false;
    lock();
    const Status rc = adopt(prepRc, prepStage, adopted);
    if (!adopted && isQuarantined()) {
        (void)quarantineStaged();
        becameQuarantined = true;
    }
    unlock();

    if (!adopted && !becameQuarantined && needsUnwind()) {
        const Status unwindRc = releaseStaged();
        if (unwindRc != kOk || isQuarantined()) {
            lock();
            (void)quarantineStaged();
            unlock();
            becameQuarantined = true;
        }
        bump(stats, Unwind);
    }

    if (becameQuarantined) {
        bump(stats, Quarantined);
    } else if (adopted && rc == kOk) {
        bump(stats, Ok);
    } else if (prepRc != kOk) {
        bump(stats, PrepFail);
    }
    budget.finish(becameQuarantined);
    return rc;
}

} // namespace gkimp
