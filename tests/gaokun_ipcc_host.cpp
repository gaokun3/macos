// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan + multi-threaded tests for SC8280XP shared IPCC demux and
// APPS-serialized TCSR hardware mutex 3 (board/gaokun3/native/GaokunIpcc.h).
#include "GaokunIpcc.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

using namespace gaokun::ipcc;

// Compile-time SC8280XP hardware & register layout invariants (sc8280xp.dtsi).
static_assert(kIpccBase == 0x00408000ULL);
static_assert(kIpccLen == 0x00001000U);
static_assert(kIpccSpi == 229U && kIpccIntId == 261U);
static_assert(kTcsrMutex3Base == 0x01F43000ULL);
static_assert(kTcsrMutexLen == 0x00001000U);
static_assert(kTcsrAppsPid == 1U);
static_assert(kRegSend == 0x0CU && kRegRecvId == 0x10U &&
              kRegRecvEnable == 0x14U && kRegRecvDisable == 0x18U &&
              kRegRecvClear == 0x1CU);
static_assert(kProtoMproc == 0U);
static_assert(kClientAop == 0U && kClientLpass == 3U && kClientSlpi == 4U);
static_assert(kSignalGlinkQmp == 0U && kSignalSmp2p == 2U);
static_assert(makeId(kClientLpass, kSignalGlinkQmp) == 0x00030000U);
static_assert(makeId(kClientLpass, kSignalSmp2p) == 0x00030002U);
static_assert(makeId(kClientSlpi, kSignalGlinkQmp) == 0x00040000U);
static_assert(makeId(kClientSlpi, kSignalSmp2p) == 0x00040002U);
static_assert(idClient(makeId(kClientSlpi, kSignalSmp2p)) == kClientSlpi);
static_assert(idSignal(makeId(kClientSlpi, kSignalSmp2p)) == kSignalSmp2p);
static_assert(idClient(makeId(63U, 0xBEEFU)) == 63U &&
              idSignal(makeId(63U, 0xBEEFU)) == 0xBEEFU);

namespace {

struct FakeIpccIo {
    struct Event {
        std::string kind;
        uint32_t off;
        uint32_t val;
    };
    std::deque<uint32_t> pending;
    std::vector<Event> log;
    uint32_t barriers = 0U;

    uint32_t read32(uint32_t off) {
        assert(off == kRegRecvId);
        if (pending.empty()) return kNoPendingIrq;
        return pending.front();
    }

    void write32(uint32_t off, uint32_t val) {
        log.push_back({"W", off, val});
        if (off == kRegRecvClear) {
            // Level-triggered hardware clears the head pending signal on RECV_CLEAR.
            if (!pending.empty() && pending.front() == val) {
                pending.pop_front();
            }
        }
    }

