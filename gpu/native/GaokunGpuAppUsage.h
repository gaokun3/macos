// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ host-testable per-process GPU time accounting for AGXDeviceUserClient
// (IORegistry IOUserClientCreator + AppUsage[].accumulatedGPUTime) and XNU
// coalition gpu_time (ml_gpu_stat_update). Strictly integer-only (-mgeneral-regs-only).
//
// Lifetime safety: ClientSlot objects live in an immortal static LedgerPool (.bss)
// indexed by a monotonic 64-bit 4-state generation token (gen % 4: 0=FREE, 1=INIT,
// 2=LIVE, 3=CLOSING). OSSerializer::forTarget() (which does not retain its void*
// target) and NativeAdrenoSubmit::Job hold only (ClientSlot*, expectedGen), making
// use-after-free and cross-client ABA reuse impossible even if copyProperty("AppUsage")
// outlives AGXDeviceUserClient::free().
//
// Completion accounting: CompletionLog associates hardware CACHE_FLUSH_TS IRQ
// timestamps with observed completed fence IDs. Both NativeAdrenoSubmit::wait() and
// retireCompleted() retire all completed jobs in ascending ring order via retireUpTo()
// and RingTimeline::retireBatch(), giving order-independent attribution for both
// per-fence IRQs and hardware-coalesced bursts.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::appusage {

// Single-job accounting ceiling matches NativeAdrenoUserClient::releaseAll() timeout (2 s).
constexpr uint64_t kMaxSingleJobNs    = 2000000000ULL;
constexpr size_t   kCreatorBytes      = 48u;
constexpr size_t   kMaxClients        = 256u;
constexpr size_t   kCompletionLogSize = 64u;
constexpr size_t   kMaxRetireBatch    = 32u;

static_assert((kCompletionLogSize & (kCompletionLogSize - 1u)) == 0u,
              "kCompletionLogSize must be a power of two");

constexpr bool fenceBefore(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b) < 0;
}

constexpr bool fenceAtOrBefore(uint32_t a, uint32_t b) {
    return static_cast<int32_t>(a - b) <= 0;
}

inline void formatCreator(int32_t pid, const char *name, char out[kCreatorBytes]) {
    if (!out) return;
    size_t pos = 0;
    const auto put = [&](char c) {
        if (pos + 1 < kCreatorBytes) out[pos++] = c;
    };
    const auto putStr = [&](const char *s) {
        if (!s) return;
        for (; *s && pos + 1 < kCreatorBytes; ++s) out[pos++] = *s;
    };

    putStr("pid ");
    uint64_t mag = 0;
    if (pid < 0) {
        put('-');
        mag = uint64_t(-(int64_t(pid)));
    } else {
        mag = uint64_t(pid);
    }
    char digits[20]{};
    unsigned nd = 0;
    do {
        digits[nd++] = char('0' + (mag % 10u));
        mag /= 10u;
    } while (mag && nd < sizeof(digits));
    while (nd) put(digits[--nd]);

    putStr(", ");
    putStr((name && name[0]) ? name : "unknown");
    out[pos] = '\0';
}

struct ClientLedger {
    int32_t  pid                = 0;
    char     creator[kCreatorBytes]{};
    uint32_t queueCount         = 1u;
    uint64_t accumulatedGpuNs   = 0ULL;
    uint64_t pendingCoalitionNs = 0ULL;
    uint64_t lastSubmittedNs    = 0ULL;

    void init(int32_t p, const char *name) {
        pid = p;
        formatCreator(p, name, creator);
        __atomic_store_n(&queueCount, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&accumulatedGpuNs, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&pendingCoalitionNs, 0ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&lastSubmittedNs, 0ULL, __ATOMIC_RELAXED);
    }

    void addGpuTime(uint64_t deltaNs) {
        if (!deltaNs) return;
        __atomic_fetch_add(&accumulatedGpuNs, deltaNs, __ATOMIC_RELAXED);
        __atomic_fetch_add(&pendingCoalitionNs, deltaNs, __ATOMIC_RELAXED);
    }

