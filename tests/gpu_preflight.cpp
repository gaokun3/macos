// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host concurrency & safety unit tests for gpu/native/GaokunPreflight.h.
#include "../gpu/native/GaokunPreflight.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>

namespace {

using namespace gkpreflight;

struct DummyBo {
    uint64_t bytes;
    std::atomic<int> freed{0};
};

// 1. Verify raw uninitialized memory (simulating IONew) works cleanly via Context::reset()
// and ready==0 blocks early-boot entry (prevents ECB8 SystemOS stall regression).
void testReadyGateAndRawInit() {
    Gate g;
    g.reset();
    ClientState client;
    client.init(64ULL << 20);

    // Fill raw Context buffer with 0xA5 garbage (like IONew without ctor).
    void *raw = std::malloc(sizeof(Context));
    assert(raw != nullptr);
    std::memset(raw, 0xA5, sizeof(Context));
    auto *ctx = static_cast<Context *>(raw);

    std::mutex mtx;
    int prepCalls = 0;
    auto runAlloc = [&](uint64_t bytes) {
        return runBoAllocPreflight(
            g, client, *ctx, bytes, 0x1U,
            [&](uint64_t b, uint32_t) -> void * {
                ++prepCalls;
                return new DummyBo{b};
            },
            [&]() { mtx.lock(); },
            [&]() { mtx.unlock(); },
            [&](void *obj, uint64_t, uint32_t) {
                delete static_cast<DummyBo *>(obj);
                return true;
            },
            [&](void *obj) { delete static_cast<DummyBo *>(obj); });
    };

    // mode=0, ready=0 -> BypassNotReady, zero prepare calls.
    assert(runAlloc(4096) == BypassNotReady);
    assert(prepCalls == 0);
    assert(ctx->prepared == 0U && ctx->adopted == 0U && ctx->reclaimed == 0U);

    // mode=1, ready=0 -> still BypassNotReady (early boot protection!).
    g.setRequested(kEnabled);
    assert(runAlloc(4096) == BypassNotReady);
    assert(prepCalls == 0);
    assert(g.read(BypassEarly) == 2ULL);

    // mode=1, ready=1 -> Adopted!
    g.publishReady();
    assert(runAlloc(4096) == Adopted);
    assert(prepCalls == 1);
    assert(client.usedBytes == 4096ULL);
    assert(client.inFlight() == 0U);

    std::free(raw);
}

// 2. Verify concurrent map() acquires the IOKit lock IMMEDIATELY while BoAlloc
// prepareSystem is paused off-lock, and close() race reclaims the BO exactly once.
void testConcurrentMapAndCloseRace() {
    Gate g;
    g.reset();
    g.setRequested(kEnabled);
    g.publishReady();

    ClientState client;
    client.init(128ULL << 20);
    std::mutex iokitLock;

    std::atomic<bool> inPrepare{false};
    std::atomic<bool> releasePrepare{false};
    std::atomic<int> mapCompletedWhilePreparing{0};
    std::atomic<int> reclaimCount{0};
    std::atomic<int> adoptCount{0};

    Context ctx;
    Outcome allocOutcome = BypassNotReady;
    std::thread allocThread([&]() {
        allocOutcome = runBoAllocPreflight(
            g, client, ctx, 64ULL << 20, 0x2U,
            [&](uint64_t b, uint32_t) -> void * {
                inPrepare.store(true, std::memory_order_release);
                while (!releasePrepare.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                return new DummyBo{b};
            },
            [&]() { iokitLock.lock(); },
            [&]() { iokitLock.unlock(); },
            [&](void *obj, uint64_t, uint32_t) {
                ++adoptCount;
                delete static_cast<DummyBo *>(obj);
                return true;
            },
            [&](void *obj) {
                auto *bo = static_cast<DummyBo *>(obj);
                assert(bo->freed.fetch_add(1) == 0 && "Double reclaim!");
                ++reclaimCount;
                delete bo;
            });
    });

    while (!inPrepare.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    assert(client.inFlight() == 1U);

    // Simulate encoding thread calling map() under iokitLock while 64 MiB BoAlloc is off-lock.
    {
        std::lock_guard<std::mutex> lk(iokitLock);
        mapCompletedWhilePreparing.fetch_add(1);
    }
    assert(mapCompletedWhilePreparing.load() == 1);

    // Simulate client close() racing ahead of BoAlloc's in-lock adoption!
    {
        std::lock_guard<std::mutex> lk(iokitLock);
        client.markClosed();
    }
    releasePrepare.store(true, std::memory_order_release);
    allocThread.join();

    assert(allocOutcome == RejectedClosed);
    assert(adoptCount.load() == 0);
    assert(reclaimCount.load() == 1);
    assert(client.inFlight() == 0U);
    assert(g.read(AllocReclaimed) == 1ULL);
    assert(g.read(RaceClosed) == 1ULL);
}

// 3. Verify Quota rejection reclaims BO cleanly & WaitFence off-lock concurrency + zero-poll bypass.
void testQuotaAndWaitFencePreflight() {
    Gate g;
    g.reset();
    g.setRequested(kEnabled);
    g.publishReady();

    ClientState client;
    client.init(16384ULL);
    std::mutex iokitLock;

    // Quota exceeded -> rejected & reclaimed once.
    int reclaimed = 0;
    Context ctx;
    Outcome qOut = runBoAllocPreflight(
        g, client, ctx, 32768ULL, 0U,
        [](uint64_t b, uint32_t) -> void * { return new DummyBo{b}; },
        [&]() { iokitLock.lock(); },
        [&]() { iokitLock.unlock(); },
        [](void *, uint64_t, uint32_t) { return true; },
        [&](void *obj) { ++reclaimed; delete static_cast<DummyBo *>(obj); });
    assert(qOut == RejectedQuota);
    assert(reclaimed == 1);
    assert(client.usedBytes == 0ULL);
    assert(g.read(QuotaDenied) == 1ULL);

    // Zero-timeout WaitFence -> BypassZeroPoll (never runs waitFn).
    int waitCalls = 0;
    Outcome zOut = runWaitFencePreflight(
        g, client, ctx, 42U, 0ULL,
        [&](uint32_t, uint64_t) -> int32_t { ++waitCalls; return 0; },
        [&]() { iokitLock.lock(); },
        [&]() { iokitLock.unlock(); });
    assert(zOut == BypassZeroPoll && waitCalls == 0);
    assert(g.read(BypassPoll) == 1ULL);

    // Non-zero WaitFence runs off-lock so map() is NOT blocked!
    std::atomic<bool> inWait{false};
    std::atomic<bool> releaseWait{false};
    Outcome wOut = WaitFailed;
    std::thread waitThread([&]() {
        wOut = runWaitFencePreflight(
            g, client, ctx, 99U, 50000000ULL,
            [&](uint32_t f, uint64_t) -> int32_t {
                assert(f == 99U);
                inWait.store(true, std::memory_order_release);
                while (!releaseWait.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
                return 0; // completed
            },
            [&]() { iokitLock.lock(); },
            [&]() { iokitLock.unlock(); });
    });

    while (!inWait.load(std::memory_order_acquire)) {
        std::this_thread::yield();
    }
    // Map thread acquires iokitLock freely while WaitFence is waiting!
    {
        std::lock_guard<std::mutex> lk(iokitLock);
    }
    releaseWait.store(true, std::memory_order_release);
    waitThread.join();

    assert(wOut == WaitCompleted);
    assert(client.inFlight() == 0U);
    assert(g.read(WaitDone) == 1ULL);

    // Timeout and error paths.
    assert(runWaitFencePreflight(
               g, client, ctx, 100U, 1000ULL,
               [](uint32_t, uint64_t) -> int32_t { return 1; },
               [&]() { iokitLock.lock(); },
               [&]() { iokitLock.unlock(); }) == WaitTimedOut);
    assert(runWaitFencePreflight(
               g, client, ctx, 101U, 1000ULL,
               [](uint32_t, uint64_t) -> int32_t { return -5; },
               [&]() { iokitLock.lock(); },
               [&]() { iokitLock.unlock(); }) == WaitFailed);

    char line[160] = {};
    const size_t n = formatLine(g, line, sizeof(line));
    assert(n > 30U && strstr(line, "PF mode=1 rdy=1") != nullptr);
}

} // namespace

static void testNativeTicket() {
    Gate gate{};
    gate.setRequested(1);
    assert(Ticket::eligible(69632,12,0) && !Ticket::eligible(4096,12,0));
    assert(!Ticket::eligible(65536,12,1) && !Ticket::eligible(65537,12,0));
    assert(!Ticket::eligible(65536,25,0) && !Ticket::eligible(1ULL<<30,12,0));
    Ticket t{};
    unsigned char page[81920];
    int refs=0;
    bool locked=true, closed=false, revoke=false;
    auto attempt=[&] {
        return t.run(gate,
            [&](Ticket &x){assert(locked && refs==0); x={0,69632,sizeof(page),page,false}; ++refs;return true;},
            [&]{assert(locked);locked=false;},
            [&](void *addr,size_t bytes){
                assert(!locked && bytes==sizeof(page)); memset(addr,0,bytes);
                if(revoke)gate.revokeReady();
            },
            [&]{assert(!locked);locked=true;},
            [&](const Ticket &x){
                assert(locked && x.matches(69632) && !x.matches(65536) && refs==1);
                if(closed)return false;
                --refs;
                return true;
            },
            [&](const Ticket &x){assert(locked && x.address==page && refs==1);--refs;});
    };
    assert(!attempt() && refs==0);
    gate.publishReady();
    memset(page,0xff,sizeof(page));
    assert(attempt() && !refs && !t.cleared && !t.address && page[sizeof(page)-1]==0);
    closed=true;
    assert(attempt() && !refs);
    closed=false;
    revoke=true;
    assert(attempt() && !refs && !attempt());
    assert(gate.read(AllocAttempt)==3 && gate.read(AllocAdopted)==1 &&
           gate.read(AllocReclaimed)==2 && gate.read(ClearKiB)==240);
    assert(deferPoll(4,2,1800,false,false));
    assert(!deferPoll(4,2,1800,true,false) && !deferPoll(4,2,1800,false,true));
    assert(!deferPoll(4,2,1000,false,false) && !deferPoll(4,4,2000,false,false));
}

int main() {
    testNativeTicket();
    testReadyGateAndRawInit();
    testConcurrentMapAndCloseRace();
    testQuotaAndWaitFencePreflight();
    puts("PASS GaokunPreflight Track A1.1: ready gate, raw init, off-lock map/close race & WaitFence");
    return 0;
}
