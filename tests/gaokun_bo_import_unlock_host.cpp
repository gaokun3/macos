// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host verification of off-lock BoImport staging (GaokunBoImportUnlock.h +
// bo-import-unlock.patch semantics): request bounds, tri-state boot-arg cache,
// concurrent BoImport + Submit + display TryLock(g.lock), racing clientClose
// off-lock unwind, full-table unwind, RO fallback, quarantine safety, and
// gk-import-unlock=0 rollback (compiled under ASan/UBSan and TSan).
#include "../gpu/native/GaokunBoImportUnlock.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <thread>
#include <vector>

namespace {

constexpr int kOk = 0;
constexpr int kBadArg = -1;
constexpr int kNotReady = -2;
constexpr int kNoResources = -3;
constexpr int kUnsupported = -5;
constexpr int kBusy = -6;

constexpr uint64_t kPage = 4096ULL;
constexpr uint64_t kMiB = 1024ULL * 1024ULL;

// Compile-time validator checks.
static_assert(!gkimp::validImportRequest(0, kPage));
static_assert(!gkimp::validImportRequest(0x10000ULL, 0));
static_assert(!gkimp::validImportRequest(0x10001ULL, kPage));
static_assert(!gkimp::validImportRequest(0x10000ULL, kPage + 1));
static_assert(gkimp::validImportRequest(0x10000ULL, kPage));
static_assert(gkimp::validImportRequest(0x10000ULL, 2ULL * kMiB));
static_assert(gkimp::validImportRequest(0x10000ULL, 256ULL * kMiB));
static_assert(!gkimp::validImportRequest(0x10000ULL, 256ULL * kMiB + kPage));
static_assert(!gkimp::validImportRequest(~0ULL - 4095ULL, kPage));
static_assert(!gkimp::validImportRequest((~0ULL & ~4095ULL) - kPage + kPage, 2ULL * kPage));
static_assert(gkimp::validImportRequest((~0ULL & ~4095ULL) - kPage, kPage));

struct FakeMemory {
    bool imported = false;
    bool readOnly = false;
    bool prepared = false;
    bool quarantined = false;
    uint32_t deviceRefs = 0;
    uint64_t address = 0;
    size_t bytes = 0;
    size_t spanCount = 0;
    std::atomic<int> *wiredCounter = nullptr;
    bool failComplete = false;

    bool backed() const { return imported; }

    int importTask(uint64_t addr, size_t len, uint32_t *outStage,
                   std::atomic<int> &wired, bool roOnly, bool failSeg,
                   bool failCompleteOnErr) {
        auto setStage = [&](uint32_t s) {
            if (outStage) *outStage = s;
        };
        setStage(10);
        if (imported || quarantined) return kBusy;
        setStage(11);
        if (!addr || !len || ((addr | len) & 4095ULL)) return kBadArg;
        setStage(15);
        wired.fetch_add(1, std::memory_order_acq_rel);
        imported = true;
        prepared = true;
        wiredCounter = &wired;
        failComplete = failCompleteOnErr;
        if (roOnly) {
            // Simulate kNativeAdrenoProtectionFailure -> RO retry.
            wired.fetch_sub(1, std::memory_order_acq_rel);
            wired.fetch_add(1, std::memory_order_acq_rel);
            readOnly = true;
        }
        bytes = len;
        setStage(17);
        spanCount = len / 4096u;
        if (failSeg) {
            setStage(18);
            (void)release();
            return kUnsupported;
        }
        setStage(19);
        return kOk;
    }

    int release() {
        if (deviceRefs || quarantined) return kBusy;
        if (imported) {
            if (prepared) {
                if (failComplete) {
                    quarantined = true;
                    return kBusy;
                }
                prepared = false;
                wiredCounter->fetch_sub(1, std::memory_order_acq_rel);
            }
            imported = false;
        }
        readOnly = false;
        address = 0;
        bytes = 0;
        spanCount = 0;
        wiredCounter = nullptr;
        return kOk;
    }

    ~FakeMemory() {
        // Must NEVER drop wired/quarantined ownership on stack destruction!
        assert(!imported && !prepared && !quarantined);
    }

