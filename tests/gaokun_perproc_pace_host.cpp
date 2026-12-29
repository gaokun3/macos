// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../gpu/native/GaokunPerProcPace.h"
#include <cassert>
#include <cstdio>

int main() {
    // 1. Fence ordering and 32-bit wraparound.
    assert(!gkpace::ringBusy(0, 0));
    assert(!gkpace::ringBusy(10, 0));
    assert(!gkpace::ringBusy(10, 10));
    assert(!gkpace::ringBusy(11, 10));
    assert(gkpace::ringBusy(9, 10));
    assert(gkpace::ringBusy(0xffffffffu, 1u));
    assert(!gkpace::ringBusy(1u, 1u));
    assert(!gkpace::ringBusy(2u, 0xffffffffu));
    assert(gkpace::ringBusy(0xfffffffeu, 0xffffffffu));

    // 2. Bounded wait-budget calculation and clock safety.
    assert(gkpace::waitLeftUs(1000, 1000, 50000) == 50000);
    assert(gkpace::waitLeftUs(1000, 11000, 50000) == 40000);
    assert(gkpace::waitLeftUs(1000, 51000, 50000) == 0);
    assert(gkpace::waitLeftUs(1000, 99999, 50000) == 0);
    assert(gkpace::waitLeftUs(1000, 999, 50000) == 0); // backwards clock fails closed
    assert(gkpace::waitLeftUs(1000, 1000, 0) == 0);
    assert(gkpace::waitLeftUs(UINT64_MAX - 10, UINT64_MAX, 50) == 40);

    // 3. Fast path: idle ring takes arrival timestamp once, performs zero sleeps.
    {
        unsigned clockCalls = 0, pauseCalls = 0;
        const auto res = gkpace::throttleForeign(
            [&]() -> uint64_t { ++clockCalls; return 1000; },
            [&](uint32_t &epoch) {
                epoch = 7;
                return gkpace::ringBusy(42, 42) ? gkpace::Probe::Busy : gkpace::Probe::Idle;
            },
            [&](uint32_t, uint32_t) { ++pauseCalls; return true; });
        assert(res.status == gkpace::Status::Idle && res.sleeps == 0 &&
               clockCalls == 1 && pauseCalls == 0);
    }

    // 4. Normal completion: yields across 3 wakeups until foreign job completes.
    {
        uint64_t t = 5000;
        uint32_t done = 100, submitted = 101, curEpoch = 10;
        uint32_t lastEpochSeen = 0, lastLeftSeen = 0;
        const auto res = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                epoch = curEpoch;
                return gkpace::ringBusy(done, submitted) ? gkpace::Probe::Busy : gkpace::Probe::Idle;
            },
            [&](uint32_t epoch, uint32_t left) {
                lastEpochSeen = epoch;
                lastLeftSeen = left;
                t += 8000;
                ++curEpoch;
                if (curEpoch == 13) done = 101;
                return true;
            },
            50000);
        assert(res.status == gkpace::Status::Idle && res.sleeps == 3);
        assert(lastEpochSeen == 12);
        assert(lastLeftSeen == 50000 - 16000);
    }

    // 5. Compositor priority: while WebGL sleeps for foreign job 101, WindowServer
    //    queues compositor frame 102; WebGL continues yielding until 102 also finishes.
    {
        uint64_t t = 10000;
        uint32_t done = 100, submitted = 101, curEpoch = 1;
        unsigned step = 0;
        const auto res = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                epoch = curEpoch;
                return gkpace::ringBusy(done, submitted) ? gkpace::Probe::Busy : gkpace::Probe::Idle;
            },
            [&](uint32_t, uint32_t) {
                ++step;
                t += 5000;
                ++curEpoch;
                if (step == 1) {
                    // WindowServer submits 102 while foreign job 101 finishes.
                    submitted = 102;
                    done = 101;
                } else if (step == 2) {
                    // Compositor frame 102 finishes -> ring idle.
                    done = 102;
                }
                return true;
            },
            50000);
        assert(res.status == gkpace::Status::Idle && res.sleeps == 2 &&
               done == 102 && submitted == 102);
    }

    // 6. Multi-client contention: two foreign clients wake on the same completion;
    //    client A submits 202 under the lock, so client B sees ringBusy and sleeps again.
    {
        uint32_t done = 201, submitted = 201;
        const auto resA = gkpace::throttleForeign(
            []() -> uint64_t { return 1000; },
            [&](uint32_t &epoch) {
                epoch = 1;
                return gkpace::ringBusy(done, submitted) ? gkpace::Probe::Busy : gkpace::Probe::Idle;
            },
            [](uint32_t, uint32_t) { return true; });
        assert(resA.status == gkpace::Status::Idle && resA.sleeps == 0);
        submitted = 202;

        uint64_t t = 2000;
        const auto resB = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                epoch = 2;
                return gkpace::ringBusy(done, submitted) ? gkpace::Probe::Busy : gkpace::Probe::Idle;
            },
            [&](uint32_t, uint32_t) { t += 1000; done = 202; return true; });
        assert(resB.status == gkpace::Status::Idle && resB.sleeps == 1);
    }

    // 7. Budget cap: wedged GPU never blocks forever and reports BudgetExhausted.
    {
        uint64_t t = 0;
        const auto res = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                epoch = 1;
                return gkpace::ringBusy(5, 6) ? gkpace::Probe::Busy : gkpace::Probe::Idle;
            },
            [&](uint32_t, uint32_t left) {
                assert(left > 0 && left <= gkpace::kForeignBudgetUs);
                t += 1000;
                return true;
            },
            5000);
        assert(res.status == gkpace::Status::BudgetExhausted && res.sleeps == 5 && t == 5000);
    }

    // 7b. Budget starts BEFORE first busy() so beforeSubmit() wait counts against it.
    {
        uint64_t t = 10000;
        uint32_t firstLeft = 0;
        const auto res = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                // First beforeSubmit() consumes 32 ms of the 50 ms budget.
                if (t == 10000) t += 32000;
                epoch = 4;
                return gkpace::ringBusy(5, 6) ? gkpace::Probe::Busy : gkpace::Probe::Idle;
            },
            [&](uint32_t, uint32_t left) {
                if (!firstLeft) firstLeft = left;
                t += left;
                return true;
            },
            50000);
        assert(firstLeft == 18000);
        assert(res.status == gkpace::Status::BudgetExhausted && res.sleeps == 1 && t == 60000);
    }

    // 7c. If first beforeSubmit() exhausts the entire budget, pause() is not entered.
    {
        uint64_t t = 20000;
        unsigned pauseCalls = 0;
        const auto res = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                t += 55000;
                epoch = 5;
                return gkpace::Probe::Busy;
            },
            [&](uint32_t, uint32_t) { ++pauseCalls; return true; },
            50000);
        assert(res.status == gkpace::Status::BudgetExhausted && res.sleeps == 0 && pauseCalls == 0);
    }

    // 7d. Exact-deadline exhaustion after final pause() MUST NOT start a 251st
    //     blocking busy()/beforeSubmit() probe (no 250 ms -> 282 ms overshoot).
    {
        uint64_t t = 0;
        unsigned busyCalls = 0;
        const auto res = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                ++busyCalls;
                // A 251st call at t == 250,000 us would simulate a 32 ms scanFence wait.
                if (t >= gkpace::kForeignBudgetUs) t += 32000;
                epoch = busyCalls;
                return gkpace::Probe::Busy;
            },
            [&](uint32_t, uint32_t left) {
                t += left < 1000u ? left : 1000u;
                return true;
            },
            gkpace::kForeignBudgetUs);
        assert(res.status == gkpace::Status::BudgetExhausted);
        assert(res.sleeps == 250u && busyCalls == 250u && t == gkpace::kForeignBudgetUs);
    }

    // 7e. Explicit escape-hatch dispatch policy on BudgetExhausted & CannotSleep:
    //     dispatch proceeds only if post-unlock ready() is still true; if closed/
    //     draining/poisoned during the final pause(), caller aborts without dispatch.
    {
        auto shouldDispatch = [](gkpace::Result res, bool readyNow) {
            return res.status != gkpace::Status::Aborted && readyNow;
        };
        assert(shouldDispatch({gkpace::Status::BudgetExhausted, 250u}, true));
        assert(!shouldDispatch({gkpace::Status::BudgetExhausted, 250u}, false));
        assert(shouldDispatch({gkpace::Status::CannotSleep, 0u}, true));
        assert(!shouldDispatch({gkpace::Status::CannotSleep, 0u}, false));
        assert(!shouldDispatch({gkpace::Status::Aborted, 1u}, true));
    }

    // 8. Concurrent clientClose() setting draining_=true (while live_ is still true)
    //    during pause() returns Aborted so runCore() skips dispatch with kIOReturnNotReady.
    {
        uint64_t t = 100;
        bool live = true, draining = false, ringPoisoned = false, procVmPoisoned = false;
        auto ready = [&]() { return live && !draining && !ringPoisoned && !procVmPoisoned; };
        const auto res = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                if (!ready()) return gkpace::Probe::Abort;
                epoch = 3;
                return gkpace::ringBusy(1, 2) ? gkpace::Probe::Busy : gkpace::Probe::Idle;
            },
            [&](uint32_t, uint32_t) {
                t += 500;
                draining = true; // live_ still temporarily true during clientClose() dropViews()
                return true;
            });
        assert(res.status == gkpace::Status::Aborted && res.sleeps == 1);
        assert(live && draining && !ready());
    }

    // 8b. Concurrent draining_ during first beforeSubmit() aborts without sleeping.
    {
        uint64_t t = 100;
        bool live = true, draining = false;
        unsigned pauseCalls = 0;
        const auto res = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                if (!live || draining) return gkpace::Probe::Abort;
                // Simulate beforeSubmit() dropping lock and clientClose() setting draining_.
                t += 1000;
                draining = true;
                if (!live || draining) return gkpace::Probe::Abort;
                epoch = 6;
                return gkpace::Probe::Busy;
            },
            [&](uint32_t, uint32_t) { ++pauseCalls; return true; });
        assert(res.status == gkpace::Status::Aborted && res.sleeps == 0 && pauseCalls == 0);
    }

    // 8c. Ring or per-process VM poison during pause() returns Aborted.
    {
        uint64_t t = 100;
        bool procVmPoisoned = false;
        const auto res = gkpace::throttleForeign(
            [&]() { return t; },
            [&](uint32_t &epoch) {
                if (procVmPoisoned) return gkpace::Probe::Abort;
                epoch = 7;
                return gkpace::Probe::Busy;
            },
            [&](uint32_t, uint32_t) {
                t += 200;
                procVmPoisoned = true;
                return true;
            });
        assert(res.status == gkpace::Status::Aborted && res.sleeps == 1);
    }

    // 9. Non-sleepable caller exits cleanly with CannotSleep (and post-check catches drain).
    {
        unsigned pauseCalls = 0;
        bool draining = false;
        const auto res = gkpace::throttleForeign(
            []() -> uint64_t { return 100; },
            [](uint32_t &epoch) { epoch = 9; return gkpace::Probe::Busy; },
            [&](uint32_t, uint32_t) { ++pauseCalls; draining = true; return false; });
        assert(res.status == gkpace::Status::CannotSleep && res.sleeps == 0 &&
               pauseCalls == 1 && draining);
    }

    std::puts("PASS per-process ring backpressure");
    return 0;
}
