// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host verification of GaokunParallel policy, gk-par-perproc rollback,
// 512 KiB multi-span slicing, worker join/error propagation, and contention
// fallback (compiled under ASan/UBSan in check_rework.py and TSan standalone).
#include "../board/gaokun3/display/GaokunParallel.h"
#include <atomic>
#include <cassert>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr unsigned long long kKiB = 1024ull;
constexpr unsigned long long kMiB = 1024ull * 1024ull;
constexpr size_t kPageBytes = 4096u;

// Compile-time invariants shared by GaokunParallel.cpp and parallel-cache.patch.
static_assert(gkParallelMinSlices == 4u);
static_assert(gkParallelMaxSlices == 1024u);
static_assert(gkParallelImportChunkBytes == 512ull * kKiB);
static_assert(gkParallelImportMinBytes == 2ull * kMiB);
static_assert(gkParallelImportMaxBytes == 256ull * kMiB);
static_assert(gaokunImportSliceCount(0) == 0u);
static_assert(gaokunImportSliceCount(kPageBytes) == 0u);
static_assert(gaokunImportSliceCount(2ull * kMiB - kPageBytes) == 0u);
static_assert(gaokunImportSliceCount(2ull * kMiB) == 4u);
static_assert(gaokunImportSliceCount(2ull * kMiB + kPageBytes) == 5u);
static_assert(gaokunImportSliceCount(4ull * kMiB) == 8u);
static_assert(gaokunImportSliceCount(gkFrameBytes) == 63u); // 2560*1600*8 = 62*512K + 256K tail
static_assert(gaokunImportSliceCount(32ull * kMiB) == 64u);
static_assert(gaokunImportSliceCount(256ull * kMiB) == 512u);
static_assert(gaokunImportSliceCount(256ull * kMiB + kPageBytes) == 0u);
static_assert(gaokunImportSliceCount(~0ull) == 0u);

// Default (gk-par-perproc=1) range policy.
static_assert(!gaokunImportRange(0u, 0, gkFrameBytes, false, true));
static_assert(!gaokunImportRange(gkLiveMask, 0, gkFrameBytes, false, true));
static_assert(!gaokunImportRange((1u << GkAcquire) | gkImportMask, 0, gkFrameBytes, false, true));
static_assert(gaokunImportRange(gkLiveMask | gkImportMask, 0, 2ull * kMiB, false, true));
static_assert(gaokunImportRange(gkLiveMask | gkImportMask, 0, 2ull * kMiB, true, true));
static_assert(gaokunImportRange(gkLiveMask | gkImportMask, kPageBytes, 2ull * kMiB + 16ull * kKiB, true, true));
static_assert(gaokunImportRange(gkLiveMask | gkImportMask, 1ull * kMiB, 8ull * kMiB, true, true));
static_assert(gaokunImportRange(gkLiveMask | gkImportMask, 0, gkFrameBytes, true, true));
static_assert(gaokunImportRange(gkLiveMask | gkImportMask, 0, 256ull * kMiB, true, true));
static_assert(gaokunImportRange(gkImportMask, 0, 2ull * kMiB, true, true));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, 0, 2ull * kMiB - kPageBytes, false, true));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, 0, 256ull * kMiB + kPageBytes, false, true));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, 1, 2ull * kMiB, false, true));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, 0, 2ull * kMiB + 1, false, true));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, ~0ull - 4095ull, 2ull * kMiB, false, true));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, (~0ull - 2ull * kMiB + kPageBytes) & ~4095ull,
                                 2ull * kMiB, false, true));
static_assert(gaokunImportRange(gkLiveMask | gkImportMask, (~0ull & ~4095ull) - 2ull * kMiB,
                                2ull * kMiB, true, true));