    bool takeOverImported(FakeMemory &src) {
        if (imported || prepared || quarantined || deviceRefs) return false;
        if (!src.imported || !src.prepared || !src.spanCount ||
            src.quarantined || src.deviceRefs) return false;
        imported = src.imported;
        readOnly = src.readOnly;
        prepared = true;
        address = src.address;
        bytes = src.bytes;
        spanCount = src.spanCount;
        wiredCounter = src.wiredCounter;
        failComplete = src.failComplete;
        src.imported = false;
        src.readOnly = false;
        src.prepared = false;
        src.address = 0;
        src.bytes = 0;
        src.spanCount = 0;
        src.wiredCounter = nullptr;
        src.failComplete = false;
        return true;
    }

    bool takeOverQuarantined(FakeMemory &src) {
        if (imported || prepared || quarantined || deviceRefs) return false;
        if (!src.quarantined || !src.imported || src.deviceRefs) return false;
        imported = src.imported;
        readOnly = src.readOnly;
        prepared = src.prepared;
        quarantined = true;
        address = src.address;
        bytes = src.bytes;
        spanCount = src.spanCount;
        wiredCounter = src.wiredCounter;
        failComplete = src.failComplete;
        src.imported = false;
        src.readOnly = false;
        src.prepared = false;
        src.quarantined = false;
        src.address = 0;
        src.bytes = 0;
        src.spanCount = 0;
        src.wiredCounter = nullptr;
        src.failComplete = false;
        return true;
    }

    // Test-only teardown for persistently quarantined bank slots at end of test.
    void teardownQuarantinedForTest() {
        if (quarantined) {
            if (prepared && wiredCounter) wiredCounter->fetch_sub(1, std::memory_order_acq_rel);
            imported = false;
            prepared = false;
            quarantined = false;
            wiredCounter = nullptr;
        }
    }
};

thread_local bool tlsHoldsGlobalLock = false;

struct FakeClient {
    static constexpr size_t kCapacity = 64;
    struct Entry {
        FakeMemory mem;
        uint64_t handle = 0;
        bool used = false;
    };

    std::mutex gLock;
    std::atomic<bool> live{true};
    std::atomic<bool> draining{false};
    std::atomic<int> wiredCount{0};
    std::atomic<unsigned> gateReleased{0};
    volatile uint32_t stats[gkimp::Count]{};

    // Protected by gLock.
    Entry entries[kCapacity]{};
    gkimp::QuarantineBudget quarantineBudget{};
    FakeMemory quarantineBank[gkimp::kMaxOffLockQuarantined]{};
    uint32_t quarantineCount = 0u;
    uint32_t quarantineCap = gkimp::kMaxOffLockQuarantined;
    uint64_t nextHandle = 1;
    uint32_t diagCalls = 0;
    uint32_t diagRefused = 0;
    uint32_t lastFailStage = 0;
    int lastFailStatus = 0;

    ~FakeClient() {
        for (uint32_t i = 0; i < quarantineCount; ++i)
            quarantineBank[i].teardownQuarantinedForTest();
    }

    bool quarantineStagedLocked(FakeMemory &staged) {
        assert(tlsHoldsGlobalLock);
        assert(quarantineCount < quarantineCap);
        assert(quarantineBank[quarantineCount].takeOverQuarantined(staged));
        ++quarantineCount;
        return true;
    }

    void lock() {
        gLock.lock();
        tlsHoldsGlobalLock = true;
    }
    void unlock() {
        tlsHoldsGlobalLock = false;
        gLock.unlock();
        gateReleased.fetch_add(1u, std::memory_order_relaxed);
    }

    Entry *findFree() {
        for (auto &e : entries)
            if (!e.used) return &e;
        return nullptr;
    }

    void noteImport(int st, uint32_t stage) {
        if (!st) return;
        ++diagRefused;
        lastFailStatus = st;
        lastFailStage = stage;
    }

    int adoptImportedBo(uint64_t /*addr*/, size_t /*bytes*/, FakeMemory &staged,
                        int prepRc, uint32_t prepStage, uint64_t &outHandle,
                        bool &adopted) {
        assert(tlsHoldsGlobalLock);
        adopted = false;
        outHandle = 0;
        ++diagCalls;
        if (prepRc) {
            noteImport(prepRc, prepStage);
            return prepRc;
        }
        Entry *e = findFree();
        if (!e) {
            noteImport(kNoResources, 2u);
            return kNoResources;
        }
        if (!e->mem.takeOverImported(staged)) {
            noteImport(kBusy, 19u);
            return kBusy;
        }
        adopted = true;
        e->used = true;
        e->handle = nextHandle++;
        outHandle = e->handle;
        return kOk;
    }

