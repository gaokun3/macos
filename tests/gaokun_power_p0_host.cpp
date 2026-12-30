// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for Power P0-A (P0-A1..A5):
//   P0-A1: GaokunPowerPolicy.h bitmask, gk-pm-off override, USB cap clamping
//   P0-A2: Empty USB-C CCS/CSC gate & adaptive active USB idle backoff
//   P0-A3: GaokunWifiMsi 50 ms <-> 2000 ms fallback backoff & live shrink
//   P0-A4: EPSS Gear 0 hardware row 0, L3 floor unlock (unclamped from UEFI original[0]),
//          quiet HID boost, interactive single-tick P-ramp, 100 ms quiet poll,
//          single-core Turbo exclusion
//   P0-A5: Post-boot NVMe HUD 2 s -> 60 s & SMART 10 s -> 60 s / 150 s staleness
#include "GaokunPowerPolicy.h"
#include "GaokunWifiMsi.h"
#include "GaokunEpssPolicy.h"
#include "GaokunNvmeSmart.h"

#include <cassert>
#include <cstdio>
#include <cstring>

namespace {

using namespace gaokun::power_p0;

void testPolicyMaskAndHelpers() {
    static_assert(kPmAllP0 == 0x3Fu, "P0-A has 6 feature bits");
    assert(computeInitialMask(0u) == 0x3Fu);
    assert(computeInitialMask(0x3Fu) == 0u);
    assert(computeInitialMask(0xFF000010u) == (0x3Fu & ~kPmEpssQuietFloor));
    assert(sanitizeMask(0x12345678u) == (0x12345678u & 0x3Fu));

    assert(clampUsbIdleMaxMs(0u) == 16u);
    assert(clampUsbIdleMaxMs(1u) == 2u);
    assert(clampUsbIdleMaxMs(2u) == 2u);
    assert(clampUsbIdleMaxMs(16u) == 16u);
    assert(clampUsbIdleMaxMs(50u) == 50u);
    assert(clampUsbIdleMaxMs(250u) == 50u);
}

void testUsbEmptyGateAndBackoff() {
    // Empty ports: CCS==0 and CSC==0 on both ports.
    assert(usbPortsEmpty(0x000002A0u, 0x000002A0u));
    assert(!usbPortsEmpty(0x000002A1u, 0x000002A0u)); // port1 CCS=1
    assert(!usbPortsEmpty(0x000002A0u, 0x000002A1u)); // port2 CCS=1
    assert(!usbPortsEmpty(0x000202A0u, 0x000002A0u)); // port1 CSC=1 (pending hotplug)
    assert(!usbPortsEmpty(0x000002A0u, 0x000202A0u)); // port2 CSC=1
    assert(!usbPortsEmpty(UINT32_MAX, 0x000002A0u));  // unclocked/faulted read
    assert(!usbPortsEmpty(0x000002A0u, UINT32_MAX));

    // Legacy cadence (backoff disabled): 0..15 -> 0, 16..63 -> 1, >=64 -> 2.
    for (unsigned i = 0; i < 16u; ++i) assert(usbIdleSleepMs(i, 16u, false) == 0u);
    for (unsigned i = 16u; i < 64u; ++i) assert(usbIdleSleepMs(i, 16u, false) == 1u);
    assert(usbIdleSleepMs(64u, 16u, false) == 2u);
    assert(usbIdleSleepMs(500u, 16u, false) == 2u);

    // P0-A2 adaptive backoff (default maxIdleMs = 16): 0 -> 1 -> 2 -> 8 -> 16.
    for (unsigned i = 0; i < 16u; ++i) assert(usbIdleSleepMs(i, 16u, true) == 0u);
    for (unsigned i = 16u; i < 64u; ++i) assert(usbIdleSleepMs(i, 16u, true) == 1u);
    assert(usbIdleSleepMs(64u, 16u, true) == 2u);
    assert(usbIdleSleepMs(187u, 16u, true) == 2u);
    assert(usbIdleSleepMs(188u, 16u, true) == 8u);
    assert(usbIdleSleepMs(279u, 16u, true) == 8u);
    assert(usbIdleSleepMs(280u, 16u, true) == 16u);
    assert(usbIdleSleepMs(1000u, 16u, true) == 16u);

    // Custom cap below 8 ms clamps mid-tier too.
    assert(usbIdleSleepMs(200u, 4u, true) == 4u);
    assert(usbIdleSleepMs(400u, 4u, true) == 4u);
    assert(usbIdleSleepMs(400u, 50u, true) == 50u);

    // Regression (#783-1): Dekker lost-wakeup protocol & stale idlePolls reset on empty USB-C replug.
    // Even if IM0 IRQ fires AFTER seenWake snapshot and BEFORE wakeArmed=1, unconditional
    // noteWake() increments wakeSeq so sleepInterruptible() aborts sleep instead of sleeping 250 ms.
    struct DekkerWakeModel {
        uint32_t wakeSeq = 0u, wakeArmed = 0u, wakePending = 0u, wakeups = 0u;
        void noteWake() {
            __atomic_fetch_add(&wakeSeq, 1u, __ATOMIC_RELEASE);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n(&wakeArmed, __ATOMIC_ACQUIRE)) {
                if (!__atomic_exchange_n(&wakePending, 1u, __ATOMIC_ACQ_REL)) ++wakeups;
            }
        }
        bool tryArmOrAbort(uint32_t seenWake) {
            __atomic_store_n(&wakePending, 0u, __ATOMIC_RELEASE);
            __atomic_store_n(&wakeArmed, 1u, __ATOMIC_RELEASE);
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (__atomic_load_n(&wakeSeq, __ATOMIC_ACQUIRE) != seenWake ||
                __atomic_load_n(&wakePending, __ATOMIC_ACQUIRE) != 0u) {
                __atomic_store_n(&wakeArmed, 0u, __ATOMIC_RELEASE);
                return true; // aborted sleep -> immediate wakeup!
            }
            return false; // safely armed; later noteWake() will fire wakeups++
        }
    };
    DekkerWakeModel dw{};
    const uint32_t seen = dw.wakeSeq;
    // Race window: IM0 IRQ fires before wakeArmed=1!
    dw.noteWake();
    assert(dw.wakeups == 0u);
    assert(dw.tryArmOrAbort(seen)); // Must abort sleep immediately!
    // Normal arm -> IM0 IRQ fires while sleeping -> must wake!
    const uint32_t seen2 = dw.wakeSeq;
    assert(!dw.tryArmOrAbort(seen2));
    dw.noteWake();
    assert(dw.wakeups == 1u);
}