    void noteSubmitted(uint64_t submitNs) {
        if (!submitNs) return;
        uint64_t cur = __atomic_load_n(&lastSubmittedNs, __ATOMIC_RELAXED);
        while (submitNs > cur &&
               !__atomic_compare_exchange_n(&lastSubmittedNs, &cur, submitNs, true,
                                            __ATOMIC_RELAXED, __ATOMIC_RELAXED)) {
        }
    }

    uint64_t readAccumulatedGpuNs() const {
        return __atomic_load_n(&accumulatedGpuNs, __ATOMIC_RELAXED);
    }

    uint64_t readLastSubmittedNs() const {
        return __atomic_load_n(&lastSubmittedNs, __ATOMIC_RELAXED);
    }

    uint32_t readQueueCount() const {
        const uint32_t q = __atomic_load_n(&queueCount, __ATOMIC_RELAXED);
        return q ? q : 1u;
    }

    void setQueueCount(uint32_t n) {
        __atomic_store_n(&queueCount, n ? n : 1u, __ATOMIC_RELAXED);
    }

    // Caller MUST verify current_task() == ownerTask before passing this delta
    // to XNU ml_gpu_stat_update() so kernel_task is never billed for user work.
    uint64_t drainPendingCoalitionNs() {
        return __atomic_exchange_n(&pendingCoalitionNs, 0ULL, __ATOMIC_ACQ_REL);
    }
};

struct ClientSlot {
    // 4-state monotonic generation (mod 4):
    //   0 = FREE, 1 = INIT, 2 = LIVE, 3 = CLOSING (stops OSSerializer & retire
    //   on clientClose while keeping the slot unrecycled until free() so racing
    //   run() coalition flushes never touch another client's slot).
    uint64_t     gen = 0ULL;
    ClientLedger ledger{};
};

struct LedgerPool {
    ClientSlot slots[kMaxClients]{};

    static bool isLiveGen(uint64_t gen) {
        return gen != 0ULL && (gen & 3ULL) == 2ULL;
    }