    int importOffLock(uint64_t addr, uint64_t bytes, uint64_t &outHandle,
                      bool roOnly = false, bool failSeg = false,
                      bool failCompleteOnErr = false,
                      unsigned sleepUsInPrepare = 0) {
        outHandle = 0;
        FakeMemory staged{};
        return gkimp::runOffLock<int, kOk, kNotReady, kBadArg, kNoResources>(
            addr, bytes, gkimp::kMaxImportBytes, stats, quarantineBudget,
            [this]() {
                return live.load(std::memory_order_acquire) &&
                       !draining.load(std::memory_order_acquire);
            },
            [&](uint32_t &prepStage) {
                // MUST NEVER hold g.lock while wiring pages!
                assert(!tlsHoldsGlobalLock);
                if (sleepUsInPrepare)
                    std::this_thread::sleep_for(std::chrono::microseconds(sleepUsInPrepare));
                return staged.importTask(addr, size_t(bytes), &prepStage,
                                         wiredCount, roOnly, failSeg, failCompleteOnErr);
            },
            [this]() { lock(); },
            [&](int prepRc, uint32_t prepStage, bool &adopted) {
                if (!live.load(std::memory_order_acquire) ||
                    draining.load(std::memory_order_acquire))
                    return kNotReady;
                return adoptImportedBo(addr, size_t(bytes), staged, prepRc,
                                       prepStage, outHandle, adopted);
            },
            [this]() { unlock(); },
            [&]() { return staged.backed() && !staged.quarantined; },
            [&]() { return staged.quarantined; },
            [&]() {
                // Unwind release MUST ALSO happen strictly outside g.lock!
                assert(!tlsHoldsGlobalLock);
                return staged.release();
            },
            [&]() { return quarantineStagedLocked(staged); },
            quarantineCap);
    }

    int importLockedFallback(uint64_t addr, uint64_t bytes, uint64_t &outHandle) {
        outHandle = 0;
        lock();
        int rc = kNotReady;
        if (live.load(std::memory_order_acquire) && !draining.load(std::memory_order_acquire)) {
            ++diagCalls;
            if (!gkimp::validImportRequest(addr, bytes)) {
                noteImport(kBadArg, 1u);
                rc = kBadArg;
            } else if (Entry *e = findFree()) {
                uint32_t st = 0;
                rc = e->mem.importTask(addr, size_t(bytes), &st, wiredCount, false, false, false);
                if (!rc) {
                    e->used = true;
                    e->handle = nextHandle++;
                    outHandle = e->handle;
                } else {
                    noteImport(rc, st);
                }
            } else {
                noteImport(kNoResources, 2u);
                rc = kNoResources;
            }
        }
        unlock();
        gkimp::bump(stats, gkimp::LockedFallback);
        return rc;
    }

    int freeBo(uint64_t handle) {
        lock();
        int rc = kBadArg;
        for (auto &e : entries) {
            if (e.used && e.handle == handle) {
                rc = e.mem.release();
                assert(rc == kOk);
                e.used = false;
                e.handle = 0;
                break;
            }
        }
        unlock();
        return rc;
    }

