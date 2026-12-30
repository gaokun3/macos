// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for per-process GPU time accounting (GaokunGpuAppUsage.h).
#include "GaokunGpuAppUsage.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace gaokun::appusage;

int main() {
    // 1. IOUserClientCreator formatting (normal, empty/null fallback, long truncation, negative pid).
    {
        char buf[kCreatorBytes]{};
        formatCreator(512, "WindowServer", buf);
        assert(strcmp(buf, "pid 512, WindowServer") == 0);

        formatCreator(0, "", buf);
        assert(strcmp(buf, "pid 0, unknown") == 0);

        formatCreator(42, nullptr, buf);
        assert(strcmp(buf, "pid 42, unknown") == 0);

        formatCreator(123456, "AVeryLongProcessNameThatExceedsFortyEightBytesEasily", buf);
        assert(strlen(buf) == kCreatorBytes - 1);
        assert(strncmp(buf, "pid 123456, AVeryLong", 21) == 0);
    }

    // 2. Overlapping concurrent clients on the single ring: sum(delta) <= wall interval (% GPU <= 100%).
    {
        ClientLedger ws{}, app{};
        ws.init(200, "WindowServer");
        app.init(900, "Finder");
        assert(strcmp(ws.creator, "pid 200, WindowServer") == 0);
        assert(ws.readQueueCount() == 1u);

        RingTimeline tl{};
        // WS submits at 100, retires at 300 -> 200 ns.
        assert(tl.retire(&ws, 100ULL, 300ULL) == 200ULL);
        // App submitted at 200 (overlapped!), retires at 450 -> execStart = max(200, 300) = 300 -> 150 ns.
        assert(tl.retire(&app, 200ULL, 450ULL) == 150ULL);
        assert(ws.readAccumulatedGpuNs() == 200ULL);
        assert(app.readAccumulatedGpuNs() == 150ULL);
        assert(ws.readAccumulatedGpuNs() + app.readAccumulatedGpuNs() == 350ULL);
        assert(tl.lastRetiredEndNs == 450ULL);

        // Coalition drain is atomic and conserving.
        assert(ws.drainPendingCoalitionNs() == 200ULL);
        assert(ws.drainPendingCoalitionNs() == 0ULL);
        assert(app.drainPendingCoalitionNs() == 150ULL);
        assert(app.drainPendingCoalitionNs() == 0ULL);
        // Accumulated IORegistry counter remains monotonic after coalition drain.
        assert(ws.readAccumulatedGpuNs() == 200ULL);
        assert(app.readAccumulatedGpuNs() == 150ULL);
    }

    // 3. Delayed fire-and-forget retireCompleted(): IRQ timestamp prevents idle gap inflation.
    {
        ClientLedger app{};
        app.init(1001, "MetalBench");
        RingTimeline tl{};
        // Submitted at 1_000_000 ns, GPU finished IRQ at 3_000_000 ns (2 ms),
        // client didn't sweep until 501_000_000 ns (500 ms later).
        const uint64_t delta = tl.retire(&app, 1000000ULL, 501000000ULL, 3000000ULL);
        assert(delta == 2000000ULL);
        assert(app.readAccumulatedGpuNs() == 2000000ULL);
        assert(tl.lastRetiredEndNs == 3000000ULL);

        // Stale irqEndNs (< submitNs) falls back cleanly to nowNs.
        const uint64_t d2 = tl.retire(&app, 502000000ULL, 504000000ULL, 3000000ULL);
        assert(d2 == 2000000ULL);
        assert(app.readAccumulatedGpuNs() == 4000000ULL);
    }

    // 4. Out-of-order / zero / clock-skew / >2s single-job clamp safety.
    {
        ClientLedger c{};
        c.init(77, "ShaderTest");
        RingTimeline tl{};
        assert(tl.retire(&c, 0ULL, 1000ULL) == 0ULL);
        assert(tl.retire(&c, 5000ULL, 5000ULL) == 0ULL);
        assert(tl.retire(&c, 5000ULL, 4000ULL) == 0ULL);
        // Single job spanning 10 s is clamped to kMaxSingleJobNs (2 s).
        assert(tl.retire(&c, 1000ULL, 10000001000ULL) == kMaxSingleJobNs);
        assert(c.readAccumulatedGpuNs() == kMaxSingleJobNs);
        // Earlier-ended job after cursor does not underflow or credit negative time.
        assert(tl.retire(&c, 2000ULL, 50000ULL) == 0ULL);
        assert(c.readAccumulatedGpuNs() == kMaxSingleJobNs);
    }

    // 5. Queue count clamp (0 -> 1, >1 preserved).
    {
        ClientLedger c{};
        c.init(88, "QueueApp");
        c.setQueueCount(0u);
        assert(c.readQueueCount() == 1u);
        c.setQueueCount(4u);
        assert(c.readQueueCount() == 4u);
    }

    // 6. Immortal LedgerPool lifetime & generation ABA safety (OSSerializer after free/reuse).
    {
        static LedgerPool pool{};
        uint64_t g1 = 0;
        ClientSlot *s1 = pool.acquire(500, "Safari", g1);
        assert(s1 != nullptr && LedgerPool::isLiveGen(g1));

        RingTimeline tl{};
        assert(tl.retireSlot(s1, g1, 1000ULL, 6000ULL) == 5000ULL);
        uint64_t gpuNs = 0;
        uint32_t qCnt = 0;
        assert(LedgerPool::readSnapshot(s1, g1, gpuNs, qCnt) && gpuNs == 5000ULL && qCnt == 1u);

        // Client enters clientClose() -> markClosing() stops OSSerializer & retire while
        // preventing slot reuse until free() runs!
        pool.markClosing(s1, g1);
        assert(!LedgerPool::readSnapshot(s1, g1, gpuNs, qCnt));
        assert(tl.retireSlot(s1, g1, 6500ULL, 7000ULL) == 500ULL);
        // Pending coalition drain from racing run() still reads s1's own unrecycled slot safely!
        assert(s1->ledger.drainPendingCoalitionNs() == 5000ULL);
        // Acquiring another client while s1 is CLOSING MUST NOT reuse s1!
        uint64_t gOther = 0;
        ClientSlot *sOther = pool.acquire(600, "Other", gOther);
        assert(sOther != nullptr && sOther != s1);
        pool.release(sOther, gOther);

        // Client reaches free() -> release() transitions CLOSING -> FREE; double release is idempotent.
        pool.release(s1, g1);
        pool.release(s1, g1);

        // Stale OSSerializer holding (s1, g1) reads cleanly without UAF and sees stale=false!
        assert(!LedgerPool::readSnapshot(s1, g1, gpuNs, qCnt));
        // Late retire against released slot does not mutate counters.
        assert(tl.retireSlot(s1, g1, 7000ULL, 9000ULL) == 2000ULL);

        // New client reuses the same physical slot with a strictly higher generation g2 != g1.
        uint64_t g2 = 0;
        ClientSlot *s2 = pool.acquire(900, "Finder", g2);
        assert(s2 == s1 && g2 != g1 && LedgerPool::isLiveGen(g2));
        // Stale OSSerializer holding g1 STILL sees false (zero ABA cross-client leakage)!
        assert(!LedgerPool::readSnapshot(s1, g1, gpuNs, qCnt));
        // Fresh client reads 0 ns (cleanly reset).
        assert(LedgerPool::readSnapshot(s2, g2, gpuNs, qCnt) && gpuNs == 0ULL && qCnt == 1u);
        // Stale double-release with g1 CANNOT release g2's live slot!
        pool.release(s1, g1);
        assert(LedgerPool::readSnapshot(s2, g2, gpuNs, qCnt));
        pool.release(s2, g2);
    }

    // 7. PR #90 reviewer regressions: software retirement timing & order invariance.
    //    Client A submitted @ 1 ms (fence 1 completes @ 3 ms), Client B submitted @ 2 ms (fence 2 completes @ 5 ms).
    //    All 3 retirement modes must produce identical per-client & coalition attribution: A=2 ms, B=2 ms, Total=4 ms.
    {
        constexpr uint64_t kMs = 1000000ULL;
        auto makeEntry = [](ClientSlot *slot, uint64_t gen, uint32_t fence, uint64_t subNs,
                            const CompletionLog &log) -> RetireEntry {
            RetireEntry e{};
            e.slot = slot; e.gen = gen; e.fence = fence; e.submitNs = subNs;
            uint32_t recF = 0u; uint64_t recNs = 0ULL;
            if (log.lookupUpperBound(fence, recF, recNs)) {
                e.stampFence = recF; e.stampNs = recNs; e.hasStamp = true;
            }
            return e;
        };

        // 7a. Mode 1: Retire after each IRQ (A @ 3 ms, B @ 5 ms).
        {
            static LedgerPool pool{};
            uint64_t gA = 0, gB = 0;
            ClientSlot *sA = pool.acquire(100, "ClientA", gA);
            ClientSlot *sB = pool.acquire(200, "ClientB", gB);
            CompletionLog log{};
            RingTimeline tl{};

            log.record(1u, 3u * kMs);
            RetireEntry eA = makeEntry(sA, gA, 1u, 1u * kMs, log);
            assert(tl.retireBatch(&eA, 1u, 3u * kMs) == 2u * kMs);

            log.record(2u, 5u * kMs);
            RetireEntry eB = makeEntry(sB, gB, 2u, 2u * kMs, log);
            assert(tl.retireBatch(&eB, 1u, 5u * kMs) == 2u * kMs);

            assert(sA->ledger.readAccumulatedGpuNs() == 2u * kMs);
            assert(sB->ledger.readAccumulatedGpuNs() == 2u * kMs);
            assert(sA->ledger.drainPendingCoalitionNs() == 2u * kMs);
            assert(sB->ledger.drainPendingCoalitionNs() == 2u * kMs);
            pool.release(sA, gA); pool.release(sB, gB);
        }

        // 7b. Mode 2: Both retired together at 6 ms FIFO (separate IRQs @ 3 ms & 5 ms recorded in CompletionLog).
        {
            static LedgerPool pool{};
            uint64_t gA = 0, gB = 0;
            ClientSlot *sA = pool.acquire(100, "ClientA", gA);
            ClientSlot *sB = pool.acquire(200, "ClientB", gB);
            CompletionLog log{};
            RingTimeline tl{};

            log.record(1u, 3u * kMs);
            log.record(2u, 5u * kMs);
            // Duplicate IRQ for fence 2 at 6 ms must NOT overwrite earliest 5 ms stamp!
            log.record(2u, 6u * kMs);

            RetireEntry batch[2] = {
                makeEntry(sA, gA, 1u, 1u * kMs, log),
                makeEntry(sB, gB, 2u, 2u * kMs, log),
            };
            assert(tl.retireBatch(batch, 2u, 6u * kMs) == 4u * kMs);
            assert(sA->ledger.readAccumulatedGpuNs() == 2u * kMs);
            assert(sB->ledger.readAccumulatedGpuNs() == 2u * kMs);
            assert(sA->ledger.drainPendingCoalitionNs() == 2u * kMs);
            assert(sB->ledger.drainPendingCoalitionNs() == 2u * kMs);
            pool.release(sA, gA); pool.release(sB, gB);
        }

        // 7c. Mode 3: Asymmetric per-fence IRQs (A @ 4.5 ms, B @ 5.0 ms), retired via wait(B) at 6 ms
        //     (unified ascending retireUpTo(2) produces exact A=3.5 ms, B=0.5 ms, never A=0/B=3 ms!).
        {
            static LedgerPool pool{};
            uint64_t gA = 0, gB = 0;
            ClientSlot *sA = pool.acquire(100, "ClientA", gA);
            ClientSlot *sB = pool.acquire(200, "ClientB", gB);
            CompletionLog log{};
            RingTimeline tl{};

            log.record(1u, 4500000ULL);
            log.record(2u, 5000000ULL);

            RetireEntry batch[2] = {
                makeEntry(sA, gA, 1u, 1u * kMs, log),
                makeEntry(sB, gB, 2u, 2u * kMs, log),
            };
            assert(tl.retireBatch(batch, 2u, 6u * kMs) == 4u * kMs);
            assert(sA->ledger.readAccumulatedGpuNs() == 3500000ULL);
            assert(sB->ledger.readAccumulatedGpuNs() == 500000ULL);
            pool.release(sA, gA); pool.release(sB, gB);
        }

        // 7d. Hardware-coalesced completion (single IRQ sees fence 2 @ 5 ms, no intermediate IRQ for fence 1):
        //     splits [1 ms..5 ms] fairly (A=2 ms, B=2 ms) instead of crediting A=4 ms, B=0 ms!
        {
            static LedgerPool pool{};
            uint64_t gA = 0, gB = 0;
            ClientSlot *sA = pool.acquire(100, "ClientA", gA);
            ClientSlot *sB = pool.acquire(200, "ClientB", gB);
            CompletionLog log{};
            RingTimeline tl{};

            log.record(2u, 5u * kMs); // single coalesced IRQ for both fence 1 and fence 2!
            RetireEntry batch[2] = {
                makeEntry(sA, gA, 1u, 1u * kMs, log),
                makeEntry(sB, gB, 2u, 2u * kMs, log),
            };
            assert(batch[0].hasStamp && batch[0].stampFence == 2u && batch[0].stampNs == 5u * kMs);
            assert(batch[1].hasStamp && batch[1].stampFence == 2u && batch[1].stampNs == 5u * kMs);
            assert(tl.retireBatch(batch, 2u, 6u * kMs) == 4u * kMs);
            assert(sA->ledger.readAccumulatedGpuNs() == 2u * kMs);
            assert(sB->ledger.readAccumulatedGpuNs() == 2u * kMs);
            pool.release(sA, gA); pool.release(sB, gB);
        }

        // 7e. 3-job coalesced water-filling respecting causal submit caps:
        //     A @ 1 ms, B @ 2 ms, C @ 4 ms all coalesced @ 5 ms -> C capped at 1 ms, A & B split remaining 3 ms -> 1.5/1.5/1.0 ms!
        {
            static LedgerPool pool{};
            uint64_t gA = 0, gB = 0, gC = 0;
            ClientSlot *sA = pool.acquire(100, "ClientA", gA);
            ClientSlot *sB = pool.acquire(200, "ClientB", gB);
            ClientSlot *sC = pool.acquire(300, "ClientC", gC);
            CompletionLog log{};
            RingTimeline tl{};

            log.record(3u, 5u * kMs);
            RetireEntry batch[3] = {
                makeEntry(sA, gA, 1u, 1u * kMs, log),
                makeEntry(sB, gB, 2u, 2u * kMs, log),
                makeEntry(sC, gC, 3u, 4u * kMs, log),
            };
            assert(tl.retireBatch(batch, 3u, 6u * kMs) == 4u * kMs);
            assert(sA->ledger.readAccumulatedGpuNs() == 1500000ULL);
            assert(sB->ledger.readAccumulatedGpuNs() == 1500000ULL);
            assert(sC->ledger.readAccumulatedGpuNs() == 1000000ULL);
            pool.release(sA, gA); pool.release(sB, gB); pool.release(sC, gC);
        }

        // 7f. Detached/kernel job in a coalesced batch absorbs its slice without inflating neighbor!
        {
            static LedgerPool pool{};
            uint64_t gA = 0;
            ClientSlot *sA = pool.acquire(100, "ClientA", gA);
            CompletionLog log{};
            RingTimeline tl{};

            log.record(2u, 5u * kMs);
            RetireEntry batch[2] = {
                makeEntry(nullptr, 0ULL, 1u, 1u * kMs, log),
                makeEntry(sA, gA, 2u, 2u * kMs, log),
            };
            assert(tl.retireBatch(batch, 2u, 6u * kMs) == 4u * kMs);
            assert(sA->ledger.readAccumulatedGpuNs() == 2u * kMs);
            pool.release(sA, gA);
        }

        // 7g. Extreme causality in coalesced batch: A @ 1 ms, B @ 100 ms, end @ 101 ms -> B <= 1 ms, A = 99 ms!
        {
            static LedgerPool pool{};
            uint64_t gA = 0, gB = 0;
            ClientSlot *sA = pool.acquire(100, "ClientA", gA);
            ClientSlot *sB = pool.acquire(200, "ClientB", gB);
            CompletionLog log{};
            RingTimeline tl{};

            log.record(2u, 101u * kMs);
            RetireEntry batch[2] = {
                makeEntry(sA, gA, 1u, 1u * kMs, log),
                makeEntry(sB, gB, 2u, 100u * kMs, log),
            };
            assert(tl.retireBatch(batch, 2u, 102u * kMs) == 100u * kMs);
            assert(sB->ledger.readAccumulatedGpuNs() <= 1u * kMs);
            assert(sA->ledger.readAccumulatedGpuNs() == 99u * kMs);
            assert(sB->ledger.readAccumulatedGpuNs() == 1u * kMs);
            pool.release(sA, gA); pool.release(sB, gB);
        }

        // 7h. Wrap-safe fence ordering across 0xFFFFFFFF -> 0x00000001.
        {
            assert(fenceBefore(0xFFFFFFFFu, 1u));
            assert(fenceAtOrBefore(0xFFFFFFFFu, 1u));
            assert(!fenceBefore(1u, 0xFFFFFFFFu));
            CompletionLog log{};
            log.record(0xFFFFFFFFu, 10u * kMs);
            log.record(1u, 12u * kMs);
            uint32_t rf = 0u; uint64_t rt = 0ULL;
            assert(log.lookupUpperBound(0xFFFFFFFFu, rf, rt) && rf == 0xFFFFFFFFu && rt == 10u * kMs);
            assert(log.lookupUpperBound(1u, rf, rt) && rf == 1u && rt == 12u * kMs);
        }
    }

    // 8. Monotonic lastSubmittedNs tracking & lifetime safety (SafeEjectGPU/Activity Monitor).
    {
        static LedgerPool pool{};
        uint64_t g1 = 0;
        ClientSlot *s1 = pool.acquire(700, "Activity Monitor", g1);
        assert(s1 != nullptr);
        uint64_t gpuNs = 99ULL, lastSubNs = 99ULL;
        uint32_t qCnt = 0u;
        assert(LedgerPool::readSnapshot(s1, g1, gpuNs, qCnt, lastSubNs));
        assert(gpuNs == 0ULL && qCnt == 1u && lastSubNs == 0ULL);

        // Zero timestamp ignored; advancing timestamp recorded; older timestamp never regresses.
        LedgerPool::noteSubmittedIfLive(s1, g1, 0ULL);
        assert(s1->ledger.readLastSubmittedNs() == 0ULL);
        LedgerPool::noteSubmittedIfLive(s1, g1, 526140449928666ULL);
        assert(s1->ledger.readLastSubmittedNs() == 526140449928666ULL);
        LedgerPool::noteSubmittedIfLive(s1, g1, 526140000000000ULL);
        assert(s1->ledger.readLastSubmittedNs() == 526140449928666ULL);
        LedgerPool::noteSubmittedIfLive(s1, g1, 526140900000000ULL);
        assert(LedgerPool::readSnapshot(s1, g1, gpuNs, qCnt, lastSubNs));
        assert(lastSubNs == 526140900000000ULL);

        // Closing / stale generation / released slots MUST NOT accept late submission timestamps.
        pool.markClosing(s1, g1);
        LedgerPool::noteSubmittedIfLive(s1, g1, 526141999999999ULL);
        assert(s1->ledger.readLastSubmittedNs() == 526140900000000ULL);
        assert(!LedgerPool::readSnapshot(s1, g1, gpuNs, qCnt, lastSubNs));

        pool.release(s1, g1);
        uint64_t g2 = 0;
        ClientSlot *s2 = pool.acquire(701, "Terminal", g2);
        assert(s2 == s1 && g2 != g1);
        assert(LedgerPool::readSnapshot(s2, g2, gpuNs, qCnt, lastSubNs));
        assert(lastSubNs == 0ULL);
        LedgerPool::noteSubmittedIfLive(s2, g1, 999999999999999ULL); // stale gen
        assert(s2->ledger.readLastSubmittedNs() == 0ULL);
        pool.release(s2, g2);
    }

    puts("PASS gaokun_gpu_appusage_host");
    return 0;
}
