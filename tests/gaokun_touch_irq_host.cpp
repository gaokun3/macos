// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan + TSan test suite for SC8280XP TLMM GPIO175 summary IRQ policy
// (Guard 1 TZ-reserved skip & foreign KPSS pin scan, Guard 2 primary-IRQ storm
// breaker, Guard 3 register constants, Guard 4 Dekker-ordered wait engine).

#include "Himax/GaokunTouchIrq.h"

#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

using namespace gaokun::touch_irq;

namespace {

void testGuard1TzReservedAndForeignPinScan() {
    // Exact 16 SC8280XP TZ XPU protected GPIOs from sc8280xp-huawei-gaokun3.dts:1697:
    //   <70 2>, <74 6>, <83 4>, <125 2>, <128 2>
    const std::set<unsigned> expectedReserved = {
        70, 71,
        74, 75, 76, 77, 78, 79,
        83, 84, 85, 86,
        125, 126,
        128, 129,
    };
    assert(expectedReserved.size() == 16U);

    for (unsigned p = 0; p < 256U; ++p) {
        const bool inSet = expectedReserved.count(p) != 0U;
        assert(isTzReservedGpio(p) == inSet);
    }

    // 1. Clean board: non-KPSS enabled pins (target=0/1/2/4/5/6/7) and disabled KPSS
    //    pins (0x7a: INTR_ENABLE=0, TARGET_PROC=3) MUST pass.
    //    Assert readIntrCfg is NEVER called for any reserved pin, GPIO175, or >=228!
    std::vector<uint32_t> table(kTlmmPinCount, 0U);
    table[10]  = 0x1bU; // enabled, target=0 (not KPSS) -> allowed
    table[20]  = 0x3bU; // enabled, target=1 (not KPSS) -> allowed
    table[30]  = 0x5bU; // enabled, target=2 (not KPSS) -> allowed
    table[39]  = 0x1aU; // pen GPIO39: raw latch only (disabled) -> allowed
    table[40]  = 0x7aU; // disabled KPSS (INTR_ENABLE=0, TARGET=3) -> allowed
    table[50]  = 0x9bU; // enabled, target=4 -> allowed
    table[175] = 0x7bU; // GPIO175 itself -> skipped by scanner
    // Deliberately put toxic values in TZ-reserved slots to catch any read!
    for (unsigned r : expectedReserved) table[r] = 0xFFFFFFFFU;

    unsigned readCount = 0;
    const auto cleanRes = scanForeignKpssSummaryPins([&](unsigned pin) -> uint32_t {
        assert(pin < kTlmmPinCount); // NEVER touches 228/229 (UFS_RESET)
        assert(pin != kTouchGpio);
        assert(!expectedReserved.count(pin)); // NEVER touches TZ XPU pages!
        ++readCount;
        return table[pin];
    });
    assert(cleanRes.clean);
    assert(cleanRes.scannedPins == kTlmmPinCount - 16U - 1U); // 228 - 16 - 1 = 211
    assert(readCount == 211U);
    assert(cleanRes.foreignPin == UINT32_MAX);

    // 2. Foreign KPSS-targeted enabled pin (e.g. GPIO39 with 0x61 or 0x7b, or bit8 set 0x17b):
    //    MUST fail closed immediately and report exact pin & cfg!
    for (uint32_t badCfg : {0x61U, 0x7bU, 0x17bU, 0xFFFFFFFFU}) {
        table[39] = badCfg;
        const auto badRes = scanForeignKpssSummaryPins([&](unsigned pin) -> uint32_t {
            assert(pin < kTlmmPinCount && pin != kTouchGpio && !expectedReserved.count(pin));
            return table[pin];
        });
        assert(!badRes.clean);
        assert(badRes.foreignPin == 39U);
        assert(badRes.foreignCfg == badCfg);
    }
}

void testGuard2PrimaryIrqAndStormBreaker() {
    IrqState st{};
    uint32_t hwStatus = 0U;
    uint32_t hwCfg = kCfgFallingArmed;
    bool gicMasked = false;
    unsigned wakes = 0U;
    unsigned clears = 0U;

    auto fire = [&]() {
        return handlePrimaryIrq(
            st,
            [&]() { return hwStatus; },
            [&]() { hwStatus = 0U; ++clears; },
            [&]() { hwCfg = (hwCfg & ~kIntrCfgMask) | kCfgFallingMasked; },
            [&]() { gicMasked = true; },
            [&]() { ++wakes; });
    };

    // 1. Disarmed (armed==0): status==0 -> ignored (zero spurious bump, zero wake);
    //    status==1 -> drained (clears INTR_STATUS, zero spurious bump, zero wake).
    assert(fire() == IrqOutcome::kDisarmedIgnored);
    assert(st.loadSpuriousTotal() == 0U && st.loadFired() == 0U && wakes == 0U);
    hwStatus = 1U;
    assert(fire() == IrqOutcome::kDisarmedDrained);
    assert(hwStatus == 0U && clears == 1U && st.loadSpuriousTotal() == 0U && st.loadFired() == 0U && wakes == 0U);

    // 2. Armed valid edge -> clears status, bumps fired & seq, wakes waiter!
    __atomic_store_n(&st.armed, 1U, __ATOMIC_RELEASE);
    hwStatus = 1U;
    assert(fire() == IrqOutcome::kValidEdge);
    assert(hwStatus == 0U && st.loadFired() == 1U && st.loadSeq() == 1U && wakes == 1U);
    assert(st.isArmed() && !st.isStorm());

    // 3. 63 consecutive spurious fires -> stays armed; 1 valid edge resets streak to 0!
    for (unsigned i = 0; i < kStormLimit - 1U; ++i) {
        hwStatus = 0U;
        assert(fire() == IrqOutcome::kSpurious);
        assert(st.isArmed() && !st.isStorm() && !gicMasked);
    }
    assert(st.loadSpuriousTotal() == kStormLimit - 1U);
    hwStatus = 1U;
    assert(fire() == IrqOutcome::kValidEdge);
    assert(st.loadFired() == 2U && st.loadSeq() == 2U && wakes == 2U);
    assert(st.isArmed() && !st.isStorm() && !gicMasked);

    // 4. Now 64 consecutive spurious fires -> fire #64 trips storm breaker!
    //    Must mask GPIO175 (0x7a, preserving RAW_STATUS_EN=1), clear INTR_STATUS,
    //    mask GIC 240, set armed=0 & storm=1, and wake the worker thread!
    for (unsigned i = 0; i < kStormLimit - 1U; ++i) {
        hwStatus = 0U;
        assert(fire() == IrqOutcome::kSpurious);
        assert(st.isArmed() && !gicMasked);
    }
    hwStatus = 0U;
    assert(fire() == IrqOutcome::kStormTripped);
    assert(!st.isArmed() && st.isStorm());
    assert((hwCfg & kIntrCfgMask) == kCfgFallingMasked); // 0x7a: INTR_ENABLE=0, RAW_STATUS_EN=1!
    assert(gicMasked);
    assert(wakes == 3U);
    assert(st.loadSpuriousTotal() == (kStormLimit - 1U) + kStormLimit);

    // 5. After storm tripped (armed==0), any residual call is safely ignored.
    assert(fire() == IrqOutcome::kDisarmedIgnored);
    assert(wakes == 3U);
}

void testGuard4DekkerWaitDeterministicEdgeCases() {
    IrqState st{};
    __atomic_store_n(&st.armed, 1U, __ATOMIC_RELEASE);

    uint64_t nowNs = 1000000ULL;
    bool levelLow = false;
    bool extWake = false;
    unsigned assertCalls = 0U, clearCalls = 0U, blockCalls = 0U;

    // 1. Fast path: seq already advanced -> returns kEdge with zero waitq calls.
    __atomic_store_n(&st.seq, 5U, __ATOMIC_RELEASE);
    auto r = waitForEdgeDekker(
        st, 4U, 7500U,
        [&]() { return levelLow; },
        [&]() { return extWake; },
        [&]() { return nowNs; },
        [&](unsigned) { ++assertCalls; return true; },
        [&]() { ++clearCalls; },
        [&]() { ++blockCalls; });
    assert(r == WaitResult::kEdge && assertCalls == 0U && clearCalls == 0U && blockCalls == 0U);

    // 2. Fast path: GPIO line currently LOW -> returns kEdge immediately.
    levelLow = true;
    r = waitForEdgeDekker(
        st, 5U, 7500U,
        [&]() { return levelLow; },
        [&]() { return extWake; },
        [&]() { return nowNs; },
        [&](unsigned) { ++assertCalls; return true; },
        [&]() { ++clearCalls; },
        [&]() { ++blockCalls; });
    assert(r == WaitResult::kEdge && assertCalls == 0U);
    levelLow = false;

    // 3. Dekker post-assert race: IRQ fires AFTER assertWaitMs() but BEFORE block()!
    //    MUST call clearWait() and NEVER call block()!
    r = waitForEdgeDekker(
        st, 5U, 7500U,
        [&]() { return false; },
        [&]() { return false; },
        [&]() { return nowNs; },
        [&](unsigned remMs) {
            assert(remMs == 7500U);
            ++assertCalls;
            __atomic_store_n(&st.seq, 6U, __ATOMIC_SEQ_CST);
            return true;
        },
        [&]() { ++clearCalls; },
        [&]() { ++blockCalls; });
    assert(r == WaitResult::kEdge && assertCalls == 1U && clearCalls == 1U && blockCalls == 0U);

    // 4. Stray wakeups during 7500 ms IDLE sleep MUST loop on remaining deadline
    //    rather than returning early, then return kTimeout exactly at deadline!
    assertCalls = clearCalls = blockCalls = 0U;
    std::vector<unsigned> requestedRemMs;
    r = waitForEdgeDekker(
        st, 6U, 7500U,
        [&]() { return false; },
        [&]() { return false; },
        [&]() { return nowNs; },
        [&](unsigned remMs) {
            requestedRemMs.push_back(remMs);
            ++assertCalls;
            return true;
        },
        [&]() { ++clearCalls; },
        [&]() {
            ++blockCalls;
            // First 2 wakeups are stray (advance 2000 ms each); 3rd expires deadline!
            if (blockCalls <= 2U) nowNs += 2000ULL * 1000000ULL;
            else nowNs += 3500ULL * 1000000ULL;
        });
    assert(r == WaitResult::kTimeout);
    assert(assertCalls == 3U && clearCalls == 0U && blockCalls == 3U);
    assert(requestedRemMs.size() == 3U);
    assert(requestedRemMs[0] == 7500U && requestedRemMs[1] == 5500U && requestedRemMs[2] == 3500U);

    // 5. External wake (shutdown / rate switch) during assertWait -> clearWait + kExternal.
    assertCalls = clearCalls = blockCalls = 0U;
    r = waitForEdgeDekker(
        st, 6U, 7500U,
        [&]() { return false; },
        [&]() { return extWake; },
        [&]() { return nowNs; },
        [&](unsigned) { ++assertCalls; extWake = true; return true; },
        [&]() { ++clearCalls; },
        [&]() { ++blockCalls; });
    assert(r == WaitResult::kExternal && assertCalls == 1U && clearCalls == 1U && blockCalls == 0U);
    extWake = false;

    // 6. Storm breaker tripping mid-sleep (!isArmed()) -> returns kExternal immediately!
    assertCalls = clearCalls = blockCalls = 0U;
    r = waitForEdgeDekker(
        st, 6U, 7500U,
        [&]() { return false; },
        [&]() { return false; },
        [&]() { return nowNs; },
        [&](unsigned) { ++assertCalls; return true; },
        [&]() { ++clearCalls; },
        [&]() {
            ++blockCalls;
            __atomic_store_n(&st.armed, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&st.storm, 1U, __ATOMIC_RELEASE);
        });
    assert(r == WaitResult::kExternal && assertCalls == 1U && blockCalls == 1U);
}

// Real 2-thread TSan stress test: simulates XNU waitq (`assert_wait_timeout` /
// `clear_wait` / `thread_block` / `thread_wakeup`) while a producer thread hammers
// `handlePrimaryIrq()` for 5,000 edges and a consumer thread runs `waitForEdgeDekker()`.
// Verifies 0 lost wakeups, 0 hangs, and 0 data races under ThreadSanitizer!
void testMultiThreadDekkerStress() {
    struct MockWaitQ {
        std::mutex mu;
        std::condition_variable cv;
        bool waiting = false;
        unsigned remMs = 0;

        bool assertWait(unsigned ms) {
            std::lock_guard<std::mutex> lk(mu);
            waiting = true;
            remMs = ms;
            return true;
        }
        void clearWait() {
            std::lock_guard<std::mutex> lk(mu);
            waiting = false;
        }
        void block() {
            std::unique_lock<std::mutex> lk(mu);
            if (!waiting) return;
            cv.wait_for(lk, std::chrono::milliseconds(remMs), [&]() { return !waiting; });
            waiting = false;
        }
        void wakeup() {
            std::lock_guard<std::mutex> lk(mu);
            waiting = false;
            cv.notify_all();
        }
    };

    IrqState st{};
    __atomic_store_n(&st.armed, 1U, __ATOMIC_RELEASE);
    MockWaitQ wq{};
    std::atomic<bool> done{false};
    constexpr unsigned kEdges = 5000U;
    std::atomic<unsigned> consumerWakes{0U};

    auto nowNs = []() -> uint64_t {
        return static_cast<uint64_t>(
            std::chrono::duration_cast<std::chrono::nanoseconds>(
                std::chrono::steady_clock::now().time_since_epoch())
                .count());
    };

    std::thread producer([&]() {
        for (unsigned i = 0; i < kEdges; ++i) {
            uint32_t hwStatus = 1U;
            const auto out = handlePrimaryIrq(
                st,
                [&]() { return hwStatus; },
                [&]() { hwStatus = 0U; },
                []() {},
                []() {},
                [&]() { wq.wakeup(); });
            assert(out == IrqOutcome::kValidEdge);
            if ((i & 63U) == 0U) std::this_thread::yield();
        }
        done.store(true, std::memory_order_release);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        wq.wakeup();
    });

    uint32_t seen = 0U;
    for (;;) {
        const auto res = waitForEdgeDekker(
            st, seen, 500U,
            []() { return false; },
            [&]() { return done.load(std::memory_order_acquire); },
            nowNs,
            [&](unsigned remMs) { return wq.assertWait(remMs); },
            [&]() { wq.clearWait(); },
            [&]() { wq.block(); });
        assert(res != WaitResult::kTimeout); // ZERO lost wakeups!
        const uint32_t cur = st.loadSeq();
        if (res == WaitResult::kEdge) {
            assert(cur != seen);
            seen = cur;
            consumerWakes.fetch_add(1U, std::memory_order_relaxed);
            continue;
        }
        assert(res == WaitResult::kExternal);
        assert(done.load(std::memory_order_acquire));
        seen = st.loadSeq();
        break;
    }

    producer.join();
    assert(st.loadFired() == kEdges);
    assert(st.loadSeq() == kEdges);
    assert(seen == kEdges);
    assert(consumerWakes.load(std::memory_order_relaxed) >= 1U);
}

} // namespace

int main() {
    testGuard1TzReservedAndForeignPinScan();
    testGuard2PrimaryIrqAndStormBreaker();
    testGuard4DekkerWaitDeterministicEdgeCases();
    testMultiThreadDekkerStress();
    puts("PASS gaokun_touch_irq_host");
    return 0;
}
