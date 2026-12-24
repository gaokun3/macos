// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunFrameTrace.h: Lock-free O(1) per-frame anonymous fence & presentation
// attribution ring.
//
// Privacy & safety contract:
//   - Zero pointers, addresses, pixel payloads, or user input contents recorded.
//   - Only anonymous monotonic surface generation IDs, fence sequence numbers,
//     monotonic submission epochs, and unified microsecond timestamps
//     (submit -> fenceReady -> copyStart -> copyEnd).
//   - O(1) worst-case hot-path lookup via 4-way set-associative atomic bucket
//     index (1 cache line, zero linear scan across 256 slots).
//   - Per-slot atomic seqlock (__atomic_* compiler builtins, zero STL) so
//     GPU submit, IRQ/retire, GOP present, and reader threads are data-race-free
//     even under concurrent access and 32-bit fence wrap-around.
//   - Missing/unpaired lifecycle stages are bucketed separately rather than
//     folded into valid P50/P95/P99 latency distributions.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::trace {

// 32-bit modular wrap-around comparison (true if a is logically after b).
inline bool fenceAfter(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b) > 0;
}

inline bool fenceAfterOrEqual(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b) >= 0;
}

// Unified anonymous surface generation allocator & monotonic microsecond base.
class AnonymousTimeline {
public:
    void reset(uint64_t baseRawUs = 0ULL) {
        __atomic_store_n(&surfaceGen_, 0U, __ATOMIC_RELEASE);
        __atomic_store_n(&baseUs_, baseRawUs, __ATOMIC_RELEASE);
        __atomic_store_n(&lastUs_, 0ULL, __ATOMIC_RELEASE);
    }

    uint32_t nextSurfaceGen() {
        uint32_t g = __atomic_fetch_add(&surfaceGen_, 1U, __ATOMIC_ACQ_REL) + 1U;
        if (g == 0U) {
            g = __atomic_fetch_add(&surfaceGen_, 1U, __ATOMIC_ACQ_REL) + 1U;
        }
        return g;
    }

