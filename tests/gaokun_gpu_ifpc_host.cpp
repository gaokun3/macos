// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan + TSan test suite for A690 GMU IFPC (gpu/native/GaokunGpuIfpc.h):
//   1. Exact A6xx cpu_gpu_lock header ABI (u16 list_length=180, u16 list_offset=104)
//      and 90-pair (52 IFPC + 38 dynamic, RBBM_PERFCTR_CNTL last) packing & fault handling.
//   2. TOCTOU-free Burst-Lease state machine (0 OOB in bursts, 80 ms default quiet
//      release, 40..100 ms runtime tuning, sleepCapMs() DCVS coordination,
//      10 ms panel-off debounce, activeUsers/ringIdle exclusion, OOB_SET fail-closed,
//      OOB_CLEAR fail-safe, latency/poll telemetry).
//   3. Multi-threaded Burst-Lease stress (mutex-serialized acquire/releaseRef vs idle ticks).
//   4. Primary IRQ irqPollFence() retry & 100x1us timeout semantics.
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include "../gpu/native/GaokunGpuIfpc.h"

namespace {

using namespace gaokun::ifpc;

void testPwrupReglistAbiAndPacking() {
    // Verify all 90 register offsets are unique, < 0x10000, and RBBM_PERFCTR_CNTL is last.
    std::set<uint32_t> seen;
    for (uint32_t i = 0; i < kPwrupIfpcCount; ++i) {
        const uint32_t r = kA690IfpcRegs[i];
        assert(r < 0x10000u);
        assert(seen.insert(r).second);
    }
    for (uint32_t i = 0; i < kPwrupDynCount; ++i) {
        const uint32_t r = kA690DynRegs[i];
        assert(r < 0x10000u);
        assert(seen.insert(r).second);
    }
    assert(seen.size() == 90u);
    assert(kA690IfpcRegs[0] == 0x0841u);
    assert(kA690IfpcRegs[1] == 0x0843u);
    assert(kA690IfpcRegs[2] == 0x084fu);
    assert(kA690IfpcRegs[3] == 0x0850u);
    assert(kA690IfpcRegs[34] == 0x086fu);
    assert(kA690IfpcRegs[35] == 0x098du);
    assert(kA690IfpcRegs[36] == 0x0870u);
    assert(kA690IfpcRegs[51] == 0x087fu);
    assert(kA690DynRegs[kPwrupDynCount - 1u] == 0x0500u);

    // Build full 4 KiB page with deterministic values.
    struct MockGpu {
        uint32_t failReg = UINT32_MAX;
        uint32_t reads = 0;
    } gpu{};

    auto readGpu = [](void *c, uint32_t reg, uint32_t *val) -> int {
        auto *m = static_cast<MockGpu *>(c);
        ++m->reads;
        if (reg == m->failReg) return -1;
        *val = 0xA6900000u ^ (reg * 0x101u);
        return 0;
    };

    alignas(16) uint32_t page[kPwrupPageBytes / 4u];
    std::memset(page, 0xCC, sizeof(page));
    size_t written = 0;
    assert(buildA690PwrupReglist(readGpu, &gpu, page, sizeof(page), &written) == 0);
    assert(written == kPwrupTotalBytes);
    assert(written == 736u);
    assert(gpu.reads == 90u);

    // Verify exact A6xx cpu_gpu_lock header bytes (NOT A7xx {u8, u8, u16}!).
    A6xxCpuGpuLockHeader hdr{};
    std::memcpy(&hdr, page, sizeof(hdr));
    assert(hdr.gpu_req == 0u);
    assert(hdr.cpu_req == 0u);
    assert(hdr.turn == 0u);
    assert(hdr.list_length == 180u);
    assert(hdr.list_offset == 104u);
    // Double-check raw word[3] little-endian encoding.
    assert((page[3] & 0xffffu) == 180u);
    assert((page[3] >> 16) == 104u);

    // Verify every pair in IFPC section [0..51] and dynamic section [52..89].
    for (uint32_t i = 0; i < kPwrupIfpcCount; ++i) {
        const uint32_t reg = page[4u + i * 2u];
        const uint32_t val = page[4u + i * 2u + 1u];
        assert(reg == kA690IfpcRegs[i]);
        assert(val == (0xA6900000u ^ (reg * 0x101u)));
    }
    for (uint32_t i = 0; i < kPwrupDynCount; ++i) {
        const size_t idx = 4u + (kPwrupIfpcCount + i) * 2u;
        const uint32_t reg = page[idx];
        const uint32_t val = page[idx + 1u];
        assert(reg == kA690DynRegs[i]);
        assert(val == (0xA6900000u ^ (reg * 0x101u)));
    }
    // Verify tail of 4 KiB page is clean zero.
    for (size_t i = kPwrupTotalBytes / 4u; i < kPwrupPageBytes / 4u; ++i)
        assert(page[i] == 0u);

    // Error paths: null args, undersized buffer, MMIO read failure leaves header zeroed.
    assert(buildA690PwrupReglist(nullptr, &gpu, page, sizeof(page), &written) == -1);
    assert(buildA690PwrupReglist(readGpu, &gpu, nullptr, sizeof(page), &written) == -1);
    assert(buildA690PwrupReglist(readGpu, &gpu, page, kPwrupTotalBytes - 4u, &written) == -1);
    assert(written == 0u);

    gpu.failReg = 0x0500u; // fail on very last register
    std::memset(page, 0x55, sizeof(page));
    assert(buildA690PwrupReglist(readGpu, &gpu, page, sizeof(page), &written) == -2);
    assert(written == 0u);
    assert(page[0] == 0u && page[1] == 0u && page[2] == 0u && page[3] == 0u);
}

void testBurstLeaseStateMachine() {
    BurstLease lease{};
    uint64_t t = 1000000000ULL; // 1.0 s

    // Unarmed lease is a pass-through (gk-ifpc=0 invariance).
    uint32_t oobSetCalls = 0, oobClearCalls = 0;
    assert(lease.acquire(t, [&]() -> OobSetOutcome { ++oobSetCalls; return {true, true, 50, 5}; }));
    lease.releaseRef(t + 1000ULL);
    assert(!lease.tryIdleRelease(t + 500000000ULL, true, true, [&]() { ++oobClearCalls; return true; }));
    assert(oobSetCalls == 0u && oobClearCalls == 0u);

    // Arm at boot: starts with oobHeld=true from A690GmuPowerGx() and 80 ms default holdoff.
    assert(kDefaultIdleHoldoffMs == 80u && kIdleHoldoffNs == 80000000ULL);
    assert(kMinIdleHoldoffMs == 40u && kMaxIdleHoldoffMs == 100u);
    assert(lease.sleepCapMs(t, false) == 0u); // unarmed -> no DCVS sleep cap
    lease.arm(t);
    auto s = lease.snapshot();
    assert(s.active == 1u && s.oobHeld == 1u && s.idleHoldoffMs == 80u &&
           s.sets == 0u && s.clears == 0u && s.errs == 0u);

    // Runtime holdoff validation: strictly [40, 100] ms.
    assert(!lease.setIdleHoldoffMs(0u));
    assert(!lease.setIdleHoldoffMs(20u));
    assert(!lease.setIdleHoldoffMs(39u));
    assert(!lease.setIdleHoldoffMs(101u));
    assert(!lease.setIdleHoldoffMs(200u));
    assert(lease.idleHoldoffMs() == 80u);
    assert(lease.setIdleHoldoffMs(40u) && lease.idleHoldoffMs() == 40u);
    assert(lease.setIdleHoldoffMs(100u) && lease.idleHoldoffMs() == 100u);
    assert(lease.setIdleHoldoffMs(80u) && lease.idleHoldoffMs() == 80u);

    // 1. 60 Hz / 120 Hz animation burst (60 frames at 16.6 ms cadence) -> ZERO OOB round-trips!
    for (unsigned frame = 0; frame < 60u; ++frame) {
        t += 16600000ULL;
        assert(lease.acquire(t, [&]() -> OobSetOutcome { ++oobSetCalls; return {true, true, 40, 4}; }));
        // Mid-burst idle tick with activeUsers==1 MUST be skipped, and sleepCapMs stays at 36 ms!
        assert(!lease.tryIdleRelease(t + 300000000ULL, true, true, [&]() { ++oobClearCalls; return true; }));
        assert(lease.sleepCapMs(t + 300000000ULL, false) == 36u);
        assert(lease.sleepCapMs(t + 300000000ULL, true) == kMinIdleSleepCapMs);
        lease.releaseRef(t + 200000ULL);
        // Idle tick before 80 ms holdoff (50 ms) MUST NOT clear!
        assert(!lease.tryIdleRelease(t + 50000000ULL, false, true, [&]() { ++oobClearCalls; return true; }));
        // sleepCapMs bounds DCVS idle sleep to remaining holdoff + 2 ms (~32 ms).
        const uint32_t cap = lease.sleepCapMs(t + 50000000ULL, false);
        assert(cap >= 30u && cap <= 34u);
    }
    assert(oobSetCalls == 0u && oobClearCalls == 0u);
    s = lease.snapshot();
    assert(s.oobHeld == 1u && s.sets == 0u && s.clears == 0u && s.clearSkipsBusy == 60u);

    // 2. Ring still busy even after >= 80 ms quiet -> MUST NOT clear, and sleepCapMs stays 36 ms!
    assert(!lease.tryIdleRelease(t + 90000000ULL, false, false, [&]() { ++oobClearCalls; return true; }));
    assert(oobClearCalls == 0u && lease.snapshot().oobHeld == 1u);
    assert(lease.sleepCapMs(t + 90000000ULL, false) == 36u);

    // 2b. Quiet at 79 ms (< 80 ms) with ringIdle=true MUST NOT clear; near-expiry sleepCapMs >= 14 ms.
    assert(!lease.tryIdleRelease(t + 79000000ULL, false, true, [&]() { ++oobClearCalls; return true; }));
    assert(lease.sleepCapMs(t + 79000000ULL, false) == kMinIdleSleepCapMs);

    // 3. OOB_GPU_CLEAR failure -> FAIL-SAFE: retain oobHeld == true, bump errs!
    assert(!lease.tryIdleRelease(t + 85000000ULL, false, true, [&]() { ++oobClearCalls; return false; }));
    assert(oobClearCalls == 1u);
    s = lease.snapshot();
    assert(s.oobHeld == 1u && s.clears == 0u && s.errs == 1u);

    // 4. Successful idle release at >= 80 ms quiet with activeUsers==0 & ringIdle==true!
    t += 85000000ULL;
    assert(lease.tryIdleRelease(t, false, true, [&]() { ++oobClearCalls; return true; }));
    assert(oobClearCalls == 2u);
    s = lease.snapshot();
    assert(s.oobHeld == 0u && s.clears == 1u && s.errs == 1u);
    // Once OOB is released, sleepCapMs MUST return 0 so DCVS sleeps full 200 ms!
    assert(lease.sleepCapMs(t, false) == 0u && lease.sleepCapMs(t, true) == 0u);
    // Repeated idle tick when already released is a no-op.
    assert(!lease.tryIdleRelease(t + 50000000ULL, false, true, [&]() { ++oobClearCalls; return true; }));
    assert(oobClearCalls == 2u);

    // 5. OOB_GPU_SET failure (timeout / CM3_FATAL) -> FAIL-CLOSED: returns false, oobHeld stays 0, activeUsers stays 0!
    t += 50000000ULL;
    assert(!lease.acquire(t, [&]() -> OobSetOutcome { ++oobSetCalls; return {false, true, 10000, 200}; }));
    assert(oobSetCalls == 1u);
    s = lease.snapshot();
    assert(s.oobHeld == 0u && s.sets == 0u && s.errs == 2u && lease.activeUsers == 0u);

    // 6. Successful wakeup from GX collapsed state -> oobHeld=1, sets=1, gxWasOff=1, latency tracked!
    t += 5000000ULL;
    assert(lease.acquire(t, [&]() -> OobSetOutcome { ++oobSetCalls; return {true, true, 85, 17}; }));
    lease.releaseRef(t + 100000ULL);
    s = lease.snapshot();
    assert(s.oobHeld == 1u && s.sets == 1u && s.gxWasOff == 1u &&
           s.setWaitUsTotal == 85u && s.setWaitUsMax == 85u && s.setPollsMax == 17u);

    // 6b. Runtime 40 ms A/B tuning: does not clear at 39 ms, clears cleanly at 41 ms!
    assert(lease.setIdleHoldoffMs(40u));
    assert(lease.snapshot().idleHoldoffMs == 40u);
    assert(!lease.tryIdleRelease(t + 39000000ULL, false, true, [&]() { ++oobClearCalls; return true; }));
    assert(lease.snapshot().oobHeld == 1u);
    assert(lease.tryIdleRelease(t + 41000000ULL, false, true, [&]() { ++oobClearCalls; return true; }));
    assert(lease.snapshot().oobHeld == 0u && lease.snapshot().clears == 2u);
    assert(lease.sleepCapMs(t + 41000000ULL, false) == 0u);

    // 7. Re-acquire + panel-off rapid release: blocked at 5 ms (< 10 ms debounce), succeeds at 15 ms!
    t += 60000000ULL;
    assert(lease.acquire(t, [&]() -> OobSetOutcome { ++oobSetCalls; return {true, true, 30, 6}; }));
    lease.releaseRef(t + 100000ULL);
    assert(!lease.tryIdleRelease(t + 5000000ULL, true, true, [&]() { ++oobClearCalls; return true; }));
    assert(lease.snapshot().oobHeld == 1u);
    assert(lease.sleepCapMs(t + 5000000ULL, true) == kMinIdleSleepCapMs);
    assert(lease.tryIdleRelease(t + 15000000ULL, true, true, [&]() { ++oobClearCalls; return true; }));
    s = lease.snapshot();
    assert(s.oobHeld == 0u && s.clears == 3u && lease.sleepCapMs(t + 15000000ULL, true) == 0u);
}

void testBurstLeaseConcurrentStress() {
    std::mutex lock;
    BurstLease lease{};
    lease.idleHoldoffNs = 2000ULL; // compressed 2 us window for high transition rate
    lease.panelOffHoldoffNs = 1000ULL;
    std::atomic<uint64_t> clockNs{1000000ULL};
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> oobStateHw{1u}; // tracks hardware OOB_GPU_SET state

    {
        std::lock_guard<std::mutex> g(lock);
        lease.arm(clockNs.load());
    }

    auto submitWorker = [&](unsigned id) {
        for (unsigned i = 0; i < 4000u; ++i) {
            const uint64_t now = clockNs.fetch_add(1500ULL + (id * 250ULL));
            bool ok = false;
            {
                std::lock_guard<std::mutex> g(lock);
                ok = lease.acquire(now, [&]() -> OobSetOutcome {
                    // Must NEVER set OOB when HW already held!
                    const uint32_t prev = oobStateHw.exchange(1u);
                    assert(prev == 0u);
                    return {true, true, 12, 3};
                });
                assert(ok);
                assert(oobStateHw.load() == 1u);
                assert(lease.oobHeld);
            }
            // Simulated GX MMIO while activeUsers > 0 -> HW OOB MUST remain 1!
            assert(oobStateHw.load() == 1u);
            {
                std::lock_guard<std::mutex> g(lock);
                lease.releaseRef(clockNs.fetch_add(500ULL));
            }
        }
    };

    std::thread idleWorker([&]() {
        while (!stop.load()) {
            const uint64_t now = clockNs.fetch_add(3000ULL);
            std::lock_guard<std::mutex> g(lock);
            (void)lease.tryIdleRelease(now, false, true, [&]() {
                assert(lease.activeUsers == 0u);
                const uint32_t prev = oobStateHw.exchange(0u);
                assert(prev == 1u);
                return true;
            });
        }
    });

    std::thread w1(submitWorker, 1);
    std::thread w2(submitWorker, 2);
    w1.join();
    w2.join();
    stop.store(true);
    idleWorker.join();

    std::lock_guard<std::mutex> g(lock);
    const auto st = lease.snapshot();
    assert(st.errs == 0u);
    assert(lease.activeUsers == 0u);
    assert(st.oobHeld == oobStateHw.load());
}

void testIrqPollFence() {
    // 1. Clears on poll #16 -> succeeds, 15 delays, 15 polls, 0 timeouts.
    uint32_t polls = 0, timeouts = 0, delays = 0, reads = 0;
    bool ok = irqPollFence(
        [&](uint32_t &f) {
            ++reads;
            f = (reads < 16u) ? 1u : 0u;
            return true;
        },
        [&](unsigned us) {
            assert(us == 1u);
            ++delays;
        },
        polls, timeouts);
    assert(ok && reads == 16u && polls == 15u && delays == 15u && timeouts == 0u);

    // 2. Stuck non-zero for all 100 polls -> fails closed, 99 delays, 100 polls, 1 timeout.
    polls = timeouts = delays = reads = 0;
    ok = irqPollFence(
        [&](uint32_t &f) {
            ++reads;
            f = 3u;
            return true;
        },
        [&](unsigned us) {
            assert(us == 1u);
            ++delays;
        },
        polls, timeouts);
    assert(!ok && reads == 100u && polls == 100u && delays == 99u && timeouts == 1u);

    // 3. MMIO read error aborts immediately with timeout counter bump.
    polls = timeouts = delays = reads = 0;
    ok = irqPollFence(
        [&](uint32_t &) {
            ++reads;
            return false;
        },
        [&](unsigned) { ++delays; },
        polls, timeouts);
    assert(!ok && reads == 1u && polls == 0u && delays == 0u && timeouts == 1u);
}

} // namespace

int main() {
    testPwrupReglistAbiAndPacking();
    testBurstLeaseStateMachine();
    testBurstLeaseConcurrentStress();
    testIrqPollFence();
    std::puts("PASS gaokun_gpu_ifpc_host (A6xx pwrup_reglist + BurstLease + concurrent stress + irqPollFence)");
    return 0;
}