    void barrier() {
        ++barriers;
        log.push_back({"B", 0U, 0U});
    }
};

struct ClientRecorder {
    uint16_t expectedClient = 0U;
    FakeIpccIo *io = nullptr;
    std::vector<uint16_t> signals;
};

void recordClientIrq(uint16_t client, uint16_t signal, void *ctx) {
    auto *rec = static_cast<ClientRecorder *>(ctx);
    assert(rec != nullptr);
    assert(client == rec->expectedClient);
    // Verify RECV_CLEAR was already written BEFORE callback ran.
    if (rec->io != nullptr) {
        const uint32_t expectedId = makeId(client, signal);
        bool sawClear = false;
        for (auto it = rec->io->log.rbegin(); it != rec->io->log.rend(); ++it) {
            if (it->kind == "W" && it->off == kRegRecvClear && it->val == expectedId) {
                sawClear = true;
                break;
            }
        }
        assert(sawClear);
        rec->io->log.push_back({"CB", client, signal});
    }
    rec->signals.push_back(signal);
}

void dummyHandler(uint16_t, uint16_t, void *) {}

void testRegistrationAndSend() {
    Demux demux{};
    FakeIpccIo io{};
    ClientRecorder lpass{kClientLpass, &io, {}};
    ClientRecorder slpi{kClientSlpi, &io, {}};

    // Reject invalid client / null handler.
    bool fresh = true;
    assert(demux.registerClientLocked(kMaxClients, recordClientIrq, &lpass, &fresh) == -22);
    assert(!fresh);
    assert(demux.registerClientLocked(kClientLpass, nullptr, &lpass, &fresh) == -22);
    assert(!fresh);
    assert(!demux.hasClient(kClientLpass));

    // Enabling a signal before client registration must fail with zero MMIO writes.
    assert(!demux.enableSignal(io, kClientLpass, kSignalGlinkQmp));
    assert(io.log.empty());

    // Fresh registration succeeds.
    assert(demux.registerClientLocked(kClientLpass, recordClientIrq, &lpass, &fresh) == 0);
    assert(fresh);
    assert(demux.hasClient(kClientLpass));

    // Idempotent re-registration with identical (handler, ctx) succeeds with fresh == false.
    assert(demux.registerClientLocked(kClientLpass, recordClientIrq, &lpass, &fresh) == 0);
    assert(!fresh);

    // Conflicting handler or ctx on the same client returns -EBUSY (-16).
    assert(demux.registerClientLocked(kClientLpass, dummyHandler, &lpass, &fresh) == -16);
    assert(!fresh);
    assert(demux.registerClientLocked(kClientLpass, recordClientIrq, &slpi, &fresh) == -16);
    assert(!fresh);

    // Rollback clears slot so re-registration succeeds.
    demux.rollbackClientLocked(kClientLpass);
    assert(!demux.hasClient(kClientLpass));
    assert(demux.registerClientLocked(kClientLpass, recordClientIrq, &lpass, &fresh) == 0);
    assert(fresh);

    // Enable/disable signals for LPASS and SLPI independently.
    assert(demux.registerClientLocked(kClientSlpi, recordClientIrq, &slpi, &fresh) == 0);
    assert(fresh);
    assert(demux.enableSignal(io, kClientLpass, kSignalGlinkQmp));
    assert(demux.enableSignal(io, kClientLpass, kSignalSmp2p));
    assert(demux.enableSignal(io, kClientSlpi, kSignalGlinkQmp));
    assert(demux.enableSignal(io, kClientSlpi, kSignalSmp2p));
    assert(demux.disableSignal(io, kClientSlpi, kSignalPing));
    assert(!demux.disableSignal(io, kMaxClients, kSignalGlinkQmp));

    std::vector<std::pair<uint32_t, uint32_t>> writes;
    for (const auto &e : io.log) {
        if (e.kind == "W") writes.push_back({e.off, e.val});
    }
    assert(writes.size() == 5U);
    assert(writes[0] == std::make_pair(kRegRecvEnable, makeId(kClientLpass, kSignalGlinkQmp)));
    assert(writes[1] == std::make_pair(kRegRecvEnable, makeId(kClientLpass, kSignalSmp2p)));
    assert(writes[2] == std::make_pair(kRegRecvEnable, makeId(kClientSlpi, kSignalGlinkQmp)));
    assert(writes[3] == std::make_pair(kRegRecvEnable, makeId(kClientSlpi, kSignalSmp2p)));
    assert(writes[4] == std::make_pair(kRegRecvDisable, makeId(kClientSlpi, kSignalPing)));

    // send(proto, client, signal): MPROC only, barrier before & after SEND write.
    io.log.clear();
    assert(!demux.send(io, 1U, kClientLpass, kSignalGlinkQmp));
    assert(!demux.send(io, kProtoMproc, kMaxClients, kSignalGlinkQmp));
    assert(io.log.empty());

    assert(demux.send(io, kProtoMproc, kClientLpass, kSignalGlinkQmp));
    assert(demux.send(io, kProtoMproc, kClientSlpi, kSignalSmp2p));
    assert(io.log.size() == 6U);
    assert(io.log[0].kind == "B");
    assert(io.log[1].kind == "W" && io.log[1].off == kRegSend &&
           io.log[1].val == makeId(kClientLpass, kSignalGlinkQmp));
    assert(io.log[2].kind == "B");
    assert(io.log[3].kind == "B");
    assert(io.log[4].kind == "W" && io.log[4].off == kRegSend &&
           io.log[4].val == makeId(kClientSlpi, kSignalSmp2p));
    assert(io.log[5].kind == "B");
}

void testMultiClientDemuxNoSwallowing() {
    Demux demux{};
    FakeIpccIo io{};
    ClientRecorder lpass{kClientLpass, &io, {}};
    ClientRecorder slpi{kClientSlpi, &io, {}};

    assert(demux.registerClientLocked(kClientLpass, recordClientIrq, &lpass) == 0);
    assert(demux.registerClientLocked(kClientSlpi, recordClientIrq, &slpi) == 0);

    // Empty IRQ must write nothing and return 0.
    assert(demux.handleIrq(io) == 0U);
    assert(io.log.empty());
    assert(demux.irqCalls == 1U && demux.drained == 0U && demux.unclaimed == 0U);

    // Interleave LPASS, SLPI, unregistered AOP, and out-of-range client signals.
    io.pending = {
        makeId(kClientLpass, kSignalGlinkQmp),
        makeId(kClientSlpi, kSignalSmp2p),
        makeId(kClientAop, kSignalGlinkQmp),
        makeId(kClientLpass, kSignalSmp2p),
        makeId(kClientSlpi, kSignalGlinkQmp),
        makeId(99U, 7U),
    };

    const uint32_t count = demux.handleIrq(io);
    assert(count == 6U);
    assert(io.pending.empty());
    assert(demux.irqCalls == 2U);
    assert(demux.drained == 6U);
    assert(demux.unclaimed == 2U);
    assert(demux.clientIrqCount(kClientLpass) == 2U);
    assert(demux.clientIrqCount(kClientSlpi) == 2U);
    assert(demux.clientIrqCount(kClientAop) == 0U);
    assert(demux.clientIrqCount(kMaxClients) == 0U);

    // Neither client swallowed the other's signals, and order per client is preserved.
    assert((lpass.signals == std::vector<uint16_t>{kSignalGlinkQmp, kSignalSmp2p}));
    assert((slpi.signals == std::vector<uint16_t>{kSignalSmp2p, kSignalGlinkQmp}));

    // Bounded drain cap: 80 pending signals drain in 64 + 16 without infinite loop.
    FakeIpccIo floodIo{};
    ClientRecorder floodLpass{kClientLpass, nullptr, {}};
    Demux floodDemux{};
    assert(floodDemux.registerClientLocked(kClientLpass, recordClientIrq, &floodLpass) == 0);
    for (uint16_t i = 0U; i < 80U; ++i) {
        floodIo.pending.push_back(makeId(kClientLpass, i));
    }
    assert(floodDemux.handleIrq(floodIo) == kMaxDrainPerIrq);
    assert(floodIo.pending.size() == 80U - kMaxDrainPerIrq);
    assert(floodDemux.handleIrq(floodIo) == 80U - kMaxDrainPerIrq);
    assert(floodIo.pending.empty());
    assert(floodLpass.signals.size() == 80U);
    assert(floodLpass.signals.front() == 0U && floodLpass.signals.back() == 79U);
}

void testConcurrentIpccRegistrationAndIrq() {
    Demux demux{};
    std::mutex regLock;

    struct AtomicClient {
        uint16_t expectedClient = 0U;
        std::atomic<uint32_t> hits{0U};
    };
    AtomicClient lpass{kClientLpass};
    AtomicClient slpi{kClientSlpi};

    auto handler = [](uint16_t client, uint16_t, void *ctx) {
        auto *ac = static_cast<AtomicClient *>(ctx);
        assert(ac != nullptr && client == ac->expectedClient);
        ac->hits.fetch_add(1U, std::memory_order_relaxed);
    };

    {
        std::lock_guard<std::mutex> g(regLock);
        assert(demux.registerClientLocked(kClientLpass, handler, &lpass) == 0);
    }

    std::atomic<bool> slpiReady{false};
    std::atomic<bool> done{false};

    // Simulated primary-IRQ thread continuously draining interleaved LPASS + SLPI IDs.
    std::thread irqThread([&]() {
        struct StreamIo {
            uint32_t step = 0U;
            bool left = true;
            uint32_t read32(uint32_t off) {
                assert(off == kRegRecvId);
                if (!left) return kNoPendingIrq;
                left = false;
                return (step++ & 1U) ? makeId(kClientSlpi, kSignalGlinkQmp)
                                     : makeId(kClientLpass, kSignalGlinkQmp);
            }
            void write32(uint32_t off, uint32_t) { assert(off == kRegRecvClear); }
            void barrier() {}
        } io;

        for (unsigned i = 0U; i < 4000U; ++i) {
            io.left = true;
            (void)demux.handleIrq(io);
            if (i == 500U) {
                while (!slpiReady.load(std::memory_order_acquire)) {
                    std::this_thread::yield();
                }
            }
        }
        done.store(true, std::memory_order_release);
    });

    // Concurrently register SLPI from a separate thread while IRQ handler is active.
    std::thread slpiThread([&]() {
        std::lock_guard<std::mutex> g(regLock);
        assert(demux.registerClientLocked(kClientSlpi, handler, &slpi) == 0);
        slpiReady.store(true, std::memory_order_release);
    });

    slpiThread.join();
    irqThread.join();
    assert(done.load(std::memory_order_acquire));
    assert(lpass.hits.load(std::memory_order_relaxed) == 2000U);
    // At least all SLPI signals after iteration 500 (~1750) were delivered cleanly.
    assert(slpi.hits.load(std::memory_order_relaxed) >= 1500U);
    assert(demux.drained == 4000U);
    assert(lpass.hits.load() + slpi.hits.load() + demux.unclaimed == 4000U);
}

// Faithful Qualcomm TCSR hardware mutex register model:
//   - Writing 0 releases the lock unconditionally.
//   - Writing non-zero PID acquires ONLY if currently 0; otherwise hardware
//     ignores the write and retains the current owner.
struct FakeTcsrHw {
    std::atomic<uint32_t> owner{0U};
    std::atomic<uint32_t> writes{0U};
    std::atomic<uint32_t> reads{0U};
    std::atomic<uint32_t> delays{0U};
    std::atomic<uint32_t> barriers{0U};
    uint32_t releaseAfterReads = 0U;