    // Normalizes raw monotonic timestamp against a unified base and ensures
    // non-decreasing readings even across cross-core clock jitter.
    uint64_t normalizeUs(uint64_t rawNowUs) {
        uint64_t base = __atomic_load_n(&baseUs_, __ATOMIC_ACQUIRE);
        if (base == 0ULL && rawNowUs != 0ULL) {
            __atomic_compare_exchange_n(&baseUs_, &base, rawNowUs, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
            base = __atomic_load_n(&baseUs_, __ATOMIC_ACQUIRE);
        }
        const uint64_t rel = (rawNowUs >= base) ? (rawNowUs - base) : 0ULL;
        uint64_t prev = __atomic_load_n(&lastUs_, __ATOMIC_ACQUIRE);
        while (rel > prev) {
            if (__atomic_compare_exchange_n(&lastUs_, &prev, rel, true,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                return rel;
            }
        }
        return prev;
    }

private:
    uint32_t surfaceGen_ = 0U;
    uint64_t baseUs_ = 0ULL;
    uint64_t lastUs_ = 0ULL;
};

struct FrameRecord {
    uint64_t submitEpoch = 0;
    uint32_t surfaceGen = 0;
    uint32_t fenceSeq = 0;
    uint64_t submitUs = 0;
    uint64_t fenceReadyUs = 0;
    uint64_t copyStartUs = 0;
    uint64_t copyEndUs = 0;
    uint8_t  stageMask = 0; // bit0=submit, bit1=fenceReady, bit2=copyStart, bit3=copyEnd

    static constexpr uint8_t kStageSubmit     = 1U << 0;
    static constexpr uint8_t kStageFenceReady = 1U << 1;
    static constexpr uint8_t kStageCopyStart  = 1U << 2;
    static constexpr uint8_t kStageCopyEnd    = 1U << 3;
    static constexpr uint8_t kStageComplete   = 0x0fU;

    bool complete() const {
        return stageMask == kStageComplete &&
               fenceReadyUs >= submitUs &&
               copyStartUs >= fenceReadyUs &&
               copyEndUs >= copyStartUs;
    }

    uint32_t gpuWaitUs() const { return uint32_t(fenceReadyUs - submitUs); }
    uint32_t queueLagUs() const { return uint32_t(copyStartUs - fenceReadyUs); }
    uint32_t copyDurUs() const { return uint32_t(copyEndUs - copyStartUs); }
    uint32_t totalFrameUs() const { return uint32_t(copyEndUs - submitUs); }
};

struct LatencySummary {
    uint32_t completeFrames = 0;
    uint32_t unpairedFrames = 0;
    uint32_t droppedFrames = 0;
    uint32_t p50TotalUs = 0;
    uint32_t p95TotalUs = 0;
    uint32_t p99TotalUs = 0;
    uint32_t p50GpuWaitUs = 0;
    uint32_t p50CopyUs = 0;
    uint32_t maxTotalUs = 0;
    uint32_t wrapEvents = 0;
    uint32_t contentionSkips = 0;
    // Honest admission accounting: counters are observation-window values, not
    // a count of distinct real frames.  busyRejects = no slot could be
    // acquired; staleRejects = a delayed writer found a newer lap;
    // droppedFrames = accepted observations overwritten after the ring filled.
    uint32_t busyRejects = 0;
    uint32_t staleRejects = 0;
    uint32_t acceptedFrames = 0; // low 32 bits of accepted observations
    // Cumulative since reset: overwritten records that were NOT a valid
    // complete observation at the moment their slot was reused.  Unlike
    // droppedFrames (all rolling evictions, mostly healthy old frames), this
    // keeps missing-frame loss visible after the window rolls over.
    uint32_t evictedPartial = 0;
    // Subset of unpairedFrames in the current window: all four stage bits
    // were written but their order is not submit <= fence <= copyStart <= end.
    uint32_t orderRejects = 0;
};

template <size_t Capacity = 256U>
class FrameAttributionRing {
    static_assert((Capacity & (Capacity - 1U)) == 0U && Capacity >= 16U,
                  "Capacity must be a power of two >= 16");

    static constexpr size_t kWays = 4U;
    static constexpr size_t kBuckets = Capacity / kWays;

    struct Slot {
        uint32_t seq = 0U; // even = stable, odd = writer holds slot
        FrameRecord rec{};
    };

public:
    // Quiescent initialization only: never reset a live ring.
    void reset() {
        for (size_t i = 0; i < Capacity; ++i) {
            __atomic_store_n(&slots_[i].seq, 0U, __ATOMIC_RELAXED);
            slots_[i].rec = {};
        }
        for (size_t b = 0; b < kBuckets; ++b) {
            for (size_t w = 0; w < kWays; ++w) {
                __atomic_store_n(&buckets_[b][w], 0ULL, __ATOMIC_RELAXED);
            }
            __atomic_store_n(&bucketCursor_[b], 0U, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&submitTickets_, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&accepted_, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&busyRejects_, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&staleRejects_, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&evictedPartial_, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&lastFenceSeq_, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&hasFence_, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&wrapEvents_, 0U, __ATOMIC_RELEASE);
    }

    // Records a GPU submission and returns its monotonic 64-bit submitEpoch.
    // Return 0 if the slot is busy. Never spin on a preempted writer.
    uint64_t recordSubmit(uint32_t surfaceGen, uint32_t fenceSeq, uint64_t nowUs) {
        const uint64_t ticket = __atomic_fetch_add(&submitTickets_, 1ULL, __ATOMIC_ACQ_REL);
        const uint64_t epoch = ticket + 1ULL;
        const size_t idx = static_cast<size_t>(ticket & (Capacity - 1U));

        // Track 32-bit fence wrap-around (e.g., 0xFFFFFFFF -> 0x00000000).
        if (__atomic_exchange_n(&hasFence_, 1U, __ATOMIC_ACQ_REL) != 0U) {
            const uint32_t prevFence = __atomic_exchange_n(&lastFenceSeq_, fenceSeq, __ATOMIC_ACQ_REL);
            if (fenceSeq < prevFence && fenceAfter(fenceSeq, prevFence)) {
                __atomic_fetch_add(&wrapEvents_, 1U, __ATOMIC_RELAXED);
            }
        } else {
            __atomic_store_n(&lastFenceSeq_, fenceSeq, __ATOMIC_RELEASE);
        }

        uint32_t s;
        if (!tryAcquireSlot(idx, s)) {
            __atomic_fetch_add(&busyRejects_, 1ULL, __ATOMIC_RELAXED);
            return 0;
        }
        FrameRecord &r = slots_[idx].rec;
        // A delayed submitter must not overwrite a newer lap.
        if (r.submitEpoch >= epoch) {
            releaseSlot(idx, s);
            __atomic_fetch_add(&staleRejects_, 1ULL, __ATOMIC_RELAXED);
            return 0;
        }
        // The slot is ours (odd sequence): classify the record being replaced
        // before overwriting it.  A missing stage must not disappear silently
        // when the ring rolls over.
        if (__atomic_load_n(&r.submitEpoch, __ATOMIC_ACQUIRE) != 0ULL) {
            FrameRecord prev{};
            prev.submitUs = __atomic_load_n(&r.submitUs, __ATOMIC_ACQUIRE);
            prev.fenceReadyUs = __atomic_load_n(&r.fenceReadyUs, __ATOMIC_ACQUIRE);
            prev.copyStartUs = __atomic_load_n(&r.copyStartUs, __ATOMIC_ACQUIRE);
            prev.copyEndUs = __atomic_load_n(&r.copyEndUs, __ATOMIC_ACQUIRE);
            prev.stageMask = __atomic_load_n(&r.stageMask, __ATOMIC_ACQUIRE);
            if (!prev.complete()) __atomic_fetch_add(&evictedPartial_, 1ULL, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&r.submitEpoch, epoch, __ATOMIC_RELEASE);
        __atomic_store_n(&r.surfaceGen, surfaceGen, __ATOMIC_RELEASE);
        __atomic_store_n(&r.fenceSeq, fenceSeq, __ATOMIC_RELEASE);
        __atomic_store_n(&r.submitUs, nowUs, __ATOMIC_RELEASE);
        __atomic_store_n(&r.fenceReadyUs, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&r.copyStartUs, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&r.copyEndUs, 0ULL, __ATOMIC_RELEASE);
        __atomic_store_n(&r.stageMask, FrameRecord::kStageSubmit, __ATOMIC_RELEASE);
        releaseSlot(idx, s);
        __atomic_fetch_add(&accepted_, 1ULL, __ATOMIC_RELEASE);

        insertBucket(fenceSeq, idx);
        return epoch;
    }

    // O(1) lookup by fenceSeq (backward-compatible signature).
    bool recordFenceReady(uint32_t fenceSeq, uint64_t nowUs) {
        return updateStage(fenceSeq, false, 0U, false, 0ULL,
                           FrameRecord::kStageFenceReady, nowUs);
    }

    // O(1) lookup paired by both surfaceGen and fenceSeq.
    bool recordFenceReady(uint32_t surfaceGen, uint32_t fenceSeq, uint64_t nowUs) {
        return updateStage(fenceSeq, true, surfaceGen, false, 0ULL,
                           FrameRecord::kStageFenceReady, nowUs);
    }

    // O(1) lookup paired by exact 64-bit submitEpoch and fenceSeq (immune to reuse/wrap).
    bool recordFenceReadyByEpoch(uint64_t submitEpoch, uint32_t fenceSeq, uint64_t nowUs) {
        return updateStage(fenceSeq, false, 0U, true, submitEpoch,
                           FrameRecord::kStageFenceReady, nowUs);
    }

    bool recordCopyStart(uint32_t surfaceGen, uint32_t fenceSeq, uint64_t nowUs) {
        return updateStage(fenceSeq, true, surfaceGen, false, 0ULL,
                           FrameRecord::kStageCopyStart, nowUs);
    }

    bool recordCopyEnd(uint32_t surfaceGen, uint32_t fenceSeq, uint64_t nowUs) {
        return updateStage(fenceSeq, true, surfaceGen, false, 0ULL,
                           FrameRecord::kStageCopyEnd, nowUs);
    }

    // Lock-free snapshot summary: never blocks writers; skips torn slots cleanly.
    // The caller supplies three Capacity-sized scratch arrays so a kernel
    // caller can keep large temporaries out of its thread stack.  Calls are
    // read-only and may run concurrently with writers; do not call reset()
    // or another summarizeWith() sharing the same scratch concurrently.
    LatencySummary summarizeWith(uint32_t *totals, uint32_t *waits,
                                 uint32_t *copies) const {
        LatencySummary s{};
        // Epoch tickets can have gaps (busy/stale rejects) and are not an
        // accepted-sample count.  Only successfully written observations count.
        const uint64_t accepted = __atomic_load_n(&accepted_, __ATOMIC_ACQUIRE);
        s.droppedFrames = (accepted > Capacity) ? static_cast<uint32_t>(accepted - Capacity) : 0U;
        s.busyRejects = static_cast<uint32_t>(__atomic_load_n(&busyRejects_, __ATOMIC_ACQUIRE));
        s.staleRejects = static_cast<uint32_t>(__atomic_load_n(&staleRejects_, __ATOMIC_ACQUIRE));
        s.acceptedFrames = static_cast<uint32_t>(accepted);
        s.wrapEvents = __atomic_load_n(&wrapEvents_, __ATOMIC_ACQUIRE);
        s.evictedPartial = static_cast<uint32_t>(
            __atomic_load_n(&evictedPartial_, __ATOMIC_ACQUIRE));

        uint32_t n = 0U;

        // Scan every physical slot: rejects leave epoch/idx gaps, so the
        // populated slots are not necessarily a prefix of the array.
        for (size_t i = 0; i < Capacity; ++i) {
            FrameRecord snap{};
            if (!readSlotSnapshot(i, snap)) {
                ++s.contentionSkips;
                continue;
            }
            if (snap.submitEpoch == 0U) {
                continue;
            }
            if (snap.stageMask == FrameRecord::kStageComplete && !snap.complete())
                ++s.orderRejects;
            if (!snap.complete()) {
                ++s.unpairedFrames;
                continue;
            }
            const uint32_t t = snap.totalFrameUs();
            totals[n] = t;
            waits[n]  = snap.gpuWaitUs();
            copies[n] = snap.copyDurUs();
            if (t > s.maxTotalUs) s.maxTotalUs = t;
            ++n;
        }
        s.completeFrames = n;
        if (n == 0U) return s;

        insertionSort(totals, n);
        insertionSort(waits, n);
        insertionSort(copies, n);
        s.p50TotalUs   = percentile(totals, n, 50U);
        s.p95TotalUs   = percentile(totals, n, 95U);
        s.p99TotalUs   = percentile(totals, n, 99U);
        s.p50GpuWaitUs = percentile(waits, n, 50U);
        s.p50CopyUs    = percentile(copies, n, 50U);
        return s;
    }

    // Convenience wrapper for host/test callers (stack arrays).  Kernel code
    // uses summarizeWith() with storage it owns.
    LatencySummary summarize() const {
        uint32_t totals[Capacity]{};
        uint32_t waits[Capacity]{};
        uint32_t copies[Capacity]{};
        return summarizeWith(totals, waits, copies);
    }

private:
    static uint64_t packEntry(uint32_t fenceSeq, size_t idx) {
        return (static_cast<uint64_t>(fenceSeq) << 32U) | static_cast<uint64_t>(idx + 1U);
    }

    bool tryAcquireSlot(size_t idx, uint32_t &s) {
        s = __atomic_load_n(&slots_[idx].seq, __ATOMIC_ACQUIRE);
        return !(s & 1U) && __atomic_compare_exchange_n(&slots_[idx].seq, &s, s + 1U,
                                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    void releaseSlot(size_t idx, uint32_t oldEvenSeq) {
        __atomic_store_n(&slots_[idx].seq, oldEvenSeq + 2U, __ATOMIC_RELEASE);
    }

    bool readSlotSnapshot(size_t idx, FrameRecord &out) const {
        for (unsigned attempt = 0U; attempt < 8U; ++attempt) {
            const uint32_t s1 = __atomic_load_n(&slots_[idx].seq, __ATOMIC_ACQUIRE);
            if ((s1 & 1U) != 0U) {
                continue;
            }
            // A sequence retry cannot undo a C++ data race on a plain struct
            // copy. Acquire each field so observing a newer store also orders
            // the odd sequence before the final sequence check.
            const auto &r = slots_[idx].rec;
            out.submitEpoch = __atomic_load_n(&r.submitEpoch, __ATOMIC_ACQUIRE);
            out.surfaceGen = __atomic_load_n(&r.surfaceGen, __ATOMIC_ACQUIRE);
            out.fenceSeq = __atomic_load_n(&r.fenceSeq, __ATOMIC_ACQUIRE);
            out.submitUs = __atomic_load_n(&r.submitUs, __ATOMIC_ACQUIRE);
            out.fenceReadyUs = __atomic_load_n(&r.fenceReadyUs, __ATOMIC_ACQUIRE);
            out.copyStartUs = __atomic_load_n(&r.copyStartUs, __ATOMIC_ACQUIRE);
            out.copyEndUs = __atomic_load_n(&r.copyEndUs, __ATOMIC_ACQUIRE);
            out.stageMask = __atomic_load_n(&r.stageMask, __ATOMIC_ACQUIRE);
            const uint32_t s2 = __atomic_load_n(&slots_[idx].seq, __ATOMIC_ACQUIRE);
            if (s1 == s2) {
                return true;
            }
        }
        return false;
    }

    void insertBucket(uint32_t fenceSeq, size_t idx) {
        const size_t b = static_cast<size_t>(fenceSeq & (kBuckets - 1U));
        const uint64_t packed = packEntry(fenceSeq, idx);
        // Overwrite existing way with same fenceSeq if present, else round-robin way.
        for (size_t w = 0U; w < kWays; ++w) {
            const uint64_t cur = __atomic_load_n(&buckets_[b][w], __ATOMIC_RELAXED);
            if (cur == 0ULL || static_cast<uint32_t>(cur >> 32U) == fenceSeq) {
                __atomic_store_n(&buckets_[b][w], packed, __ATOMIC_RELEASE);
                return;
            }
        }
        const uint32_t way = __atomic_fetch_add(&bucketCursor_[b], 1U, __ATOMIC_RELAXED) &
                             static_cast<uint32_t>(kWays - 1U);
        __atomic_store_n(&buckets_[b][way], packed, __ATOMIC_RELEASE);
    }

    bool updateStage(uint32_t fenceSeq,
                     bool checkGen, uint32_t surfaceGen,
                     bool checkEpoch, uint64_t submitEpoch,
                     uint8_t stageBit, uint64_t nowUs) {
        // Direct O(1) lookup via 4-way bucket (at most 4 integer comparisons).
        const size_t b = static_cast<size_t>(fenceSeq & (kBuckets - 1U));
        size_t bestIdx = Capacity;
        uint64_t bestEpoch = 0ULL;

        // If exact epoch is given, slot index is directly (submitEpoch - 1) & (Capacity - 1)!
        if (checkEpoch && !submitEpoch) return false;
        if (checkEpoch) {
            const size_t directIdx = static_cast<size_t>((submitEpoch - 1ULL) & (Capacity - 1U));
            return tryApplyToSlot(directIdx, fenceSeq, checkGen, surfaceGen,
                                  true, submitEpoch, stageBit, nowUs);
        }

        for (size_t w = 0U; w < kWays; ++w) {
            const uint64_t e = __atomic_load_n(&buckets_[b][w], __ATOMIC_ACQUIRE);
            if (e == 0ULL) continue;
            if (static_cast<uint32_t>(e >> 32U) != fenceSeq) continue;
            const size_t idx = static_cast<size_t>((e & 0xFFFFFFFFULL) - 1ULL);
            if (idx >= Capacity) continue;

            FrameRecord snap{};
            if (!readSlotSnapshot(idx, snap)) continue;
            if (snap.fenceSeq != fenceSeq) continue;
            if (checkGen && snap.surfaceGen != surfaceGen) continue;
            if (snap.submitEpoch >= bestEpoch) {
                bestEpoch = snap.submitEpoch;
                bestIdx = idx;
            }
        }

        if (bestIdx >= Capacity) {
            return false;
        }
        return tryApplyToSlot(bestIdx, fenceSeq, checkGen, surfaceGen,
                              true, bestEpoch, stageBit, nowUs);
    }

    bool tryApplyToSlot(size_t idx, uint32_t fenceSeq,
                        bool checkGen, uint32_t surfaceGen,
                        bool checkEpoch, uint64_t submitEpoch,
                        uint8_t stageBit, uint64_t nowUs) {
        uint32_t s;
        if (!tryAcquireSlot(idx, s)) return false;
        FrameRecord &r = slots_[idx].rec;
        bool ok = false;
        if (r.submitEpoch != 0ULL &&
            r.fenceSeq == fenceSeq &&
            (!checkGen || r.surfaceGen == surfaceGen) &&
            (!checkEpoch || r.submitEpoch == submitEpoch) &&
            (r.stageMask & stageBit) == 0U) {
            if (stageBit == FrameRecord::kStageFenceReady) {
                __atomic_store_n(&r.fenceReadyUs, nowUs, __ATOMIC_RELEASE);
            } else if (stageBit == FrameRecord::kStageCopyStart) {
                __atomic_store_n(&r.copyStartUs, nowUs, __ATOMIC_RELEASE);
            } else if (stageBit == FrameRecord::kStageCopyEnd) {
                __atomic_store_n(&r.copyEndUs, nowUs, __ATOMIC_RELEASE);
            }
            __atomic_store_n(&r.stageMask, uint8_t(r.stageMask | stageBit), __ATOMIC_RELEASE);
            ok = true;
        }
        releaseSlot(idx, s);
        return ok;
    }

    static void insertionSort(uint32_t *a, uint32_t n) {
        for (uint32_t i = 1U; i < n; ++i) {
            const uint32_t key = a[i];
            uint32_t j = i;
            while (j > 0U && a[j - 1U] > key) {
                a[j] = a[j - 1U];
                --j;
            }
            a[j] = key;
        }
    }

    static uint32_t percentile(const uint32_t *sorted, uint32_t n, uint32_t pct) {
        const uint32_t idx = ((n - 1U) * pct) / 100U;
        return sorted[idx];
    }

    Slot slots_[Capacity]{};
    uint64_t buckets_[kBuckets][kWays]{};
    uint32_t bucketCursor_[kBuckets]{};
    uint64_t submitTickets_ = 0ULL;
    uint64_t accepted_ = 0ULL;
    uint64_t busyRejects_ = 0ULL;
    uint64_t staleRejects_ = 0ULL;
    uint64_t evictedPartial_ = 0ULL;
    uint32_t lastFenceSeq_ = 0U;
    uint32_t hasFence_ = 0U;
    uint32_t wrapEvents_ = 0U;
};

} // namespace gaokun::trace