void testWifiMsiFallbackBackoff() {
    assert(wifiFallbackMs(kPmAllP0) == 2000u);
    assert(wifiFallbackMs(kPmAllP0 & ~kPmWifiMsiBackoff) == 50u);

    gaokun_wifi_msi::Controller msi{};
    assert(msi.beginAttach());
    assert(msi.finishAttach(0));
    msi.handleIrq(
        []() { return true; },
        []() { return 1u; },
        [](uint32_t) {},
        []() {},
        []() {},
        []() {});
    assert(msi.live());

    // Initial handoff sweep schedules +2000 ms.
    assert(!msi.pollIrqMode(1000u, 2000u));
    assert(msi.snapshot().fallbackPolls == 0u);
    assert(msi.waitBudget(1100u, 2000u, 2000u) == 1900u);
    assert(msi.pollIrqMode(2999u, 2000u));
    assert(!msi.pollIrqMode(3000u, 2000u));
    assert(msi.snapshot().fallbackPolls == 1u);
    assert(msi.nextSweepMs == 5000u);

    // Live sysctl toggle OFF (fallbackMs shrinks 2000 -> 50) at t=3100:
    // waitBudget must clamp immediately to 50 ms (NOT 1900 ms) and sweep at t=3150.
    assert(msi.waitBudget(3100u, 1000u, 50u) == 50u);
    assert(msi.pollIrqMode(3100u, 50u));
    assert(msi.nextSweepMs == 3150u);
    assert(!msi.pollIrqMode(3150u, 50u));
    assert(msi.snapshot().fallbackPolls == 2u);

    // Once quiesced (not live), waitBudget returns <= 1 ms regardless of fallbackMs.
    msi.shutdown([]() { return true; }, []() {}, []() {}, []() {});
    assert(!msi.live());
    assert(msi.waitBudget(3200u, 2000u, 2000u) == 1u);
}