// Rollback (gk-par-perproc=0) restores exact pre-PR policy.
static_assert(gaokunImportRange(gkLiveMask | gkImportMask, 0, gkFrameBytes, false, false));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, 0, gkFrameBytes, true, false));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, kPageBytes, gkFrameBytes, false, false));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, 0, 2ull * kMiB, false, false));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, 0, 4ull * kMiB, false, false));
static_assert(!gaokunImportRange(gkLiveMask | gkImportMask, 0, 16ull * kMiB, false, false));
static_assert(gaokunImportRange(gkImportMask, 0, 4ull * kMiB, false, false));
static_assert(gaokunImportRange(gkImportMask, kPageBytes, 256ull * kMiB, false, false));
static_assert(!gaokunImportRange(gkImportMask, 0, 4ull * kMiB, true, false));
static_assert(!gaokunImportRange(gkImportMask, 0, 2ull * kMiB, false, false));
static_assert(!gaokunImportRange(gkImportMask, 0, 4ull * kMiB - kPageBytes, false, false));
static_assert(!gaokunImportRange(gkImportMask, 0, 256ull * kMiB + kPageBytes, false, false));
static_assert(!gaokunImportRange(gkImportMask, 1, 4ull * kMiB, false, false));
static_assert(!gaokunImportRange(gkImportMask, ~0ull - 4095ull, 4ull * kMiB, false, false));

// Faithful 4-thread (1 caller + 3 workers) model of GaokunParallel.cpp.
struct HostParallelPool {
    struct Job {
        GaokunSlice fn = nullptr;
        void *ctx = nullptr;
        unsigned count = 0;
        std::atomic<unsigned> next{0};
        std::atomic<unsigned> assisted{0};
    };

    std::mutex lock;
    std::condition_variable jobCv;
    std::condition_variable doneCv;
    Job *job = nullptr;
    unsigned active = 0;
    unsigned epoch = 0;
    bool busy = false;
    bool shutdown = false;

    std::atomic<unsigned> flags{0};
    std::atomic<bool> allowPerProc{true};
    std::atomic<bool> perProcActive{false};
    std::atomic<unsigned> calls[GkPhases]{};
    std::atomic<unsigned> helped[GkPhases]{};
    std::atomic<unsigned> overlap{0};
    std::vector<std::thread> threads;

    void take(Job &j, bool helper) {
        bool used = false;
        while (true) {
            const unsigned i = j.next.fetch_add(1u, std::memory_order_relaxed);
            if (i >= j.count)
                break;
            j.fn(j.ctx, i);
            used = true;
        }
        std::atomic_thread_fence(std::memory_order_seq_cst);
        if (used && helper)
            j.assisted.fetch_add(1u, std::memory_order_relaxed);
    }

    void workerLoop() {
        std::unique_lock<std::mutex> lk(lock);
        unsigned seen = 0;
        for (;;) {
            jobCv.wait(lk, [&] { return shutdown || (job && seen != epoch); });
            if (shutdown)
                return;
            seen = epoch;
            Job *cur = job;
            ++active;
            lk.unlock();
            take(*cur, true);
            lk.lock();
            if (!--active && !job)
                doneCv.notify_one();
        }
    }

    void start(unsigned mask, bool parPerProc) {
        allowPerProc.store(parPerProc, std::memory_order_release);
        for (unsigned i = 0; i < 3; ++i)
            threads.emplace_back([this] { workerLoop(); });
        flags.store(mask, std::memory_order_release);
    }

    void stop() {
        {
            std::lock_guard<std::mutex> lk(lock);
            shutdown = true;
        }
        jobCv.notify_all();
        for (auto &t : threads)
            t.join();
        threads.clear();
    }

    bool importRange(unsigned long long off, unsigned long long bytes) const {
        const unsigned f = flags.load(std::memory_order_acquire);
        if (!(f & gkImportMask))
            return false;
        const bool allow = allowPerProc.load(std::memory_order_acquire);
        return gaokunImportRange(f, off, bytes,
                                 allow ? false : perProcActive.load(std::memory_order_acquire),
                                 allow);
    }