    void clientClose() {
        lock();
        draining.store(true, std::memory_order_release);
        unlock();
        // Simulate dropViews() window between draining_=true and releaseAll().
        std::this_thread::sleep_for(std::chrono::microseconds(200));
        lock();
        if (live.load(std::memory_order_acquire)) {
            for (auto &e : entries) {
                if (!e.used) continue;
                const int rc = e.mem.release();
                assert(rc == kOk);
                e.used = false;
                e.handle = 0;
            }
            live.store(false, std::memory_order_release);
        }
        unlock();
    }
};

void testModeCaching() {
    // Default enabled when boot-arg absent.
    {
        gkimp::Mode m{};
        unsigned calls = 0;
        auto parse = [&](const char *k, unsigned *, size_t) {
            assert(std::strcmp(k, "gk-import-unlock") == 0);
            ++calls;
            return false;
        };
        assert(m.enabled(parse));
        assert(m.enabled(parse));
        assert(calls == 1u);
    }
    // Explicit rollback gk-import-unlock=0.
    {
        gkimp::Mode m{};
        unsigned calls = 0;
        auto parse = [&](const char *k, unsigned *v, size_t) {
            assert(std::strcmp(k, "gk-import-unlock") == 0);
            ++calls;
            *v = 0u;
            return true;
        };
        assert(!m.enabled(parse));
        assert(!m.enabled(parse));
        assert(calls == 1u);
    }
    // Explicit gk-import-unlock=1.
    {
        gkimp::Mode m{};
        unsigned calls = 0;
        auto parse = [&](const char *, unsigned *v, size_t) {
            ++calls;
            *v = 1u;
            return true;
        };
        assert(m.enabled(parse));
        assert(m.enabled(parse));
        assert(calls == 1u);
    }
}

void testConcurrentImportAndProbe() {
    FakeClient client;
    std::atomic<bool> stopProbe{false};
    std::atomic<unsigned> tryLockOk{0};
    std::atomic<unsigned> submitCalls{0};

    // Simulated display gpuWrote / WindowServer Submit contending on g.lock
    // while 4 importer threads perform slow off-lock page wiring.
    std::thread prober([&] {
        while (!stopProbe.load(std::memory_order_acquire)) {
            if (client.gLock.try_lock()) {
                tryLockOk.fetch_add(1u, std::memory_order_relaxed);
                client.gLock.unlock();
            }
            std::this_thread::yield();
        }
    });
    std::thread submitter([&] {
        while (!stopProbe.load(std::memory_order_acquire)) {
            client.lock();
            submitCalls.fetch_add(1u, std::memory_order_relaxed);
            client.unlock();
            std::this_thread::sleep_for(std::chrono::microseconds(20));
        }
    });

    std::vector<std::thread> importers;
    for (int t = 0; t < 4; ++t) {
        importers.emplace_back([&, t] {
            for (int i = 0; i < 40; ++i) {
                uint64_t h = 0;
                const uint64_t addr = 0x1000000ULL + uint64_t(t * 256 + i) * kPage;
                const int rc = client.importOffLock(addr, 2ULL * kMiB, h, (i & 3) == 0,
                                                    false, false, 100);
                assert(rc == kOk && h != 0);
                assert(client.freeBo(h) == kOk);
            }
        });
    }

    for (auto &th : importers) th.join();
    stopProbe.store(true, std::memory_order_release);
    prober.join();
    submitter.join();

    assert(client.wiredCount.load(std::memory_order_acquire) == 0);
    assert(__atomic_load_n(&client.stats[gkimp::Ok], __ATOMIC_RELAXED) == 160u);
    assert(__atomic_load_n(&client.stats[gkimp::Unwind], __ATOMIC_RELAXED) == 0u);
    assert(tryLockOk.load(std::memory_order_relaxed) > 0u);
    assert(submitCalls.load(std::memory_order_relaxed) > 0u);
    assert(client.gateReleased.load(std::memory_order_relaxed) >= 160u);
}

void testRacingClientCloseUnwindsOffLock() {
    FakeClient client;
    std::atomic<unsigned> inPrepare{0};
    std::atomic<bool> releasePrepare{false};
    std::atomic<unsigned> gotNotReady{0};

    std::vector<std::thread> importers;
    for (int t = 0; t < 4; ++t) {
        importers.emplace_back([&, t] {
            uint64_t h = 0;
            FakeMemory staged{};
            const int rc = gkimp::runOffLock<int, kOk, kNotReady, kBadArg, kNoResources>(
                0x2000000ULL + uint64_t(t) * kPage, 4ULL * kMiB, gkimp::kMaxImportBytes,
                client.stats, client.quarantineBudget,
                [&]() {
                    return client.live.load(std::memory_order_acquire) &&
                           !client.draining.load(std::memory_order_acquire);
                },
                [&](uint32_t &prepStage) {
                    assert(!tlsHoldsGlobalLock);
                    const int r = staged.importTask(0x2000000ULL + uint64_t(t) * kPage,
                                                    4u * kMiB, &prepStage, client.wiredCount,
                                                    false, false, false);
                    inPrepare.fetch_add(1u, std::memory_order_acq_rel);
                    while (!releasePrepare.load(std::memory_order_acquire))
                        std::this_thread::yield();
                    return r;
                },
                [&]() { client.lock(); },
                [&](int prepRc, uint32_t prepStage, bool &adopted) {
                    if (!client.live.load(std::memory_order_acquire) ||
                        client.draining.load(std::memory_order_acquire))
                        return kNotReady;
                    return client.adoptImportedBo(0x2000000ULL, 4u * kMiB, staged,
                                                  prepRc, prepStage, h, adopted);
                },
                [&]() { client.unlock(); },
                [&]() { return staged.backed() && !staged.quarantined; },
                [&]() { return staged.quarantined; },
                [&]() {
                    assert(!tlsHoldsGlobalLock);
                    return staged.release();
                },
                [&]() { return client.quarantineStagedLocked(staged); },
                client.quarantineCap);
            assert(rc == kNotReady && h == 0);
            gotNotReady.fetch_add(1u, std::memory_order_relaxed);
        });
    }

    while (inPrepare.load(std::memory_order_acquire) < 4u)
        std::this_thread::yield();

    // All 4 importers have wired pages off-lock; clientClose() MUST succeed
    // cleanly without seeing staged objects or leaking slots!
    client.clientClose();
    assert(!client.live.load(std::memory_order_acquire));
    releasePrepare.store(true, std::memory_order_release);

    for (auto &th : importers) th.join();
    assert(gotNotReady.load(std::memory_order_relaxed) == 4u);
    assert(client.wiredCount.load(std::memory_order_acquire) == 0);
    assert(__atomic_load_n(&client.stats[gkimp::Unwind], __ATOMIC_RELAXED) == 4u);
    assert(__atomic_load_n(&client.stats[gkimp::Ok], __ATOMIC_RELAXED) == 0u);
}

void testTableFullAndPrepErrorsAndRollback() {
    FakeClient client;
    std::vector<uint64_t> handles;
    for (size_t i = 0; i < FakeClient::kCapacity; ++i) {
        uint64_t h = 0;
        assert(client.importOffLock(0x3000000ULL + i * kPage, kPage, h) == kOk);
        handles.push_back(h);
    }
    assert(client.wiredCount.load(std::memory_order_acquire) == int(FakeClient::kCapacity));

    // Table full: staged import must unwind cleanly outside g.lock!
    uint64_t extra = 0;
    assert(client.importOffLock(0x4000000ULL, 2ULL * kMiB, extra) == kNoResources);
    assert(extra == 0);
    assert(client.wiredCount.load(std::memory_order_acquire) == int(FakeClient::kCapacity));
    assert(client.lastFailStage == 2u && client.lastFailStatus == kNoResources);
    assert(__atomic_load_n(&client.stats[gkimp::Unwind], __ATOMIC_RELAXED) == 1u);

    // Free one slot so error tests exercise bad-arg, stage-18, and quarantine paths.
    assert(client.freeBo(handles.back()) == kOk);
    handles.pop_back();

    // Bad argument (unaligned): stage 1 recorded under g.lock, zero wiring.
    assert(client.importOffLock(0x4000001ULL, kPage, extra) == kBadArg);
    assert(client.lastFailStage == 1u && client.lastFailStatus == kBadArg);
    assert(client.wiredCount.load(std::memory_order_acquire) == int(handles.size()));

    // Stage-18 segment failure with normal release().
    assert(client.importOffLock(0x5000000ULL, kPage, extra, false, true, false) == kUnsupported);
    assert(client.lastFailStage == 18u && client.lastFailStatus == kUnsupported);
    assert(client.wiredCount.load(std::memory_order_acquire) == int(handles.size()));

    // Stage-18 segment failure where complete() fails -> persistently transferred
    // into bounded quarantine bank (stack staged destructor asserts empty ownership!).
    const int wiredBeforeQuarantine = client.wiredCount.load(std::memory_order_acquire);
    const uint32_t unwindsBefore = __atomic_load_n(&client.stats[gkimp::Unwind], __ATOMIC_RELAXED);
    assert(client.importOffLock(0x5100000ULL, kPage, extra, false, true, true) == kUnsupported);
    assert(client.lastFailStage == 18u);
    assert(client.wiredCount.load(std::memory_order_acquire) == wiredBeforeQuarantine + 1);
    assert(__atomic_load_n(&client.stats[gkimp::Unwind], __ATOMIC_RELAXED) == unwindsBefore);
    assert(__atomic_load_n(&client.stats[gkimp::Quarantined], __ATOMIC_RELAXED) == 1u);
    assert(client.quarantineCount == 1u);
    assert(client.quarantineBudget.quarantined() == 1u);
    assert(client.quarantineBudget.inflight() == 0u);
    assert(client.quarantineBank[0].quarantined && client.quarantineBank[0].imported);

    // Clean up live handles.
    for (uint64_t h : handles) assert(client.freeBo(h) == kOk);
    // Exact 1 quarantined page stays persistently owned in quarantineBank (never dropped on stack!).
    assert(client.wiredCount.load(std::memory_order_acquire) == 1);

    // Rollback (gk-import-unlock=0) uses locked path and increments LockedFallback only.
    FakeClient rb;
    uint64_t h = 0;
    assert(rb.importLockedFallback(0x6000000ULL, 2ULL * kMiB, h) == kOk && h != 0);
    assert(__atomic_load_n(&rb.stats[gkimp::LockedFallback], __ATOMIC_RELAXED) == 1u);
    assert(__atomic_load_n(&rb.stats[gkimp::Ok], __ATOMIC_RELAXED) == 0u);
    assert(__atomic_load_n(&rb.stats[gkimp::Unwind], __ATOMIC_RELAXED) == 0u);
    assert(rb.freeBo(h) == kOk);
    assert(rb.wiredCount.load(std::memory_order_acquire) == 0);
}

void testUnwindCompleteFailureAndBoundedQuarantineCap() {
    // 1. Full-table unwind whose releaseStaged() fails complete() -> persistently
    //    quarantined under g.lock (FakeMemory::~FakeMemory asserts zero stack drop!).
    {
        FakeClient client;
        std::vector<uint64_t> handles;
        for (size_t i = 0; i < FakeClient::kCapacity; ++i) {
            uint64_t h = 0;
            assert(client.importOffLock(0x7000000ULL + i * kPage, kPage, h) == kOk);
            handles.push_back(h);
        }
        uint64_t extra = 0;
        // failSeg=false, failCompleteOnErr=true -> prepare succeeds, table full -> releaseStaged() fails!
        assert(client.importOffLock(0x7100000ULL, kPage, extra, false, false, true) == kNoResources);
        assert(extra == 0);
        assert(client.quarantineCount == 1u);
        assert(client.quarantineBudget.quarantined() == 1u);
        assert(client.quarantineBudget.inflight() == 0u);
        assert(__atomic_load_n(&client.stats[gkimp::Unwind], __ATOMIC_RELAXED) == 1u);
        assert(__atomic_load_n(&client.stats[gkimp::Quarantined], __ATOMIC_RELAXED) == 1u);
        assert(client.quarantineBank[0].quarantined && client.quarantineBank[0].imported);
        for (uint64_t h : handles) assert(client.freeBo(h) == kOk);
        assert(client.wiredCount.load(std::memory_order_acquire) == 1);
    }

    // 2. Racing clientClose() + releaseStaged() complete() failure -> STILL transferred
    //    into persistent quarantine bank even after clientClose() finished!
    {
        FakeClient client;
        std::atomic<bool> inPrepare{false};
        std::atomic<bool> releasePrepare{false};
        std::thread importer([&] {
            uint64_t h = 0;
            FakeMemory staged{};
            const int rc = gkimp::runOffLock<int, kOk, kNotReady, kBadArg, kNoResources>(
                0x7200000ULL, kPage, gkimp::kMaxImportBytes,
                client.stats, client.quarantineBudget,
                [&]() { return client.live.load(std::memory_order_acquire) && !client.draining.load(std::memory_order_acquire); },
                [&](uint32_t &prepStage) {
                    const int r = staged.importTask(0x7200000ULL, kPage, &prepStage, client.wiredCount, false, false, true);
                    inPrepare.store(true, std::memory_order_release);
                    while (!releasePrepare.load(std::memory_order_acquire)) std::this_thread::yield();
                    return r;
                },
                [&]() { client.lock(); },
                [&](int prepRc, uint32_t prepStage, bool &adopted) {
                    if (!client.live.load(std::memory_order_acquire) || client.draining.load(std::memory_order_acquire))
                        return kNotReady;
                    return client.adoptImportedBo(0x7200000ULL, kPage, staged, prepRc, prepStage, h, adopted);
                },
                [&]() { client.unlock(); },
                [&]() { return staged.backed() && !staged.quarantined; },
                [&]() { return staged.quarantined; },
                [&]() { assert(!tlsHoldsGlobalLock); return staged.release(); },
                [&]() { return client.quarantineStagedLocked(staged); },
                client.quarantineCap);
            assert(rc == kNotReady && h == 0);
        });
        while (!inPrepare.load(std::memory_order_acquire)) std::this_thread::yield();
        client.clientClose();
        releasePrepare.store(true, std::memory_order_release);
        importer.join();
        assert(client.quarantineCount == 1u);
        assert(client.quarantineBudget.quarantined() == 1u);
        assert(client.quarantineBudget.inflight() == 0u);
        assert(client.wiredCount.load(std::memory_order_acquire) == 1);
    }

    // 3. Hard ceiling: consecutive quarantine failures fill the exact cap, and
    //    subsequent off-lock imports fail fast with kNoResources & ZERO new wiring!
    {
        FakeClient client;
        client.quarantineCap = 4u;
        uint64_t h = 0;
        for (uint32_t i = 0; i < 4u; ++i) {
            assert(client.importOffLock(0x7300000ULL + i * kPage, kPage, h, false, true, true) == kUnsupported);
        }
        assert(client.quarantineCount == 4u);
        assert(client.quarantineBudget.quarantined() == 4u);
        assert(client.wiredCount.load(std::memory_order_acquire) == 4);

        // 5th attempt (even a healthy one!) MUST fail fast with kNoResources BEFORE wiring!
        assert(client.importOffLock(0x7400000ULL, kPage, h, false, false, false) == kNoResources);
        assert(h == 0);
        assert(client.quarantineCount == 4u);
        assert(client.wiredCount.load(std::memory_order_acquire) == 4);
        assert(__atomic_load_n(&client.stats[gkimp::QuarantineFull], __ATOMIC_RELAXED) == 1u);
    }

    // 4. Multi-thread concurrent quarantine stress near cap (cap=4, 16 threads
    //    racing on complete() failure): EXACTLY 4 quarantined, 12 rejected with
    //    kNoResources, ZERO quarantine-bank overflow!
    {
        FakeClient client;
        client.quarantineCap = 4u;
        std::atomic<uint32_t> rejected{0};
        std::atomic<uint32_t> failedPrep{0};
        std::vector<std::thread> threads;
        for (int t = 0; t < 16; ++t) {
            threads.emplace_back([&, t] {
                uint64_t h = 0;
                const int rc = client.importOffLock(0x7500000ULL + uint64_t(t) * kPage,
                                                    kPage, h, false, true, true, 50);
                if (rc == kNoResources) rejected.fetch_add(1u, std::memory_order_relaxed);
                else if (rc == kUnsupported) failedPrep.fetch_add(1u, std::memory_order_relaxed);
                else assert(false);
            });
        }
        for (auto &th : threads) th.join();
        assert(client.quarantineCount == 4u);
        assert(client.quarantineBudget.quarantined() == 4u);
        assert(client.quarantineBudget.inflight() == 0u);
        assert(failedPrep.load() == 4u);
        assert(rejected.load() == 12u);
        assert(client.wiredCount.load(std::memory_order_acquire) == 4);
        assert(__atomic_load_n(&client.stats[gkimp::Quarantined], __ATOMIC_RELAXED) == 4u);
        assert(__atomic_load_n(&client.stats[gkimp::QuarantineFull], __ATOMIC_RELAXED) == 12u);
    }
}

} // namespace

int main() {
    testModeCaching();
    testConcurrentImportAndProbe();
    testRacingClientCloseUnwindsOffLock();
    testTableFullAndPrepErrorsAndRollback();
    testUnwindCompleteFailureAndBoundedQuarantineCap();
    std::puts("PASS gaokun_bo_import_unlock_host");
    return 0;
}