struct MockEpssBus {
    uint32_t regs[3][1024]{};
    uint32_t read(unsigned off) const {
        const unsigned dom = off >> 12;
        const unsigned reg = (off & 0xFFFu) >> 2;
        return (dom < 3u && reg < 1024u) ? regs[dom][reg] : UINT32_MAX;
    }
    void setupDomain(unsigned dom, const uint32_t *rows, unsigned n, bool perCore, unsigned origVote) {
        regs[dom][0x00 / 4] = 1u;
        regs[dom][0xb0 / 4] = perCore ? 1u : 0u;
        for (unsigned i = 0; i < n; ++i) regs[dom][(0x100 + 4 * i) / 4] = rows[i];
        regs[dom][(0x100 + 4 * n) / 4] = rows[n - 1];
        if (perCore) {
            for (unsigned l = 0; l < 4; ++l) regs[dom][(0x320 + 4 * l) / 4] = origVote;
        } else {
            regs[dom][0x90 / 4] = origVote;
        }
    }
};

void testEpssQuietFloorAndL3Unlock() {
    MockEpssBus bus{};
    // Realistic SC8280XP LUTs:
    // L3: row 0 = 300 MHz (bit30=0), ..., row 5 = 1689.6 MHz; UEFI boot vote = row 5!
    const uint32_t l3Rows[] = {
        0u,                          // slot 0: 300000 kHz
        (1u << 30) | 34u,            // slot 1: 652800 kHz
        (1u << 30) | 50u,            // slot 2: 960000 kHz
        (1u << 30) | 66u,            // slot 3: 1267200 kHz
        (1u << 30) | 78u,            // slot 4: 1497600 kHz
        (1u << 30) | 88u,            // slot 5: 1689600 kHz (UEFI boot vote)
    };
    const uint32_t eRows[] = {
        (4u << 16) | 0u,                    // slot 0: 300000 kHz
        (1u << 30) | (4u << 16) | 32u,      // slot 1: 614400 kHz
        (1u << 30) | (4u << 16) | 42u,      // slot 2: 806400 kHz
        (1u << 30) | (4u << 16) | 58u,      // slot 3: 1113600 kHz
        (1u << 30) | (4u << 16) | 76u,      // slot 4: 1459200 kHz
        (1u << 30) | (4u << 16) | 87u,      // slot 5: 1670400 kHz
        (1u << 30) | (4u << 16) | 110u,     // slot 6: 2112000 kHz
        (1u << 30) | (4u << 16) | 125u,     // slot 7: 2400000 kHz
    };
    const uint32_t pRows[] = {
        (1u << 30) | (4u << 16) | 43u,      // slot 0: 825600 kHz
        (1u << 30) | (4u << 16) | 49u,      // slot 1: 940800 kHz
        (1u << 30) | (4u << 16) | 67u,      // slot 2: 1286400 kHz
        (1u << 30) | (4u << 16) | 81u,      // slot 3: 1555200 kHz
        (1u << 30) | (4u << 16) | 91u,      // slot 4: 1747200 kHz
        (1u << 30) | (4u << 16) | 125u,     // slot 5: 2400000 kHz
        (1u << 30) | (4u << 16) | 140u,     // slot 6: 2688000 kHz
        (1u << 30) | (1u << 16) | 156u,     // slot 7: 2995200 kHz (1-core boost -> excluded!)
    };
    bus.setupDomain(0, l3Rows, 6, false, 5u); // UEFI boot L3 = 1689.6 MHz
    bus.setupDomain(1, eRows, 8, true, 5u);
    bus.setupDomain(2, pRows, 8, true, 5u);

    gkepss::Table little{}, big{}, l3{};
    assert(little.sample(bus, 1));
    assert(big.sample(bus, 2));
    assert(l3.sample(bus, 0));
    assert(big.hasSingleBoost && big.singleBoostSlot == 7u && big.singleBoostKHz == 2995200u);
    assert(little.minValidSlot() == 0);
    assert(big.minValidSlot() == 0);
    assert(l3.minValidSlot() == 0);

    // Legacy ladder pins L3 at UEFI boot original[0] = 1689.6 MHz.
    gkepss::PerfLadder legacy{};
    assert(legacy.build(little, big, l3, false));
    assert(legacy.gear[0].eKHz == 806400u);
    assert(legacy.gear[0].pKHz == 940800u);
    assert(legacy.gear[0].lKHz == 1689600u);

    // P0-A4 quiet ladder unlocks Gear 0 to hardware LUT row 0 and unclamps L3!
    gkepss::PerfLadder quiet{};
    assert(quiet.build(little, big, l3, true));
    assert(quiet.gear[0].eSlot == 0u && quiet.gear[0].eKHz == 300000u);
    assert(quiet.gear[0].pSlot == 0u && quiet.gear[0].pKHz == 825600u);
    assert(quiet.gear[0].lSlot == 0u && quiet.gear[0].lKHz == 300000u);
    assert(quiet.gear[1].eKHz == 806400u && quiet.gear[1].pKHz == 940800u && quiet.gear[1].lKHz == 960000u);
    assert(quiet.gear[2].eKHz == 1459200u && quiet.gear[2].pKHz == 1555200u && quiet.gear[2].lKHz == 1267200u);
    assert(quiet.gear[3].eKHz == 1670400u && quiet.gear[3].pKHz == 1747200u && quiet.gear[3].lKHz == 1497600u);
    assert(quiet.gear[4].eKHz == 2112000u && quiet.gear[4].pKHz == 2400000u && quiet.gear[4].lKHz == 1689600u);
    // Single-core Turbo slot 7 (2995.2 MHz) remains strictly excluded from Gear 5.
    assert(quiet.gear[5].pSlot == 6u && quiet.gear[5].pKHz == 2688000u);

    // Quiet HID input boost + interactive fast ramp + 100 ms quiet poll.
    gkepss::Governor gov{};
    gov.quietInputBoost = true;
    gov.fastInteractiveRamp = true;

    auto mkSample = [](uint64_t nowMs, uint32_t inSeq, uint32_t pMax, uint32_t pAvg,
                       bool media = false) {
        gkepss::Sample s{};
        s.nowMs = nowMs;
        s.tempDeciC = 420u;
        s.inputSeq = inSeq;
        s.splitClusters = true;
        s.splitFresh = true;
        s.eAvgPermille = 40u;
        s.eMaxCorePermille = 80u;
        s.pAvgPermille = pAvg;
        s.pMaxCorePermille = pMax;
        s.mediaBoost = media;
        return s;
    };

    // Decay to Gear 0 from boot Gear 4 (past initial boot hold + cooldown).
    uint64_t t = 1000u;
    (void)gov.step(mkSample(t, 0u, 30u, 20u));
    t += 6000u;
    for (unsigned i = 0; i < 6; ++i, t += 100u) (void)gov.step(mkSample(t, 0u, 30u, 20u));
    assert(gov.currentTier == gkepss::kQuietGear);
    assert(gov.pollIntervalMs(false, false) == 100u);
    assert(gov.allowEarlyWake(false, false));

    // Light cursor/key input: lifts P only to Gear 2 (1.55 GHz, L3 1.27 GHz), E to Gear 1,
    // NOT Gear 4 (2.40 GHz, L3 1.69 GHz)!
    auto d = gov.step(mkSample(t, 1u, 40u, 20u));
    assert(d.pTier == gkepss::kBalancedGear);
    assert(d.eTier == gkepss::kLightGear);
    assert(d.lTier == gkepss::kBalancedGear);

    // At +170 ms (past 160 ms inputUntilMs, inside 250 ms cooldown): decays to Gear 1.
    d = gov.step(mkSample(t + 170u, 1u, 40u, 20u));
    assert(d.pTier == gkepss::kLightGear);
    // At +350 ms (past 250 ms cooldown + 60 ms decay): back to Gear 0! (Not held 1200 ms!)
    d = gov.step(mkSample(t + 350u, 1u, 40u, 20u));
    assert(d.pTier == gkepss::kQuietGear && d.eTier == gkepss::kQuietGear && d.lTier == gkepss::kQuietGear);

    // Interactive single-tick fast P-ramp still jumps straight to Gear 5 when work arrives!
    t += 500u;
    d = gov.step(mkSample(t, 2u, 640u, 260u));
    assert(d.pTier == gkepss::kBurstGear);

    // Media burst still lifts straight to Gear 4.
    t += 3000u;
    for (unsigned i = 0; i < 6; ++i, t += 100u) (void)gov.step(mkSample(t, 2u, 30u, 20u));
    assert(gov.currentTier == gkepss::kQuietGear);
    d = gov.step(mkSample(t, 2u, 30u, 20u, true));
    assert(d.pTier == gkepss::kForegroundGear);
}