    bool run(unsigned phase, unsigned count, GaokunSlice fn, void *ctx) {
        const unsigned f = flags.load(std::memory_order_acquire);
        if (phase >= GkPhases || !(f & (1u << phase)) ||
            count < gkParallelMinSlices || count > gkParallelMaxSlices || !fn || !ctx)
            return false;
        if (phase == GkImport && !allowPerProc.load(std::memory_order_acquire) &&
            perProcActive.load(std::memory_order_acquire))
            return false;
        std::unique_lock<std::mutex> lk(lock, std::try_to_lock);
        if (!lk.owns_lock()) {
            overlap.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
        if (busy) {
            lk.unlock();
            overlap.fetch_add(1u, std::memory_order_relaxed);
            return false;
        }
        Job cur{};
        cur.fn = fn;
        cur.ctx = ctx;
        cur.count = count;
        busy = true;
        ++epoch;
        job = &cur;
        jobCv.notify_all();
        lk.unlock();

        take(cur, false);

        lk.lock();
        job = nullptr;
        doneCv.wait(lk, [&] { return active == 0; });
        busy = false;
        lk.unlock();

        calls[phase].fetch_add(1u, std::memory_order_relaxed);
        if (cur.assisted.load(std::memory_order_relaxed))
            helped[phase].fetch_add(1u, std::memory_order_relaxed);
        return true;
    }
};

struct Span {
    size_t offset;
    uint64_t physical;
    size_t bytes;
};

struct FakeImportedBo {
    size_t bytes = 0;
    std::vector<Span> spans;
    std::vector<std::atomic<unsigned>> pageVisits;
    int failAtPage = -1;

    explicit FakeImportedBo(size_t totalBytes, const std::vector<size_t> &spanPattern)
        : bytes(totalBytes), pageVisits(totalBytes / kPageBytes) {
        assert((totalBytes & 4095u) == 0u);
        for (auto &v : pageVisits)
            v.store(0u, std::memory_order_relaxed);
        size_t off = 0;
        size_t patIdx = 0;
        uint64_t pa = 0x100000000ULL;
        while (off < totalBytes) {
            size_t len = spanPattern[patIdx++ % spanPattern.size()];
            if (len > totalBytes - off)
                len = totalBytes - off;
            assert((len & 4095u) == 0u);
            spans.push_back({off, pa, len});
            off += len;
            // Discontiguous physical pages separated by a guard hole.
            pa += len + 0x20000ULL;
        }
    }

    void resetVisits() {
        for (auto &v : pageVisits)
            v.store(0u, std::memory_order_relaxed);
    }

    int maintainPhysical(const Span &span, size_t begin, size_t end) {
        assert(begin < end);
        assert(((begin | end) & 4095u) == 0u);
        assert(begin >= span.offset && end <= span.offset + span.bytes);
        for (size_t at = begin; at < end; at += kPageBytes) {
            const size_t pageIdx = at / kPageBytes;
            if (failAtPage >= 0 && static_cast<size_t>(failAtPage) == pageIdx)
                return -5;
            pageVisits[pageIdx].fetch_add(1u, std::memory_order_relaxed);
        }
        return 0;
    }

    // Mirrors NativeAdrenoMemory::maintainImported() after parallel-cache.patch.
    int maintainImported(HostParallelPool &pool, size_t offset, size_t len) {
        constexpr size_t chunk = size_t(gkParallelImportChunkBytes);
        if (len >= size_t(gkParallelImportMinBytes) && len <= size_t(gkParallelImportMaxBytes) &&
            !((offset | len) & 4095u) && offset <= bytes && len <= bytes - offset &&
            pool.importRange(offset, len)) {
            std::atomic<int> failure{0};
            struct Ctx {
                FakeImportedBo *bo;
                HostParallelPool *pool;
                size_t offset;
                size_t len;
                std::atomic<int> *failure;
            } ctx{this, &pool, offset, len, &failure};
            const unsigned slices = gaokunImportSliceCount(len);
            auto sliceFn = [](void *p, unsigned index) {
                auto &c = *static_cast<Ctx *>(p);
                const size_t begin = size_t(index) * chunk;
                const size_t sliceLen = c.len - begin < chunk ? c.len - begin : chunk;
                assert(sliceLen > 0 && sliceLen < size_t(gkParallelImportMinBytes));
                assert(((begin | sliceLen) & 4095u) == 0u);
                const int rc = c.bo->maintainImported(*c.pool, c.offset + begin, sliceLen);
                if (rc)
                    c.failure->store(rc, std::memory_order_release);
            };
            if (slices && pool.run(GkImport, slices, sliceFn, &ctx))
                return failure.load(std::memory_order_acquire);
        }
        for (const Span &span : spans) {
            const size_t begin = offset > span.offset ? offset : span.offset;
            const size_t end = offset + len < span.offset + span.bytes ? offset + len : span.offset + span.bytes;
            if (begin >= end)
                continue;
            const int rc = maintainPhysical(span, begin, end);
            if (rc)
                return rc;
        }
        return 0;
    }

