// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../gpu/native/GaokunPresentPin.h"

#include <assert.h>
#include <atomic>
#include <mutex>
#include <stdio.h>
#include <thread>
#include <vector>

using namespace gaokun::pin;

static void testDisabledPassthrough() {
    PresentPinTable tbl;
    tbl.reset(false);
    assert(!tbl.isEnabled());
    assert(tbl.pinForSubmit(0x1001ULL, 0x100000001ULL) == Disabled);
    uint64_t ticket = 99ULL;
    assert(tbl.pinForScanout(0x1001ULL, &ticket) == Disabled);
    assert(ticket == 0ULL);
    bool reclaim = false;
    assert(tbl.requestClose(0x1001ULL, &reclaim) == Disabled);
    assert(reclaim);
    assert(tbl.activeCount() == 0U);
}

static void testFenceCaptureAndDeferredCloseOrders() {
    PresentPinTable tbl;
    tbl.reset(true);

    // Order A: close while GPU + scanout active -> GPU retires first -> scanout releases last.
    const uint64_t sA = 0xA001ULL;
    const uint64_t t1 = (1ULL << 32) | 42ULL;
    const uint64_t t2 = (2ULL << 32) | 43ULL;
    assert(tbl.pinForSubmit(sA, t1) == Ok);
    assert(tbl.pinForSubmit(sA, t1) == WriterMismatch);
    assert(tbl.pinForSubmit(sA, t2) == Ok);

    uint64_t captured = 0ULL;
    assert(tbl.pinForScanout(sA, &captured) == Ok);
    assert(captured == t2); // Latest writer fence captured.
    assert(tbl.pinForSubmit(sA, t2+1) == ScanoutBusy);
    assert(tbl.pinForScanout(sA, &captured) == ScanoutBusy);

    bool reclaim = false;
    assert(tbl.requestClose(sA, &reclaim) == Ok);
    assert(!reclaim); // Still pinned by GPU + scanout.
    // Further pins rejected once close is requested.
    assert(tbl.pinForSubmit(sA, (3ULL << 32) | 44ULL) == AlreadyClosing);
    assert(tbl.pinForScanout(sA, &captured) == AlreadyClosing);

    assert(tbl.retireSubmit(sA, t1, &reclaim) == Ok && !reclaim);
    assert(tbl.retireSubmit(sA, t1, &reclaim) == WriterMismatch && !reclaim);
    assert(tbl.retireSubmit(sA, t2+1, &reclaim) == WriterMismatch && !reclaim);
    assert(tbl.retireSubmit(sA, t2, &reclaim) == Ok && !reclaim); // Scanout still holds it!
    assert(tbl.releaseAfterScanout(sA, &reclaim) == Ok && reclaim); // Reclaimed ONCE here.
    assert(tbl.activeCount() == 0U);

    // Order B: close while GPU + scanout active -> scanout releases first -> GPU retires last.
    const uint64_t sB = 0xB002ULL;
    const uint64_t tB = (4ULL << 32) | 99ULL;
    assert(tbl.pinForSubmit(sB, tB) == Ok);
    assert(tbl.pinForScanout(sB, &captured) == Ok && captured == tB);
    assert(tbl.requestClose(sB, &reclaim) == Ok && !reclaim);
    assert(tbl.releaseAfterScanout(sB, &reclaim) == Ok && !reclaim); // GPU still holds it!
    assert(tbl.retireSubmit(sB, tB, &reclaim) == Ok && reclaim);     // Reclaimed ONCE here.
    assert(tbl.activeCount() == 0U);

    // Unknown and already-reclaimed IDs cannot grant reclamation.
    assert(tbl.requestClose(sA, &reclaim) == NotFound && !reclaim);
    assert(tbl.requestClose(0xC003ULL, &reclaim) == NotFound && !reclaim);
    assert(tbl.pinForSubmit(0xC003ULL,t1)==Ok);
    assert(tbl.pinForSubmit(0xC003ULL,t2)==Ok);
    assert(tbl.retireSubmit(0xC003ULL,t2,&reclaim)==Ok && !reclaim);
    assert(tbl.pinForScanout(0xC003ULL,&captured)==Ok && captured==t1);
    assert(tbl.releaseAfterScanout(0xC003ULL,&reclaim)==Ok && !reclaim);
    assert(tbl.retireSubmit(0xC003ULL,t1,&reclaim)==Ok && !reclaim);
    assert(tbl.requestClose(0xC003ULL, &reclaim) == Ok && reclaim);
    assert(tbl.counters().read(ReclaimIssued) == 3ULL);
    assert(tbl.counters().read(CloseDeferred) == 2ULL);
    assert(tbl.counters().read(CloseImmediate) == 1ULL);
}