    uint32_t read32(uint32_t off) {
        assert(off == 0U);
        const uint32_t r = reads.fetch_add(1U, std::memory_order_relaxed) + 1U;
        if (releaseAfterReads != 0U && r == releaseAfterReads) {
            owner.store(0U, std::memory_order_release);
        }
        return owner.load(std::memory_order_acquire);
    }

    void write32(uint32_t off, uint32_t val) {
        assert(off == 0U);
        writes.fetch_add(1U, std::memory_order_relaxed);
        if (val == 0U) {
            owner.store(0U, std::memory_order_release);
            return;
        }
        uint32_t expected = 0U;
        (void)owner.compare_exchange_strong(expected, val, std::memory_order_acq_rel,
                                            std::memory_order_acquire);
    }

    void barrier() { barriers.fetch_add(1U, std::memory_order_relaxed); }

    void delayUs(unsigned us) {
        assert(us == kTcsrSpinDelayUs);
        delays.fetch_add(1U, std::memory_order_relaxed);
    }
};

void testTcsrMutexSemanticsAndRemoteContention() {
    TcsrMutex tcsr{};
    std::mutex hostLock;
    FakeTcsrHw hw{};

    // 1. Remote DSP (PID 2) holds hardware mutex -> APPS times out cleanly,
    //    does NOT clobber remote owner (2), and releases hostLock!
    hw.owner.store(2U, std::memory_order_release);
    assert(!tcsr.lock(hostLock, hw, /*maxSpins=*/8U, /*delayUs=*/kTcsrSpinDelayUs));
    assert(hw.owner.load() == 2U);
    assert(hw.writes.load() == 8U);
    assert(hw.reads.load() == 8U);
    assert(hw.delays.load() == 7U);
    assert(tcsr.timeouts == 1U && tcsr.locks == 0U);
    // hostLock MUST be unlocked after timeout!
    assert(hostLock.try_lock());
    hostLock.unlock();

    // 2. Remote SLPI (PID 3) releases hardware mutex after 3 failed reads ->
    //    APPS acquires on attempt 4, then unlock writes 0 + readback BEFORE
    //    hostLock.unlock()!
    FakeTcsrHw hw2{};
    hw2.owner.store(3U, std::memory_order_release);
    hw2.releaseAfterReads = 3U;

    struct OrderCheckLock {
        std::mutex m;
        FakeTcsrHw *hw;
        bool sawZeroOnUnlock = false;
        void lock() { m.lock(); }
        void unlock() {
            // Hardware register must ALREADY be 0 before APPS host lock is released.
            sawZeroOnUnlock = (hw->owner.load(std::memory_order_acquire) == 0U);
            m.unlock();
        }
    } checkedLock{{}, &hw2, false};

    assert(tcsr.lock(checkedLock, hw2, /*maxSpins=*/16U, /*delayUs=*/kTcsrSpinDelayUs));
    assert(hw2.owner.load() == kTcsrAppsPid);
    assert(hw2.reads.load() == 4U);
    assert(tcsr.locks == 1U);
    const uint32_t readsBeforeUnlock = hw2.reads.load();
    tcsr.unlock(checkedLock, hw2);
    assert(checkedLock.sawZeroOnUnlock);
    assert(hw2.owner.load() == 0U);
    // Verify post-write readback executed during unlock.
    assert(hw2.reads.load() == readsBeforeUnlock + 1U);

    // Defensive: unmatched unlock is a no-op (neither writes hardware nor unlocks).
    hw2.owner.store(2U, std::memory_order_release);
    tcsr.unlock(checkedLock, hw2);
    assert(hw2.owner.load() == 2U);
}

void testConcurrentAppsTcsrMutex() {
    TcsrMutex tcsr{};
    std::mutex hostLock;
    FakeTcsrHw hw{};

    // Non-atomic shared state (simulating SMEM partition allocation metadata) +
    // atomic mutual-exclusion detector. Without APPS-side hostLock, two threads
    // writing PID 1 would both read back 1 and immediately trip inCritical != 0!
    constexpr unsigned kThreads = 4U;
    constexpr unsigned kItersPerThread = 2000U;
    std::atomic<unsigned> inCritical{0U};
    uint64_t sharedSmemCounter = 0U;

    std::vector<std::thread> workers;
    workers.reserve(kThreads);
    for (unsigned t = 0U; t < kThreads; ++t) {
        workers.emplace_back([&]() {
            for (unsigned i = 0U; i < kItersPerThread; ++i) {
                assert(tcsr.lock(hostLock, hw, /*maxSpins=*/10U, /*delayUs=*/kTcsrSpinDelayUs));
                assert(inCritical.exchange(1U, std::memory_order_acq_rel) == 0U);
                assert(hw.owner.load(std::memory_order_acquire) == kTcsrAppsPid);
                // Non-atomic read-modify-write inside critical section.
                const uint64_t cur = sharedSmemCounter;
                sharedSmemCounter = cur + 1U;
                assert(inCritical.exchange(0U, std::memory_order_acq_rel) == 1U);
                tcsr.unlock(hostLock, hw);
            }
        });
    }
    for (auto &w : workers) w.join();

    assert(sharedSmemCounter == uint64_t(kThreads) * kItersPerThread);
    assert(hw.owner.load(std::memory_order_acquire) == 0U);
    assert(tcsr.locks == kThreads * kItersPerThread);
    assert(tcsr.timeouts == 0U);
}

} // namespace

int main() {
    testRegistrationAndSend();
    testMultiClientDemuxNoSwallowing();
    testConcurrentIpccRegistrationAndIrq();
    testTcsrMutexSemanticsAndRemoteContention();
    testConcurrentAppsTcsrMutex();
    std::puts("PASS gaokun_ipcc_host");
    return 0;
}