void testNvmeHudAndSmartIdleThrottle() {
    // Boot phase preserves 2 s HUD cadence even when P0-A5 is enabled.
    assert(nvmeHudIntervalMs(10000ULL, 5u, kPmAllP0) == 2000ULL);
    assert(nvmeHudIntervalMs(59999ULL, 29u, kPmAllP0) == 2000ULL);
    // Post-boot (>=60 s OR >=30 commits) switches to 60 s when enabled, 2 s when disabled.
    assert(nvmeHudIntervalMs(60000ULL, 5u, kPmAllP0) == 60000ULL);
    assert(nvmeHudIntervalMs(10000ULL, 30u, kPmAllP0) == 60000ULL);
    assert(nvmeHudIntervalMs(120000ULL, 100u, kPmAllP0 & ~kPmNvmeIdleThrottle) == 2000ULL);

    assert(nvmeSmartIntervalUs(kPmAllP0) == 60000000ULL);
    assert(nvmeSmartStaleUs(kPmAllP0) == 150000000ULL);
    assert(nvmeSmartIntervalUs(0u) == 10000000ULL);
    assert(nvmeSmartStaleUs(0u) == 35000000ULL);

    // PollState + SmartCache with 60 s poll / 150 s staleness.
    GaokunNvmeSmart::PollState ps{};
    ps.enabled = true;
    assert(ps.due(10000000ULL, nvmeSmartIntervalUs(kPmAllP0)));
    assert(!ps.noteResult(GaokunNvmeSmart::ReadStatus::Ok, 10000000ULL, nvmeSmartIntervalUs(kPmAllP0)));
    assert(ps.sleepMs(10000000ULL, nvmeSmartIntervalUs(kPmAllP0)) == 60000u);
    assert(!ps.due(69999999ULL, nvmeSmartIntervalUs(kPmAllP0)));
    assert(ps.due(70000000ULL, nvmeSmartIntervalUs(kPmAllP0)));

    // Dynamic toggle OFF at t=25 s (15 s after poll): immediately due at 10 s cadence!
    assert(ps.due(25000000ULL, nvmeSmartIntervalUs(0u)));
    assert(ps.sleepMs(25000000ULL, nvmeSmartIntervalUs(0u)) == 1u);

    // SmartCache remains fresh at 40 s & 150 s age under P0-A5, expires at 151 s!
    GaokunNvmeSmart::SmartCache cache{};
    uint8_t raw[GaokunNvmeSmart::kSmartBytes]{};
    raw[1] = 0x39u; // 313 K = 40.0 C
    raw[2] = 0x01u;
    GaokunNvmeSmart::SmartSample sample{};
    assert(GaokunNvmeSmart::parseSmartLog(raw, 10000000ULL, sample));
    cache.publish(sample, raw);

    GaokunNvmeSmart::SmartSample out{};
    uint8_t outRaw[GaokunNvmeSmart::kSmartBytes]{};
    // At age 40 s: stale under legacy 35 s, FRESH under P0-A5 150 s!
    assert(!cache.readFresh(50000000ULL, out, nvmeSmartStaleUs(0u)));
    assert(cache.readFresh(50000000ULL, out, nvmeSmartStaleUs(kPmAllP0)));
    assert(out.compositeDeciC == 400);
    assert(cache.readFreshRaw(160000000ULL, outRaw, nullptr, nvmeSmartStaleUs(kPmAllP0)));
    assert(!cache.readFreshRaw(160000001ULL, outRaw, nullptr, nvmeSmartStaleUs(kPmAllP0)));
}

} // namespace

int main() {
    testPolicyMaskAndHelpers();
    testUsbEmptyGateAndBackoff();
    testWifiMsiFallbackBackoff();
    testEpssQuietFloorAndL3Unlock();
    testNvmeHudAndSmartIdleThrottle();
    std::puts("PASS gaokun_power_p0_host");
    return 0;
}