static void testQuarantineAndCapacity() {
    PresentPinTable tbl;
    tbl.reset(true);

    // Quarantined surface must NEVER be reclaimed even when refs drain and close is requested.
    const uint64_t qId = 0xDEADULL;
    assert(tbl.pinForSubmit(qId, (1ULL << 32) | 1ULL) == Ok);
    assert(tbl.quarantine(qId) == Ok);
    bool reclaim = true;
    assert(tbl.requestClose(qId, &reclaim) == Quarantined && !reclaim);
    assert(tbl.retireSubmit(qId, (1ULL << 32) | 1ULL, &reclaim) == Ok && !reclaim);
    assert(tbl.activeCount() == 1U);
    assert(tbl.counters().read(QuarantineCount) == 1ULL);

    // Fill remaining 63 slots, then verify 65th fails cleanly with CapacityFull.
    for (uint64_t i = 1; i < kMaxTrackedSurfaces; ++i) {
        assert(tbl.pinForSubmit(0x1000ULL + i, (i << 32) | i) == Ok);
    }
    assert(tbl.activeCount() == kMaxTrackedSurfaces);
    assert(tbl.pinForSubmit(0x9999ULL, (99ULL << 32) | 99ULL) == CapacityFull);
    assert(tbl.counters().read(CapacityMiss) == 1ULL);
}

static void testConcurrentPinCloseRace() {
    PresentPinTable tbl;
    tbl.reset(true);
    std::mutex mu;

    constexpr int kSurfaces = 256;
    std::atomic<int> reclaimCount[kSurfaces];
    for (int i = 0; i < kSurfaces; ++i) {
        reclaimCount[i].store(0, std::memory_order_relaxed);
    }

    auto runBatch = [&](int beginIdx, int endIdx) {
        for (int i = beginIdx; i < endIdx; ++i) {
            const uint64_t sid = 0x50000ULL + static_cast<uint64_t>(i);
            const uint64_t ticket = (static_cast<uint64_t>(i + 1) << 32) | static_cast<uint64_t>(i + 1);
            bool pinnedGpu = false;
            bool pinnedScanout = false;
            {
                std::lock_guard<std::mutex> lk(mu);
                pinnedGpu = (tbl.pinForSubmit(sid, ticket) == Ok);
                uint64_t cap = 0ULL;
                if (pinnedGpu) {
                    pinnedScanout = (tbl.pinForScanout(sid, &cap) == Ok);
                    assert(cap == ticket);
                }
            }
            if (!pinnedGpu) {
                // Retry once table drains.
                --i;
                std::this_thread::yield();
                continue;
            }

            // Race: close, GPU retire, and scanout release run on separate threads.
            std::thread tClose([&]() {
                bool r = false;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    Status st = tbl.requestClose(sid, &r);
                    assert(st == Ok);
                }
                if (r) {
                    reclaimCount[i].fetch_add(1, std::memory_order_relaxed);
                }
            });
            std::thread tGpu([&]() {
                bool r = false;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    Status st = tbl.retireSubmit(sid, ticket, &r);
                    assert(st == Ok);
                }
                if (r) {
                    reclaimCount[i].fetch_add(1, std::memory_order_relaxed);
                }
            });
            std::thread tScan([&]() {
                if (!pinnedScanout) {
                    return;
                }
                bool r = false;
                {
                    std::lock_guard<std::mutex> lk(mu);
                    Status st = tbl.releaseAfterScanout(sid, &r);
                    assert(st == Ok);
                }
                if (r) {
                    reclaimCount[i].fetch_add(1, std::memory_order_relaxed);
                }
            });

            tClose.join();
            tGpu.join();
            tScan.join();
        }
    };

    std::thread w1(runBatch, 0, kSurfaces / 2);
    std::thread w2(runBatch, kSurfaces / 2, kSurfaces);
    w1.join();
    w2.join();

    // Every closed surface must be reclaimed EXACTLY ONCE, with zero leaked slots.
    for (int i = 0; i < kSurfaces; ++i) {
        assert(reclaimCount[i].load(std::memory_order_relaxed) == 1);
    }
    assert(tbl.activeCount() == 0U);
    assert(tbl.counters().read(ReclaimIssued) == static_cast<uint64_t>(kSurfaces));
}

int main() {
    testDisabledPassthrough();
    testFenceCaptureAndDeferredCloseOrders();
    testQuarantineAndCapacity();
    testConcurrentPinCloseRace();
    printf("PASS GaokunPresentPin Track A1.2: fence capture, deferred close, quarantine & 256-surface concurrent race\n");
    return 0;
}