    void assertExactCoverage(size_t offset, size_t len) const {
        const size_t totalPages = bytes / kPageBytes;
        const size_t firstPage = offset / kPageBytes;
        const size_t endPage = (offset + len) / kPageBytes;
        for (size_t p = 0; p < totalPages; ++p) {
            const unsigned expected = (p >= firstPage && p < endPage) ? 1u : 0u;
            assert(pageVisits[p].load(std::memory_order_relaxed) == expected);
        }
    }
};

void testFragmentedSizesAndPerProc(HostParallelPool &pool) {
    const std::vector<size_t> irregularSpans{
        4u * kKiB, 16u * kKiB, 64u * kKiB, 300u * kKiB, 700u * kKiB, 1024u * kKiB
    };
    pool.perProcActive.store(true, std::memory_order_release);

    struct Case {
        size_t total;
        size_t off;
        size_t len;
        bool expectParallel;
    };
    const Case cases[] = {
        {2u * kMiB, 0, 4u * kKiB, false},
        {2u * kMiB, 0, 512u * kKiB, false},
        {2u * kMiB, 0, 2u * kMiB - kPageBytes, false},
        {2u * kMiB, 0, 2u * kMiB, true},
        {4u * kMiB, 16u * kKiB, 2u * kMiB + 16u * kKiB, true},
        {6u * kMiB, 516u * kKiB, 3u * kMiB + 512u * kKiB, true},
        {8u * kMiB, 0, 8u * kMiB, true},
        {size_t(gkFrameBytes), 0, size_t(gkFrameBytes), true},
        {32u * kMiB, 0, 32u * kMiB, true},
    };

    for (const auto &tc : cases) {
        FakeImportedBo bo(tc.total, irregularSpans);
        const unsigned before = pool.calls[GkImport].load(std::memory_order_relaxed);
        const int rc = bo.maintainImported(pool, tc.off, tc.len);
        assert(rc == 0);
        bo.assertExactCoverage(tc.off, tc.len);
        const unsigned after = pool.calls[GkImport].load(std::memory_order_relaxed);
        assert(after == before + (tc.expectParallel ? 1u : 0u));
    }

    // Ensure workers actually help on repeated 8 MiB maintenance passes.
    FakeImportedBo big(8u * kMiB, irregularSpans);
    for (int i = 0; i < 32; ++i) {
        big.resetVisits();
        assert(big.maintainImported(pool, 0, 8u * kMiB) == 0);
        big.assertExactCoverage(0, 8u * kMiB);
    }
    assert(pool.helped[GkImport].load(std::memory_order_relaxed) > 0u);
}

void testErrorPropagation(HostParallelPool &pool) {
    const std::vector<size_t> spans{64u * kKiB, 256u * kKiB, 512u * kKiB};
    FakeImportedBo bo(4u * kMiB, spans);
    // Inject failure inside slice 3 (middle) and slice 7 (tail).
    for (int failPage : {int((3u * 512u * kKiB + 4u * kKiB) / kPageBytes),
                         int((4u * kMiB - kPageBytes) / kPageBytes)}) {
        bo.resetVisits();
        bo.failAtPage = failPage;
        const int rc = bo.maintainImported(pool, 0, 4u * kMiB);
        assert(rc == -5);
    }
    // Pool must remain completely healthy after worker errors.
    bo.failAtPage = -1;
    bo.resetVisits();
    assert(bo.maintainImported(pool, 0, 4u * kMiB) == 0);
    bo.assertExactCoverage(0, 4u * kMiB);
}

void testRollbackBehavior(HostParallelPool &pool) {
    const std::vector<size_t> spans{256u * kKiB, 512u * kKiB};
    pool.allowPerProc.store(false, std::memory_order_release);

    FakeImportedBo bo4(4u * kMiB, spans);
    FakeImportedBo boFrame(size_t(gkFrameBytes), spans);

    // Rollback + perProcActive=true: both 4 MiB and gkFrameBytes stay synchronous.
    pool.perProcActive.store(true, std::memory_order_release);
    unsigned before = pool.calls[GkImport].load(std::memory_order_relaxed);
    assert(bo4.maintainImported(pool, 0, 4u * kMiB) == 0);
    bo4.assertExactCoverage(0, 4u * kMiB);
    assert(boFrame.maintainImported(pool, 0, size_t(gkFrameBytes)) == 0);
    boFrame.assertExactCoverage(0, size_t(gkFrameBytes));
    assert(pool.calls[GkImport].load(std::memory_order_relaxed) == before);

    // Rollback + perProcActive=false: live mode rejects 4 MiB, accepts exact gkFrameBytes.
    pool.perProcActive.store(false, std::memory_order_release);
    bo4.resetVisits();
    boFrame.resetVisits();
    before = pool.calls[GkImport].load(std::memory_order_relaxed);
    assert(bo4.maintainImported(pool, 0, 4u * kMiB) == 0);
    bo4.assertExactCoverage(0, 4u * kMiB);
    assert(pool.calls[GkImport].load(std::memory_order_relaxed) == before);
    assert(boFrame.maintainImported(pool, 0, size_t(gkFrameBytes)) == 0);
    boFrame.assertExactCoverage(0, size_t(gkFrameBytes));
    assert(pool.calls[GkImport].load(std::memory_order_relaxed) == before + 1u);

    pool.allowPerProc.store(true, std::memory_order_release);
}

void testConcurrentContentionAndAcquireFallback(HostParallelPool &pool) {
    const std::vector<size_t> spans{16u * kKiB, 128u * kKiB, 512u * kKiB};
    pool.perProcActive.store(true, std::memory_order_release);
    std::atomic<bool> start{false};

    std::vector<std::thread> callers;
    for (int t = 0; t < 3; ++t) {
        callers.emplace_back([&, t] {
            FakeImportedBo bo((2u + size_t(t)) * kMiB, spans);
            while (!start.load(std::memory_order_acquire)) {}
            for (int iter = 0; iter < 80; ++iter) {
                bo.resetVisits();
                assert(bo.maintainImported(pool, 0, bo.bytes) == 0);
                bo.assertExactCoverage(0, bo.bytes);
            }
        });
    }
    // Simulated display thread contending on GkAcquire while imports run.
    callers.emplace_back([&] {
        while (!start.load(std::memory_order_acquire)) {}
        for (int iter = 0; iter < 120; ++iter) {
            std::atomic<unsigned> hits[16]{};
            auto fn = [](void *p, unsigned i) {
                auto *arr = static_cast<std::atomic<unsigned> *>(p);
                arr[i].fetch_add(1u, std::memory_order_relaxed);
            };
            if (!pool.run(GkAcquire, 16u, fn, hits)) {
                for (unsigned i = 0; i < 16u; ++i)
                    fn(hits, i);
            }
            for (unsigned i = 0; i < 16u; ++i)
                assert(hits[i].load(std::memory_order_relaxed) == 1u);
        }
    });

    start.store(true, std::memory_order_release);
    for (auto &c : callers)
        c.join();
    assert(pool.calls[GkImport].load(std::memory_order_relaxed) > 0u);
    assert(pool.calls[GkAcquire].load(std::memory_order_relaxed) +
           pool.overlap.load(std::memory_order_relaxed) > 0u);
}

} // namespace

int main() {
    HostParallelPool pool;
    pool.start(gkLiveMask | gkImportMask, true);
    testFragmentedSizesAndPerProc(pool);
    testErrorPropagation(pool);
    testRollbackBehavior(pool);
    testConcurrentContentionAndAcquireFallback(pool);
    pool.stop();
    std::puts("PASS gaokun_parallel_host");
    return 0;
}