    // Lock-free acquisition of an immortal slot. Returns nullptr (outGen=0) when full.
    ClientSlot *acquire(int32_t pid, const char *name, uint64_t &outGen) {
        outGen = 0ULL;
        for (size_t i = 0; i < kMaxClients; ++i) {
            uint64_t g = __atomic_load_n(&slots[i].gen, __ATOMIC_ACQUIRE);
            if ((g & 3ULL) != 0ULL) continue; // INIT, LIVE, or CLOSING
            if (__atomic_compare_exchange_n(&slots[i].gen, &g, g + 1ULL, false,
                                            __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
                slots[i].ledger.init(pid, name);
                const uint64_t liveGen = g + 2ULL;
                __atomic_store_n(&slots[i].gen, liveGen, __ATOMIC_RELEASE);
                outGen = liveGen;
                return &slots[i];
            }
        }
        return nullptr;
    }

    // Called on clientClose(): transitions LIVE (g%4==2) -> CLOSING (g+1, %4==3).
    // Immediately invalidates OSSerializer & retireSlot while blocking slot reuse until free().
    void markClosing(ClientSlot *slot, uint64_t expectedGen) {
        if (!slot || !isLiveGen(expectedGen)) return;
        uint64_t expected = expectedGen;
        (void)__atomic_compare_exchange_n(&slot->gen, &expected, expectedGen + 1ULL, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    // Called ONLY on mount() failure or AGXDeviceUserClient::free() (zero live methods):
    // transitions LIVE (g%4==2) or CLOSING (g+1, %4==3) -> FREE (g+2, %4==0).
    void release(ClientSlot *slot, uint64_t expectedGen) {
        if (!slot || !isLiveGen(expectedGen)) return;
        const uint64_t freeGen = expectedGen + 2ULL;
        uint64_t expected = expectedGen;
        if (__atomic_compare_exchange_n(&slot->gen, &expected, freeGen, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
            return;
        }
        expected = expectedGen + 1ULL;
        (void)__atomic_compare_exchange_n(&slot->gen, &expected, freeGen, false,
                                          __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    // Lock-free tear-proof snapshot for OSSerializer callbacks.
    // Returns false if the client closed or the slot was recycled before/during the read.
    static bool readSnapshot(const ClientSlot *slot, uint64_t expectedGen,
                             uint64_t &outGpuNs, uint32_t &outQueueCount,
                             uint64_t &outLastSubmittedNs) {
        if (!slot || !isLiveGen(expectedGen)) return false;
        if (__atomic_load_n(&slot->gen, __ATOMIC_ACQUIRE) != expectedGen) return false;
        const uint64_t gpuNs = slot->ledger.readAccumulatedGpuNs();
        const uint32_t qCnt = slot->ledger.readQueueCount();
        const uint64_t lastSubNs = slot->ledger.readLastSubmittedNs();
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&slot->gen, __ATOMIC_ACQUIRE) != expectedGen) return false;
        outGpuNs = gpuNs;
        outQueueCount = qCnt;
        outLastSubmittedNs = lastSubNs;
        return true;
    }

    static bool readSnapshot(const ClientSlot *slot, uint64_t expectedGen,
                             uint64_t &outGpuNs, uint32_t &outQueueCount) {
        uint64_t ignoredLastSubNs = 0ULL;
        return readSnapshot(slot, expectedGen, outGpuNs, outQueueCount, ignoredLastSubNs);
    }

    static void noteSubmittedIfLive(ClientSlot *slot, uint64_t expectedGen, uint64_t submitNs) {
        if (!slot || !submitNs || !isLiveGen(expectedGen)) return;
        if (__atomic_load_n(&slot->gen, __ATOMIC_ACQUIRE) != expectedGen) return;
        slot->ledger.noteSubmitted(submitNs);
    }

    static void addGpuTimeIfLive(ClientSlot *slot, uint64_t expectedGen, uint64_t deltaNs) {
        if (!slot || !deltaNs || !isLiveGen(expectedGen)) return;
        if (__atomic_load_n(&slot->gen, __ATOMIC_ACQUIRE) != expectedGen) return;
        slot->ledger.addGpuTime(deltaNs);
    }
};

// Single-producer (GPU primary IRQ) / multi-reader lock-free fence completion log.
// Records the earliest observed timestamp for each monotonically advancing hardware
// completed fence so software retirement timing never distorts per-fence attribution.
struct CompletionSlot {
    uint32_t seq   = 0u; // seqlock: 0=empty, odd=writing, even=stable
    uint32_t fence = 0u;
    uint64_t ticks = 0ULL;
};

struct CompletionLog {
    CompletionSlot slots[kCompletionLogSize]{};
    uint32_t       writeIdx          = 0u;
    uint32_t       lastRecordedFence = 0u;

    void record(uint32_t completedFence, uint64_t ticks) {
        if (!completedFence || !ticks) return;
        if (lastRecordedFence && !fenceBefore(lastRecordedFence, completedFence)) {
            // Preserve the earliest IRQ timestamp for an already-recorded fence.
            return;
        }
        lastRecordedFence = completedFence;
        CompletionSlot &s = slots[writeIdx & (kCompletionLogSize - 1u)];
        const uint32_t seq = __atomic_load_n(&s.seq, __ATOMIC_RELAXED);
        __atomic_store_n(&s.seq, seq + 1u, __ATOMIC_RELAXED);
        // Full release fence (ARM64 dmb ish) ensures seq=odd becomes visible BEFORE
        // the relaxed payload stores below (stlr alone does not block later stores from
        // moving before it on ARM64).
        __atomic_thread_fence(__ATOMIC_RELEASE);
        __atomic_store_n(&s.fence, completedFence, __ATOMIC_RELAXED);
        __atomic_store_n(&s.ticks, ticks, __ATOMIC_RELAXED);
        __atomic_store_n(&s.seq, seq + 2u, __ATOMIC_RELEASE);
        ++writeIdx;
    }

    // Finds the earliest recorded entry whose fence >= targetFence.
    // Separate per-fence IRQs match exact fence == targetFence; hardware-coalesced IRQs
    // return the shared coalesced upper-bound fence for all jobs completed in that IRQ.
    bool lookupUpperBound(uint32_t targetFence, uint32_t &outRecFence, uint64_t &outTicks) const {
        if (!targetFence) return false;
        bool found = false;
        uint32_t bestFence = 0u;
        uint64_t bestTicks = 0ULL;
        for (size_t i = 0; i < kCompletionLogSize; ++i) {
            const CompletionSlot &s = slots[i];
            uint32_t f = 0u;
            uint64_t t = 0ULL;
            bool ok = false;
            for (unsigned tries = 0; tries < 3u; ++tries) {
                const uint32_t s1 = __atomic_load_n(&s.seq, __ATOMIC_ACQUIRE);
                if (!s1 || (s1 & 1u)) continue;
                f = __atomic_load_n(&s.fence, __ATOMIC_RELAXED);
                t = __atomic_load_n(&s.ticks, __ATOMIC_RELAXED);
                __atomic_thread_fence(__ATOMIC_ACQUIRE);
                const uint32_t s2 = __atomic_load_n(&s.seq, __ATOMIC_ACQUIRE);
                if (s1 == s2) { ok = true; break; }
            }
            if (!ok || !f || !t) continue;
            if (!fenceAtOrBefore(targetFence, f)) continue;
            if (!found || fenceBefore(f, bestFence) || (f == bestFence && t < bestTicks)) {
                found = true;
                bestFence = f;
                bestTicks = t;
            }
        }
        if (!found) return false;
        outRecFence = bestFence;
        outTicks = bestTicks;
        return true;
    }
};

struct RetireEntry {
    ClientSlot *slot       = nullptr;
    uint64_t    gen        = 0ULL;
    uint64_t    submitNs   = 0ULL;
    uint64_t    stampNs    = 0ULL;
    uint32_t    fence      = 0u;
    uint32_t    stampFence = 0u;
    bool        hasStamp   = false;
};

// Serializes non-overlapping GPU execution slices across all clients sharing
// the single Adreno 690 FIFO ring so sum(delta) <= wall interval (% GPU <= 100%).
struct RingTimeline {
    uint64_t lastRetiredEndNs = 0ULL;

    uint64_t retire(ClientLedger *client, uint64_t submitNs,
                    uint64_t nowNs, uint64_t irqEndNs = 0ULL) {
        if (!submitNs || nowNs <= submitNs) return 0ULL;
        uint64_t endNs = nowNs;
        if (irqEndNs >= submitNs && irqEndNs < nowNs) {
            endNs = irqEndNs;
        }
        const uint64_t execStart = submitNs > lastRetiredEndNs ? submitNs : lastRetiredEndNs;
        if (endNs > lastRetiredEndNs) {
            lastRetiredEndNs = endNs;
        }
        if (endNs <= execStart) return 0ULL;
        uint64_t delta = endNs - execStart;
        if (delta > kMaxSingleJobNs) delta = kMaxSingleJobNs;
        if (client) client->addGpuTime(delta);
        return delta;
    }

    uint64_t retireSlot(ClientSlot *slot, uint64_t expectedGen, uint64_t submitNs,
                        uint64_t nowNs, uint64_t irqEndNs = 0ULL) {
        const uint64_t delta = retire(nullptr, submitNs, nowNs, irqEndNs);
        LedgerPool::addGpuTimeIfLive(slot, expectedGen, delta);
        return delta;
    }

    // Accounts an ascending-ring-order batch of completed jobs.
    // - Jobs with distinct per-fence IRQ timestamps retire solo with exact intervals.
    // - Contiguous jobs sharing one coalesced completion boundary (single coalesced IRQ
    //   or polled nowNs) share the elapsed active span via capped fair water-filling so
    //   no single client absorbs the whole coalesced window while peers receive 0 ns.
    uint64_t retireBatch(const RetireEntry *entries, size_t count, uint64_t nowNs) {
        if (!entries || !count) return 0ULL;
        if (count > kMaxRetireBatch) count = kMaxRetireBatch;

        uint64_t ends[kMaxRetireBatch]{};

        for (size_t i = 0; i < count; ++i) {
            const RetireEntry &e = entries[i];
            if (e.hasStamp && e.stampNs >= e.submitNs && e.stampNs <= nowNs) {
                ends[i] = e.stampNs;
            } else {
                ends[i] = nowNs;
            }
        }

        // Enforce FIFO completion monotonicity: an earlier ring job cannot complete after a later one.
        for (size_t i = count - 1u; i > 0u; --i) {
            if (ends[i - 1u] > ends[i]) {
                ends[i - 1u] = ends[i];
            }
        }

        uint64_t totalCredited = 0ULL;
        size_t pos = 0u;
        while (pos < count) {
            size_t endPos = pos + 1u;
            while (endPos < count && ends[endPos] == ends[pos]) {
                ++endPos;
            }

            const size_t k = endPos - pos;
            const uint64_t gEndNs = ends[pos];

            uint64_t minSubmit = UINT64_MAX;
            for (size_t i = pos; i < endPos; ++i) {
                if (entries[i].submitNs && entries[i].submitNs < gEndNs && entries[i].submitNs < minSubmit) {
                    minSubmit = entries[i].submitNs;
                }
            }
            if (minSubmit == UINT64_MAX) {
                if (gEndNs > lastRetiredEndNs) lastRetiredEndNs = gEndNs;
                pos = endPos;
                continue;
            }

            const uint64_t batchStart = minSubmit > lastRetiredEndNs ? minSubmit : lastRetiredEndNs;
            if (gEndNs > lastRetiredEndNs) lastRetiredEndNs = gEndNs;
            if (gEndNs <= batchStart) {
                pos = endPos;
                continue;
            }

            const uint64_t rawSpan = gEndNs - batchStart;
            if (k == 1u) {
                const uint64_t credit = rawSpan > kMaxSingleJobNs ? kMaxSingleJobNs : rawSpan;
                LedgerPool::addGpuTimeIfLive(entries[pos].slot, entries[pos].gen, credit);
                totalCredited += credit;
            } else {
                uint64_t cap[kMaxRetireBatch]{};
                uint64_t credit[kMaxRetireBatch]{};
                for (size_t m = 0u; m < k; ++m) {
                    const uint64_t sub = entries[pos + m].submitNs;
                    if (!sub || gEndNs <= sub) {
                        cap[m] = 0ULL;
                        continue;
                    }
                    const uint64_t jStart = sub > batchStart ? sub : batchStart;
                    const uint64_t jMax = gEndNs > jStart ? (gEndNs - jStart) : 0ULL;
                    cap[m] = jMax > kMaxSingleJobNs ? kMaxSingleJobNs : jMax;
                }

                uint64_t rem = rawSpan;
                while (rem > 0ULL) {
                    size_t active = 0u;
                    for (size_t m = 0u; m < k; ++m) {
                        if (credit[m] < cap[m]) ++active;
                    }
                    if (!active) break;
                    const uint64_t share = rem / uint64_t(active);
                    if (share == 0ULL) {
                        for (size_t m = 0u; m < k && rem > 0ULL; ++m) {
                            if (credit[m] < cap[m]) {
                                ++credit[m];
                                --rem;
                            }
                        }
                        break;
                    }
                    uint64_t used = 0ULL;
                    for (size_t m = 0u; m < k; ++m) {
                        if (credit[m] >= cap[m]) continue;
                        const uint64_t room = cap[m] - credit[m];
                        const uint64_t give = share < room ? share : room;
                        credit[m] += give;
                        used += give;
                    }
                    rem -= used;
                }

                for (size_t m = 0u; m < k; ++m) {
                    LedgerPool::addGpuTimeIfLive(entries[pos + m].slot, entries[pos + m].gen, credit[m]);
                    totalCredited += credit[m];
                }
            }
            pos = endPos;
        }
        return totalCredited;
    }
};

} // namespace gaokun::appusage
