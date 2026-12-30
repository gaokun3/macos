// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include "GaokunEpss.h"
#include "GaokunEpssPolicy.h"

namespace {

void testPerfLadderAndSingleCoreBoostFilter() {
    gkepss::Table little{}, big{}, l3{};
    // Populate realistic SC8280XP multi-core LUT + trailing single-core boost (level=0).
    const unsigned lRates[] = {691200u, 825600u, 1113600u, 1459200u, 1670400u, 2112000u, 2400000u, 0u};
    const unsigned bRates[] = {844800u, 960000u, 1286400u, 1555200u, 1747200u, 2400000u, 2688000u, 0u};
    const unsigned cRates[] = {1017600u, 1267200u, 1497600u, 1689600u};
    little.count = 8; for (unsigned i = 0; i < 8; ++i) little.level[i] = lRates[i];
    big.count    = 8; for (unsigned i = 0; i < 8; ++i) big.level[i]    = bRates[i];
    l3.count     = 4; for (unsigned i = 0; i < 4; ++i) l3.level[i]     = cRates[i];
    l3.original[0] = 1u; // firmware L3 floor = 1267200 kHz

    gkepss::PerfLadder ladder{};
    assert(ladder.build(little, big, l3));
    assert(ladder.valid);
    // Gear 0 picks energy knee >=800/900 MHz and honors L3 firmware floor (1267200).
    assert(ladder.gear[0].eKHz == 825600u && ladder.gear[0].pKHz == 960000u && ladder.gear[0].lKHz == 1267200u);
    // Gear 1, 3, 4 align with verified 1.11/1.29, 1.67/1.75, 2.11/2.40 GHz points.
    assert(ladder.gear[1].eKHz == 1113600u && ladder.gear[1].pKHz == 1286400u);
    assert(ladder.gear[3].eKHz == 1670400u && ladder.gear[3].pKHz == 1747200u && ladder.gear[3].lKHz == 1689600u);
    assert(ladder.gear[4].eKHz == 2112000u && ladder.gear[4].pKHz == 2400000u && ladder.gear[4].lKHz == 1689600u);
    // Gear 5 selects highest valid multi-core slot (index 6), NEVER the level==0 single-core boost slot (index 7)!
    assert(ladder.gear[5].eSlot == 6u && ladder.gear[5].eKHz == 2400000u);
    assert(ladder.gear[5].pSlot == 6u && ladder.gear[5].pKHz == 2688000u);
    for (unsigned g = 0; g < gkepss::kGearCount; ++g) {
        assert(ladder.gear[g].lSlot >= l3.original[0]);
    }
}

void testCpuSampler() {
    gkepss::CpuSampler s{};
    assert(s.update({100, 50, 1000, 0}) == 0u);
    assert(s.update({102, 50, 1008, 0}) == 0u);
    assert(s.update({140, 50, 1040, 0}) == 500u);
    assert(s.update({144, 50, 1116, 0}) == 275u);
    gkepss::CpuSampler jitter{};
    assert(jitter.update({0, 0, 0, 0}) == 0u);
    assert(jitter.update({6, 0, 74, 0}) == 75u);
    assert(jitter.update({14, 0, 146, 0}) == 88u);
    assert(jitter.update({20, 0, 220, 0}) == 82u);
    gkepss::CpuSampler wrap{};
    assert(wrap.update({0xfffffff0u, 0xfffffff8u, 0xffffff00u, 0u}) == 0u);
    assert(wrap.update({0x10u, 0x08u, 0xffffff98u, 0u}) == 240u);
}

void testBootAndSmoothQuietDecay() {
    gkepss::Governor gov{};
    // Boot starts at Foreground (Gear 4) and holds for 1500 ms.
    auto d = gov.step({1000, 400, 0, 0, 40, false, false});
    assert(d.tier == gkepss::kForegroundGear && d.mode == 3u && !d.hot && !d.sensorBad);
    assert(!gov.allowEarlyWake(false, false));
    assert(gov.pollIntervalMs(false, false) == 20u);

    // After boost + cooldown expires, decays smoothly 1 gear per 60 ms down to Quiet (Gear 0).
    uint64_t t = 4000;
    unsigned prev = d.tier;
    for (int i = 0; i < 6; ++i) {
        t += 60;
        d = gov.step({t, 400, 0, 0, 40, false, false});
        assert(d.tier <= prev && prev - d.tier <= 1u);
        prev = d.tier;
    }
    assert(d.tier == gkepss::kQuietGear);
    assert(gov.allowEarlyWake(false, false));
    assert(gov.pollIntervalMs(false, false) == 50u);
}

void testInputPreBoostAnd120HzFrameDeadline() {
    gkepss::Governor gov{};
    (void)gov.step({1000, 400, 5, 0, 40, false, false});
    // Decay to Gear 0.
    for (uint64_t t = 4000; t <= 4500; t += 60)
        (void)gov.step({t, 400, 5, 0, 40, false, false});
    assert(gov.currentTier == gkepss::kQuietGear);

    // Touch / keyboard input snaps immediately to Gear 4 (150 ms pre-boost).
    auto d = gov.step({4600, 400, 6, 0, 40, false, false});
    assert(d.tier == gkepss::kForegroundGear);

    // Decay back to Gear 1.
    for (uint64_t t = 6000; t <= 6600; t += 60)
        d = gov.step({t, 400, 6, 0, 40, false, false});
    assert(d.tier == gkepss::kQuietGear);

    // 120 Hz heavy frame (gap=8333 us, cost=7500 us >= overUs 7200 us) jumps straight up to >= Gear 4!
    assert(gkepss::Governor::isHeavyFrame(7500u, 8333u));
    assert(!gkepss::Governor::isHeavyFrame(3000u, 8333u));
    gkepss::Sample heavy{7000, 400, 6, 1, 60, false, false};
    heavy.lastFrameCostUs = 7500u;
    heavy.lastGapUs = 8333u;
    d = gov.step(heavy);
    assert(d.tier >= gkepss::kForegroundGear);

    // Another over-budget 120 Hz frame while at Gear 4 jumps to Burst (Gear 5) when cool!
    heavy.nowMs = 7020;
    d = gov.step(heavy);
    assert(d.tier == gkepss::kBurstGear);

    // 4 consecutive calm 120 Hz frames (< 60% of 5800 = 3480 us) step down smoothly 5 -> 4 -> 3 -> 2 -> 1!
    gkepss::Sample calm{7600, 400, 6, 1, 50, false, false};
    calm.lastFrameCostUs = 2000u;
    calm.lastGapUs = 8333u;
    // Let boost hold expire first, then feed calm frames.
    calm.nowMs = 9500;
    unsigned before = gov.currentTier;
    for (int f = 0; f < 4; ++f) {
        calm.nowMs += 20;
        d = gov.step(calm);
    }
    assert(d.tier == before - 1u);
}

void testProgressiveJointThermalAndGpuYield() {
    gkepss::Governor gov{};
    // Cool heavy CPU burst -> Burst (Gear 5).
    gkepss::Sample s{1000, 500, 0, 0, 350, false, false};
    auto d = gov.step(s);
    assert(d.tier == gkepss::kBurstGear && d.thermalCap == gkepss::kBurstGear && !d.gpuYield);

    // Joint temperature hits 61.0 C -> caps at Gear 4.
    s.nowMs = 1100; s.tempDeciC = 610;
    d = gov.step(s);
    assert(d.tier == gkepss::kForegroundGear && d.thermalCap == gkepss::kForegroundGear);

    // Joint temperature driven by GPU (cpu=52.0 C, gpu=65.0 C) -> caps CPU at Gear 3!
    s.nowMs = 1200; s.tempDeciC = 520; s.gpuTempDeciC = 650;
    d = gov.step(s);
    assert(d.tier == gkepss::kNormalGear && d.thermalCap == gkepss::kNormalGear);

    // Joint 69.0 C -> Gear 2; Joint 73.0 C -> Gear 1 (hot).
    s.nowMs = 1300; s.tempDeciC = 690; s.gpuTempDeciC = 600;
    d = gov.step(s);
    assert(d.tier == gkepss::kBalancedGear && d.thermalCap == gkepss::kBalancedGear);
    s.nowMs = 1400; s.tempDeciC = 730;
    d = gov.step(s);
    assert(d.tier == gkepss::kLightGear && d.hot && d.mode == 4u);

    // 2.5 C hysteresis: 71.0 C stays at Gear 1; 70.5 C releases to Gear 2; cool 50.0 C releases to Gear 5.
    s.nowMs = 1500; s.tempDeciC = 710; s.gpuTempDeciC = 500;
    d = gov.step(s);
    assert(d.tier == gkepss::kLightGear && d.hot);
    s.nowMs = 1600; s.tempDeciC = 705;
    d = gov.step(s);
    assert(d.tier == gkepss::kBalancedGear && !d.hot);
    s.nowMs = 1700; s.tempDeciC = 500;
    d = gov.step(s);
    assert(d.tier == gkepss::kBurstGear && d.thermalCap == gkepss::kBurstGear);

    // GPU-Priority Thermal Yield: Adreno 690 at Level 5, GPU 58.0 C, CPU flush 1200 us (<2500)
    // -> proactively yields CPU down to Gear 3 before GPU hits its 60 C Warm wall!
    s.nowMs = 1800; s.tempDeciC = 550; s.gpuTempDeciC = 580; s.gpuLevel = 5; s.lastFlushUs = 1200;
    d = gov.step(s);
    assert(d.gpuYield && d.tier == gkepss::kNormalGear);

    // Hysteresis: stays yielded at GPU 56.0 C; releases when GPU drops <= 55.5 C.
    s.nowMs = 1900; s.gpuTempDeciC = 560;
    d = gov.step(s);
    assert(d.gpuYield && d.tier == gkepss::kNormalGear);
    s.nowMs = 2000; s.gpuTempDeciC = 555;
    d = gov.step(s);
    assert(!d.gpuYield && d.tier == gkepss::kBurstGear);

    // Hardware LMh Anti-Windup: observedBig lags requestedBig by >100 MHz -> refuses Gear 5 chase.
    s.nowMs = 2100; s.gpuLevel = 1; s.gpuTempDeciC = 450;
    s.requestedBigKHz = 2688000u; s.observedBigKHz = 2400000u;
    d = gov.step(s);
    assert(d.lmhLimited && d.tier == gkepss::kForegroundGear);

    // Unreadable TSENS (0) -> fail-safe Gear 0 (mode 7) even in staticPin mode.
    s.nowMs = 2200; s.tempDeciC = 0; s.staticPin = true;
    d = gov.step(s);
    assert(d.tier == gkepss::kQuietGear && d.mode == 7u && d.sensorBad);
}

void testLmhSustainedClampBackoffAndRelease() {
    gkepss::Governor gov{};
    // Reproducer: start at G4, 43 C, 500 permille busy, observed big clamped at 2,400,000 kHz,
    // feeding previous decision back as requested clock (G4=2,400,000 / G5=2,688,000).
    uint64_t t = 1000;
    unsigned prevTier = gkepss::kForegroundGear;
    unsigned changes = 0;
    uint32_t reqBig = 2400000u;
    for (unsigned poll = 0; poll < 100u; ++poll) {
        gkepss::Sample s{t, 430, 0, 0, 500, false, false};
        s.observedBigKHz = 2400000u;
        s.requestedBigKHz = reqBig;
        auto d = gov.step(s);
        if (d.tier != prevTier) ++changes;
        prevTier = d.tier;
        reqBig = (d.tier == gkepss::kBurstGear) ? 2688000u : 2400000u;
        t += gov.pollIntervalMs(false, false);
    }
    // Must latch G4 with exponential backoff instead of 100 oscillations in 100 polls!
    assert(changes <= 6u);
    assert(prevTier == gkepss::kForegroundGear);

    // Once hardware LMh lifts (observedBig follows requestedBig), the next recovery
    // probe cleanly re-enters G5 and stays there with zero further drops.
    bool recoveredG5 = false;
    for (unsigned poll = 0; poll < 250u; ++poll) {
        gkepss::Sample s{t, 430, 0, 0, 500, false, false};
        s.observedBigKHz = reqBig; // hardware no longer throttling
        s.requestedBigKHz = reqBig;
        auto d = gov.step(s);
        reqBig = (d.tier == gkepss::kBurstGear) ? 2688000u : 2400000u;
        if (d.tier == gkepss::kBurstGear && !d.lmhLimited) recoveredG5 = true;
        if (recoveredG5) assert(d.tier == gkepss::kBurstGear && !d.lmhLimited);
        t += gov.pollIntervalMs(false, false);
    }
    assert(recoveredG5);
}

void testPostBurstDecayUnmeasuredAndMidBandFrames() {
    auto runAfterBurst = [](uint32_t frameCostUs) -> unsigned {
        gkepss::Governor gov{};
        uint64_t t = 1000;
        // 500 permille CPU burst lifts governor to Burst (G5).
        for (int i = 0; i < 5; ++i) {
            auto d = gov.step({t, 430, 0, 0, 500, false, false});
            assert(d.tier == gkepss::kBurstGear);
            t += 20;
        }
        // Switch to 50 permille busy, 2 frames / 20 ms, gap 8,333 us, no new input, for 10 s.
        unsigned tier = gov.currentTier;
        for (int i = 0; i < 500; ++i) {
            gkepss::Sample s{t, 430, 0, 2, 50, false, false};
            s.lastFrameCostUs = frameCostUs;
            s.lastGapUs = 8333u;
            tier = gov.step(s).tier;
            t += 20;
        }
        return tier;
    };

    // 1. Unmeasured frames (cost==0, legacy swaps): MUST decay boundedly to G1, never pin G5!
    assert(runAfterBurst(0u) == gkepss::kLightGear);

    // 2. Intermediate-band frames (4,000 us < 5,800 us 120 Hz target): MUST release Burst G5
    //    down to sustainable Foreground G4 instead of pinning G5 indefinitely!
    assert(runAfterBurst(4000u) == gkepss::kForegroundGear);

    // 3. Calm frames (1,000 us < 3,480 us): decays all the way down to G1.
    assert(runAfterBurst(1000u) == gkepss::kLightGear);

    // 4. Alternating measured + swap-only (cost==0) stream must NOT mutually block
    //    measured step-down and unmeasured decay (neither at 40,000 us 60 Hz gaps
    //    nor at 8,333 us 120 Hz gaps).
    auto runAlternatingAfterBurst = [](uint32_t measuredCostUs, uint32_t gapUs, unsigned &g5Polls) -> unsigned {
        gkepss::Governor gov{};
        uint64_t t = 1000;
        g5Polls = 0;
        // Single 500 permille sample enters G5.
        auto d = gov.step({t, 430, 0, 0, 500, false, false});
        assert(d.tier == gkepss::kBurstGear);
        t += 20;
        unsigned tier = gov.currentTier;
        static constexpr uint32_t kTierBigKHz[gkepss::kGearCount] = {
            900000u, 1286400u, 1550000u, 1747200u, 2400000u, 2688000u
        };
        uint32_t reqBig = kTierBigKHz[gkepss::kBurstGear];
        for (int i = 0; i < 500; ++i) {
            const bool measured = (i & 1) == 0;
            gkepss::Sample s{t, 430, 0, measured ? 2u : 1u, 50, false, false};
            s.lastFrameCostUs = measured ? measuredCostUs : 0u;
            s.lastFlushUs = measured ? (measuredCostUs / 2u) : 0u;
            s.lastGapUs = gapUs;
            s.requestedBigKHz = reqBig;
            s.observedBigKHz = reqBig;
            d = gov.step(s);
            tier = d.tier;
            if (tier == gkepss::kBurstGear) ++g5Polls;
            reqBig = kTierBigKHz[tier];
            t += 20;
        }
        return tier;
    };

    unsigned g5Polls = 0;
    // Calm measured (1,000 us) alternating with swap-only at 40,000 us gap -> reaches G1 quickly.
    assert(runAlternatingAfterBurst(1000u, 40000u, g5Polls) == gkepss::kLightGear);
    assert(g5Polls < 20u);

    // Calm measured (1,000 us) alternating with swap-only at 8,333 us gap -> reaches G1 quickly.
    assert(runAlternatingAfterBurst(1000u, 8333u, g5Polls) == gkepss::kLightGear);
    assert(g5Polls < 20u);

    // Mid-band measured (4,000 us at 8,333 us 120 Hz gap) alternating with swap-only -> releases G5 to G4.
    assert(runAlternatingAfterBurst(4000u, 8333u, g5Polls) == gkepss::kForegroundGear);
    assert(g5Polls < 30u);

    // Alternating stream where a real deadline miss interrupts calm progress MUST clear the streak.
    {
        gkepss::Governor gov{};
        uint64_t t = 1000;
        auto d = gov.step({t, 430, 0, 0, 500, false, false});
        assert(d.tier == gkepss::kBurstGear);
        t += 20;
        // 3 calm measured frames interleaved with swap-only ticks (not yet 4 -> still G5).
        for (int i = 0; i < 6; ++i) {
            const bool measured = (i & 1) == 0;
            gkepss::Sample s{t, 430, 0, measured ? 2u : 1u, 50, false, false};
            s.lastFrameCostUs = measured ? 1000u : 0u;
            s.lastGapUs = 8333u;
            d = gov.step(s);
            assert(d.tier == gkepss::kBurstGear);
            t += 20;
        }
        // A real deadline miss resets calmFrames; the next calm frame must NOT immediately drop from G5.
        gkepss::Sample miss{t, 430, 0, 2u, 50, false, false};
        miss.lastFrameCostUs = 6000u;
        miss.lastGapUs = 8333u;
        d = gov.step(miss);
        assert(d.tier == gkepss::kBurstGear);
        t += 20;
        gkepss::Sample calm1{t, 430, 0, 2u, 50, false, false};
        calm1.lastFrameCostUs = 1000u;
        calm1.lastGapUs = 8333u;
        d = gov.step(calm1);
        assert(d.tier == gkepss::kBurstGear);
    }

    // 5. G4-only CPU busy band (190..279 permille) must release G5 -> G4 once frames
    //    are sub-target, while >= 280 permille (kBurstEnterPermille) holds G5 — on both
    //    homogeneous measured and alternating measured + swap-only streams.
    auto runBusyBoundaryAfterBurst = [](uint32_t busyPermille, bool alternating, unsigned &g5Polls) -> unsigned {
        gkepss::Governor gov{};
        uint64_t t = 1000;
        g5Polls = 0;
        auto d = gov.step({t, 430, 0, 0, 500, false, false});
        assert(d.tier == gkepss::kBurstGear);
        t += 20;
        unsigned tier = gov.currentTier;
        static constexpr uint32_t kTierBigKHz[gkepss::kGearCount] = {
            900000u, 1286400u, 1550000u, 1747200u, 2400000u, 2688000u
        };
        uint32_t reqBig = kTierBigKHz[gkepss::kBurstGear];
        for (int i = 0; i < 500; ++i) {
            const bool measured = !alternating || ((i & 1) == 0);
            gkepss::Sample s{t, 430, 0, measured ? 2u : 1u, busyPermille, false, false};
            s.lastFrameCostUs = measured ? 1000u : 0u;
            s.lastFlushUs = measured ? 500u : 0u;
            s.lastGapUs = 8333u;
            s.requestedBigKHz = reqBig;
            s.observedBigKHz = reqBig;
            d = gov.step(s);
            tier = d.tier;
            if (tier == gkepss::kBurstGear) ++g5Polls;
            reqBig = kTierBigKHz[tier];
            t += 20;
        }
        return tier;
    };

    static constexpr uint32_t kG4Busies[] = {190u, 210u, 279u};
    for (uint32_t busy : kG4Busies) {
        unsigned polls = 0;
        assert(runBusyBoundaryAfterBurst(busy, false, polls) == gkepss::kForegroundGear);
        assert(polls == gkepss::kBurstReleaseFrames - 1u); // releases on 4th measured poll (3 G5 polls)
        assert(runBusyBoundaryAfterBurst(busy, true, polls) == gkepss::kForegroundGear);
        assert(polls == (gkepss::kBurstReleaseFrames - 1u) * 2u); // 6 G5 polls with alternating swap-only
    }
    {
        unsigned polls = 0;
        assert(runBusyBoundaryAfterBurst(280u, false, polls) == gkepss::kBurstGear);
        assert(polls == 500u);
        assert(runBusyBoundaryAfterBurst(280u, true, polls) == gkepss::kBurstGear);
        assert(polls == 500u);
    }
}

void testPanelOffStandbyMediaAndStaticPin() {
    gkepss::Governor gov{};
    auto d = gov.step({1000, 400, 1, 5, 100, false, false});
    assert(d.tier == gkepss::kForegroundGear);

    // Panel blanked -> Gear 0 immediately; early wake stays armed for unblank.
    d = gov.step({1100, 400, 2, 0, 100, true, false});
    assert(d.tier == gkepss::kQuietGear && gov.allowEarlyWake(false, true));

    // Steady background daemons oscillating 180..290 permille while blanked
    // must stay at Gear 0 with ZERO switches (no 0 <-> 3 chatter).
    for (uint64_t t = 1200; t < 2200; t += 100) {
        const uint32_t busy = ((t / 100) & 1u) ? 290u : 180u;
        d = gov.step({t, 400, 2, 0, busy, true, false});
        assert(d.tier == gkepss::kQuietGear);
    }

    // Heavy compute (>=300 permille) while blanked -> capped at Gear 3 (never Gear 4/5)
    // and holds across 170..290 permille & minimum dwell without chattering.
    d = gov.step({2200, 400, 2, 0, 350, true, false});
    assert(d.tier == gkepss::kNormalGear && gov.allowEarlyWake(false, true));
    d = gov.step({2400, 400, 2, 0, 100, true, false}); // inside 600 ms hold
    assert(d.tier == gkepss::kNormalGear);
    d = gov.step({2900, 400, 2, 0, 170, true, false}); // past hold, still >= exit 160
    assert(d.tier == gkepss::kNormalGear);
    d = gov.step({3000, 400, 2, 0, 150, true, false}); // < 160 past hold -> drops cleanly to Gear 0
    assert(d.tier == gkepss::kQuietGear);

    // Unblank without input -> wakes immediately to Gear 4.
    d = gov.step({3100, 400, 2, 0, 40, false, false});
    assert(d.tier == gkepss::kForegroundGear);

    // Media pre-warm pulse lifts quiet CPU straight to Gear 4.
    for (uint64_t t = 5200; t <= 5700; t += 60)
        (void)gov.step({t, 400, 2, 0, 40, false, false});
    assert(gov.currentTier == gkepss::kQuietGear);
    gkepss::Sample media{5800, 400, 2, 0, 40, false, false};
    media.mediaBoost = true;
    d = gov.step(media);
    assert(d.tier == gkepss::kForegroundGear);

    // Static pin (gkfq=2) stays at Gear 4 when cool, respects thermal cap when hot.
    gkepss::Governor pin{};
    d = pin.step({1000, 400, 0, 0, 0, true, true});
    assert(d.tier == gkepss::kForegroundGear && !pin.allowEarlyWake(true, true));
    d = pin.step({1100, 730, 0, 0, 0, false, true});
    assert(d.tier == gkepss::kLightGear && d.hot);
}

void testClusterBusySamplerAndDecoupledDvfs() {
    // 1. ClusterBusySampler separates E (cpu0..3) and P (cpu4..7) accurately, even in 7-core mode.
    gkepss::ClusterBusySampler cs{};
    uint64_t b0[8] = {0}, i0[8] = {0};
    auto r = cs.update(b0, i0, 0xfdu, 1000); // cpu1 offline (7-core)
    assert(!r.valid && !r.fresh);

    // 1x P-core (cpu4) 100% busy (480k Mach ticks = 20ms), all other cores idle.
    uint64_t b1[8] = {0, 0, 0, 0, 480000, 0, 0, 0};
    uint64_t i1[8] = {480000, 0, 480000, 480000, 0, 480000, 480000, 480000};
    r = cs.update(b1, i1, 0xfdu, 1020);
    assert(r.valid && r.fresh && r.eAvgPermille == 0 && r.eMaxCorePermille == 0);
    assert(r.pMaxCorePermille == 1000 && r.pAvgPermille == 250);

    // 2. Single P-core 100% busy + idle E-cluster lifts P to G4 -> G5 while E stays <= G1!
    gkepss::Governor gov{};
    // Let boot hold settle to G0/G0.
    for (uint64_t t = 1000; t <= 6000; t += 100) {
        gkepss::Sample idle{};
        idle.nowMs = t; idle.tempDeciC = 400; idle.splitClusters = true; idle.splitFresh = true;
        gov.step(idle);
    }
    gkepss::Sample pSingle{};
    pSingle.nowMs = 6100; pSingle.tempDeciC = 400; pSingle.splitClusters = true; pSingle.splitFresh = true;
    pSingle.busyPermille = 125; pSingle.eAvgPermille = 20; pSingle.eMaxCorePermille = 40;
    pSingle.pAvgPermille = 250; pSingle.pMaxCorePermille = 1000;
    auto d = gov.step(pSingle);
    assert(d.pTier == gkepss::kForegroundGear && d.eTier == gkepss::kQuietGear && d.lTier == gkepss::kForegroundGear);
    // A sub-window/cached poll (splitFresh == false) MUST NOT advance pHighStreak to G5!
    gkepss::Sample pCached = pSingle;
    pCached.nowMs = 6105; pCached.splitFresh = false;
    d = gov.step(pCached);
    assert(d.pTier == gkepss::kForegroundGear && d.eTier == gkepss::kQuietGear);
    // Second fresh hot sample now enters G5 cleanly.
    pSingle.nowMs = 6120;
    d = gov.step(pSingle);
    assert(d.pTier == gkepss::kBurstGear && d.eTier == gkepss::kQuietGear && d.lTier == gkepss::kBurstGear);

    // Decay back to G0/G0 on idle, including 1 E-core ~54% SPI touch polling floor (eAvg=140, eMax=540).
    for (uint64_t t = 6200; t <= 12000; t += 100) {
        gkepss::Sample idle{};
        idle.nowMs = t; idle.tempDeciC = 400; idle.splitClusters = true; idle.splitFresh = true;
        idle.busyPermille = 75; idle.eAvgPermille = 140; idle.eMaxCorePermille = 540;
        idle.pAvgPermille = 10; idle.pMaxCorePermille = 25;
        d = gov.step(idle);
    }
    assert(d.eTier == gkepss::kQuietGear && d.pTier == gkepss::kQuietGear && d.lTier == gkepss::kQuietGear);

    // 3. 3x E-core background saturation (taskpolicy -b) lifts E to G4 while idle P stays at G0!
    gkepss::Sample eBg{};
    eBg.nowMs = 12100; eBg.tempDeciC = 400; eBg.splitClusters = true; eBg.splitFresh = true;
    eBg.busyPermille = 375; eBg.eAvgPermille = 750; eBg.eMaxCorePermille = 1000;
    eBg.pAvgPermille = 15; eBg.pMaxCorePermille = 40;
    d = gov.step(eBg);
    assert(d.eTier == gkepss::kForegroundGear && d.pTier == gkepss::kQuietGear && d.lTier == gkepss::kForegroundGear);
    // Even while E is at G4, allowEarlyWake stays TRUE because P is idle (< G4)!
    assert(gov.allowEarlyWake(false, false));

    // Touch input during E-core background load immediately boosts P to G4!
    eBg.nowMs = 12120; eBg.inputSeq = 1;
    d = gov.step(eBg);
    assert(d.pTier == gkepss::kForegroundGear && d.eTier == gkepss::kForegroundGear);

    // 4. Standby with E-core background work wakes ONLY E to G3, keeping P at G0.
    gkepss::Sample offE{};
    offE.nowMs = 13000; offE.tempDeciC = 400; offE.panelOff = true; offE.splitClusters = true; offE.splitFresh = true;
    offE.eAvgPermille = 400; offE.eMaxCorePermille = 800; offE.pAvgPermille = 10; offE.pMaxCorePermille = 20;
    d = gov.step(offE);
    assert(d.eTier == gkepss::kNormalGear && d.pTier == gkepss::kQuietGear && d.lTier == gkepss::kNormalGear);
}

void testClusterStaleExpiryAndRollbackRejoin() {
    // 1. Exact KawaiiHachimi PR #72 repro:
    //    Settled governor at 40 C, validMask=0xff, 20 ms polling.
    //    Seed counters -> one CPU4 busy sample (480,000 ticks, others idle) -> hold P
    //    counters unchanged while E idle advances for 500 polls.
    //    P MUST NOT jump G4 -> G5 on stale samples, MUST expire into fallback cleanly
    //    within bounded polls/ms, and MUST decay back to G0 well before poll 500!
    gkepss::Governor gov{};
    gkepss::ClusterBusySampler sampler{};
    uint64_t t = 1000;
    for (; t <= 6000; t += 20) {
        gkepss::Sample settle{};
        settle.nowMs = t; settle.tempDeciC = 400;
        gov.step(settle);
    }
    assert(gov.currentTier == gkepss::kQuietGear);

    uint64_t busy[8] = {0}, idle[8] = {0};
    auto s0 = sampler.update(busy, idle, 0xffu, t);
    assert(!s0.valid && !s0.fresh);

    // One CPU4 busy sample (480,000 ticks), all other CPUs idle (480,000 ticks).
    t += 20;
    busy[4] += 480000ULL;
    for (unsigned c = 0; c < 8; ++c) {
        if (c != 4) idle[c] += 480000ULL;
    }
    auto sHot = sampler.update(busy, idle, 0xffu, t);
    assert(sHot.valid && sHot.fresh && sHot.pMaxCorePermille == 1000u && sHot.pAvgPermille == 250u);
    gkepss::Sample stepHot{};
    stepHot.nowMs = t; stepHot.tempDeciC = 400;
    stepHot.splitClusters = sHot.valid; stepHot.splitFresh = sHot.fresh;
    stepHot.busyPermille = sHot.totalAvgPermille;
    stepHot.eAvgPermille = sHot.eAvgPermille; stepHot.eMaxCorePermille = sHot.eMaxCorePermille;
    stepHot.pAvgPermille = sHot.pAvgPermille; stepHot.pMaxCorePermille = sHot.pMaxCorePermille;
    auto dec = gov.step(stepHot);
    assert(dec.pTier == gkepss::kForegroundGear);

    // Hold P counters completely unchanged while E idle advances for 500 polls (20 ms each).
    unsigned expiredAtPoll = 0;
    for (unsigned poll = 1; poll <= 500u; ++poll) {
        t += 20;
        for (unsigned c = 0; c < 4; ++c) idle[c] += 480000ULL;
        auto cs = sampler.update(busy, idle, 0xffu, t);
        assert(!cs.fresh);
        if (!cs.valid && expiredAtPoll == 0) expiredAtPoll = poll;
        if (expiredAtPoll != 0) assert(!cs.valid);
        gkepss::Sample step{};
        step.nowMs = t; step.tempDeciC = 400;
        step.splitClusters = cs.valid; step.splitFresh = cs.fresh;
        step.busyPermille = cs.valid ? cs.totalAvgPermille : 0u; // idle fallback load
        step.eAvgPermille = cs.eAvgPermille; step.eMaxCorePermille = cs.eMaxCorePermille;
        step.pAvgPermille = cs.pAvgPermille; step.pMaxCorePermille = cs.pMaxCorePermille;
        dec = gov.step(step);
        // MUST NEVER enter G5 on stale P counters!
        assert(dec.pTier < gkepss::kBurstGear);
    }
    assert(expiredAtPoll > 0u && expiredAtPoll <= gkepss::kClusterMaxStalePolls);
    assert(dec.pTier == gkepss::kQuietGear && dec.eTier == gkepss::kQuietGear);

    // 2. Time-based expiry: a single stale poll >= kClusterStaleExpireMs after last fresh expires immediately.
    {
        gkepss::ClusterBusySampler ts{};
        uint64_t b[8] = {0}, i[8] = {0};
        (void)ts.update(b, i, 0xffu, 1000);
        for (unsigned c = 0; c < 8; ++c) i[c] += 480000ULL;
        auto ok = ts.update(b, i, 0xffu, 1020);
        assert(ok.valid && ok.fresh);
        // 300 ms later with no P delta -> expires immediately even on 1st stale poll.
        for (unsigned c = 0; c < 4; ++c) i[c] += 480000ULL;
        auto exp = ts.update(b, i, 0xffu, 1320);
        assert(!exp.valid && !exp.fresh);
    }

    // 3. Counter rollback rebases immediately so the next valid delta measures accurately.
    {
        gkepss::ClusterBusySampler rb{};
        uint64_t b[8] = {10000000ULL, 10000000ULL, 10000000ULL, 10000000ULL,
                         10000000ULL, 10000000ULL, 10000000ULL, 10000000ULL};
        uint64_t i[8] = {10000000ULL, 10000000ULL, 10000000ULL, 10000000ULL,
                         10000000ULL, 10000000ULL, 10000000ULL, 10000000ULL};
        (void)rb.update(b, i, 0xffu, 1000);
        for (unsigned c = 0; c < 8; ++c) i[c] += 480000ULL;
        auto ok = rb.update(b, i, 0xffu, 1020);
        assert(ok.valid && ok.fresh && ok.pMaxCorePermille == 0u);
        // Roll back ALL P-core counters to 0 (e.g. counter reset): must rebase without false 100% busy.
        for (unsigned c = 4; c < 8; ++c) { b[c] = 0; i[c] = 0; }
        for (unsigned c = 0; c < 4; ++c) i[c] += 480000ULL;
        auto r1 = rb.update(b, i, 0xffu, 1040);
        assert(!r1.fresh);
        // Next poll after rebase advances cleanly from 0 -> 480,000 idle -> fresh sample!
        for (unsigned c = 0; c < 8; ++c) i[c] += 480000ULL;
        auto r2 = rb.update(b, i, 0xffu, 1060);
        assert(r2.valid && r2.fresh && r2.pMaxCorePermille == 0u);
    }

    // 4. Offline -> rejoin rebases cleanly without subtracting stale pre-offline counters.
    {
        gkepss::ClusterBusySampler rj{};
        uint64_t b[8] = {0}, i[8] = {0};
        (void)rj.update(b, i, 0xffu, 1000);
        b[4] = 480000ULL;
        for (unsigned c = 0; c < 8; ++c) if (c != 4) i[c] += 480000ULL;
        auto ok = rj.update(b, i, 0xffu, 1020);
        assert(ok.valid && ok.fresh && ok.pMaxCorePermille == 1000u);
        // Entire P cluster drops offline (validMask = 0x0f) -> immediate fallback.
        for (unsigned c = 0; c < 4; ++c) i[c] += 480000ULL;
        auto off = rj.update(b, i, 0x0fu, 1040);
        assert(!off.valid && !off.fresh);
        // P cluster rejoins with huge pre-accumulated busy counter -> must rebase on join poll,
        // NOT compute delta against pre-offline baseline!
        b[4] = 999999999ULL;
        for (unsigned c = 0; c < 4; ++c) i[c] += 480000ULL;
        auto join = rj.update(b, i, 0xffu, 1060);
        assert(!join.valid && !join.fresh);
        // Subsequent idle poll on all cores -> fresh 0% P load (proving clean rebase).
        for (unsigned c = 0; c < 8; ++c) i[c] += 480000ULL;
        auto after = rj.update(b, i, 0xffu, 1080);
        assert(after.valid && after.fresh && after.pMaxCorePermille == 0u);
    }
}

void testThermalAndLmhPClusterThrottleSignal() {
    gkepss::Governor gov{};
    auto mkSample = [](uint64_t t, uint32_t temp, uint32_t reqP, uint32_t obsP, uint32_t obsE,
                       bool panelOff = false) {
        gkepss::Sample s{};
        s.nowMs = t;
        s.tempDeciC = temp;
        s.requestedBigKHz = reqP;
        s.observedBigKHz = obsP;
        s.observedLittleKHz = obsE;
        s.panelOff = panelOff;
        s.splitClusters = true;
        s.splitFresh = true;
        s.eAvgPermille = 500;
        s.pMaxCorePermille = 50;
        return s;
    };

    // 1. Split DVFS normal case: E busy at 1.67 GHz, P idle at 0.90 GHz (no LMh gap), cool 45 C.
    //    MUST NOT false-trigger pClusterThrottled!
    auto d = gov.step(mkSample(1000, 450, 900000, 900000, 1670400));
    assert(!d.lmhLimited && !d.pClusterThrottled);

    // 2. Mild LMh clamp where P is STILL faster than E (req 2.8 GHz, obs P 2.4 GHz > obs E 1.45 GHz):
    //    lmhLimited is true, but pClusterThrottled stays false so Stir-the-Pot still shares P cores.
    d = gov.step(mkSample(1020, 520, 2800000, 2400000, 1450000));
    assert(d.lmhLimited && !d.pClusterThrottled);

    // 3. Severe LMh inversion: req P 2.4 GHz actively clamped to 1.29 GHz < obs E 1.67 GHz -> throttled!
    d = gov.step(mkSample(1040, 560, 2400000, 1286400, 1670400));
    assert(d.lmhLimited && d.pClusterThrottled);
    // Holds through cooldown while P remains <= E:
    d = gov.step(mkSample(1500, 560, 1670400, 1550000, 1670400));
    assert(d.pClusterThrottled);
    // Clears immediately once P visibly recovers above E + kLmhGapKHz:
    d = gov.step(mkSample(1520, 560, 2400000, 2112000, 1670400));
    assert(!d.pClusterThrottled);

    // 4. Severe joint thermal cap (>= 73.0 C -> kLightGear): asserts pClusterThrottled,
    //    holds with 2.5 C hysteresis at 71.0 C, clears at <= 70.5 C (kThermCap1Exit).
    d = gov.step(mkSample(2000, 730, 1286400, 1286400, 1113600));
    assert(d.thermalCap == gkepss::kLightGear && d.pClusterThrottled);
    d = gov.step(mkSample(2020, 710, 1286400, 1286400, 1113600));
    assert(d.thermalCap == gkepss::kLightGear && d.pClusterThrottled);
    d = gov.step(mkSample(2040, 705, 1550000, 1550000, 1450000));
    assert(d.thermalCap == gkepss::kBalancedGear && !d.pClusterThrottled);

    // 5. Panel-off and sensorBad always clear pClusterThrottled so scheduler is never stuck paused.
    d = gov.step(mkSample(3000, 740, 1286400, 1286400, 1113600, false));
    assert(d.pClusterThrottled);
    d = gov.step(mkSample(3020, 740, 1286400, 1286400, 1113600, true));
    assert(!d.pClusterThrottled);
    d = gov.step(mkSample(3040, 0, 1286400, 1286400, 1113600, false));
    assert(d.sensorBad && !d.pClusterThrottled);
}

void testSingleBoostLutProbeAndFastInteractiveRamp() {
    // 1. Read-only Table::sample() single-core boost LUT probe: records core_count==1 rows
    //    strictly above max multi-core rate while keeping level[slot]==0 so PerfLadder stays multi-core only.
    {
        struct FakeBus {
            uint32_t regs[0x4000 / 4]{};
            uint32_t read(unsigned off) const { return regs[off / 4u]; }
        } bus{};
        auto loadDomain = [&](unsigned idx, const uint32_t *rows, unsigned n, bool perCore) {
            const unsigned base = idx * 0x1000u;
            bus.regs[(base + 0x00u) / 4u] = 1u;
            bus.regs[(base + 0xb0u) / 4u] = perCore ? 1u : 0u;
            for (unsigned i = 0; i < n; ++i) bus.regs[(base + 0x100u + 4u * i) / 4u] = rows[i];
            bus.regs[(base + 0x100u + 4u * n) / 4u] = rows[n - 1]; // terminator
        };
        const uint32_t l3Rows[] = {
            (1u << 30) | 66u, (1u << 30) | 78u, (1u << 30) | 88u
        };
        const uint32_t littleRows[] = {
            (1u << 30) | (4u << 16) | 43u, (1u << 30) | (4u << 16) | 58u,
            (1u << 30) | (4u << 16) | 76u, (1u << 30) | (4u << 16) | 87u,
            (1u << 30) | (4u << 16) | 110u, (1u << 30) | (4u << 16) | 125u
        };
        const uint32_t bigRows[] = {
            (1u << 30) | (4u << 16) | 50u, (1u << 30) | (4u << 16) | 67u,
            (1u << 30) | (4u << 16) | 81u, (1u << 30) | (4u << 16) | 91u,
            (1u << 30) | (4u << 16) | 125u, (1u << 30) | (4u << 16) | 140u,
            (1u << 30) | (1u << 16) | 156u // 2995200 kHz single-core boost at slot 6
        };
        loadDomain(0, l3Rows, 3, false);
        loadDomain(1, littleRows, 6, true);
        loadDomain(2, bigRows, 7, true);

        gkepss::Table l3{}, little{}, big{};
        assert(l3.sample(bus, 0));
        assert(little.sample(bus, 1));
        assert(big.sample(bus, 2));
        assert(!l3.hasSingleBoost && l3.singleBoostKHz == 0u);
        assert(!little.hasSingleBoost && little.singleBoostKHz == 0u);
        assert(big.hasSingleBoost && big.singleBoostSlot == 6u && big.singleBoostKHz == 2995200u);
        assert(big.level[6] == 0u);
        gkepss::PerfLadder ladder{};
        assert(ladder.build(little, big, l3));
        assert(ladder.gear[gkepss::kBurstGear].pSlot == 5u);
        assert(ladder.gear[gkepss::kBurstGear].pKHz == 2688000u);

        // If a core_count==1 row sits below a higher multi-core row, ignore it as single-core boost.
        const uint32_t weirdRows[] = {
            (1u << 30) | (4u << 16) | 50u,
            (1u << 30) | (1u << 16) | 100u,
            (1u << 30) | (4u << 16) | 140u
        };
        loadDomain(2, weirdRows, 3, true);
        gkepss::Table weird{};
        assert(weird.sample(bus, 2));
        assert(!weird.hasSingleBoost && weird.singleBoostKHz == 0u && weird.level[1] == 0u);
    }

    auto settleSplit = [](gkepss::Governor &gov) {
        for (uint64_t t = 1000; t <= 6000; t += 100) {
            gkepss::Sample idle{};
            idle.nowMs = t; idle.tempDeciC = 400;
            idle.splitClusters = true; idle.splitFresh = true;
            gov.step(idle);
        }
        assert(gov.currentPTier == gkepss::kQuietGear && gov.currentETier == gkepss::kQuietGear);
    };

    // 2. Cross-core migration anti-dilution: UI thread moves across cpu4 (520) and cpu5 (460)
    //    -> pMax=520 (<620, <880) but pAvg=245 (>=240, ~0.98 core total) during drag/frame.
    //    Fast ramp (default) hits G5 on the 1st fresh tick; gk-epss-fast=0 stays at <= G4!
    {
        gkepss::Governor fastGov{};
        gkepss::Governor legacyGov{};
        legacyGov.fastInteractiveRamp = false;
        settleSplit(fastGov);
        settleSplit(legacyGov);

        gkepss::Sample migrated{};
        migrated.nowMs = 6100; migrated.tempDeciC = 420;
        migrated.inputSeq = 1; // drag input starts
        migrated.splitClusters = true; migrated.splitFresh = true;
        migrated.pMaxCorePermille = 520; migrated.pAvgPermille = 245;
        auto df = fastGov.step(migrated);
        auto dl = legacyGov.step(migrated);
        assert(df.pTier == gkepss::kBurstGear);
        assert(dl.pTier == gkepss::kForegroundGear);

        // Input hold duration: fast holds 320 ms (still in interactive hold at +200 ms),
        // whereas legacy 150 ms hold has already expired at +200 ms.
        gkepss::Sample at200{};
        at200.nowMs = 6300; at200.tempDeciC = 420; at200.inputSeq = 1;
        at200.splitClusters = true; at200.splitFresh = true;
        at200.pMaxCorePermille = 620; at200.pAvgPermille = 155;
        assert(fastGov.step(at200).pTier == gkepss::kBurstGear);
        assert(legacyGov.step(at200).pTier < gkepss::kBurstGear);
    }

    // 3. Programmatic 22 FPS resize (44 ms frame gap, no HID input): mid-layout poll has
    //    frameDelta == 0 while still within kQuietFrameIdleMs (100 ms) of last frame ->
    //    single-core 620 permille hits G5 on tick 1!
    {
        gkepss::Governor gov{};
        settleSplit(gov);

        gkepss::Sample f1{};
        f1.nowMs = 6100; f1.tempDeciC = 420; f1.frameDelta = 1;
        f1.splitClusters = true; f1.splitFresh = true;
        f1.pMaxCorePermille = 200; f1.pAvgPermille = 50;
        (void)gov.step(f1);

        // 20 ms later: between two 44 ms frames (frameDelta == 0), app layout thread at 620 permille.
        gkepss::Sample midLayout{};
        midLayout.nowMs = 6120; midLayout.tempDeciC = 420; midLayout.frameDelta = 0;
        midLayout.splitClusters = true; midLayout.splitFresh = true;
        midLayout.pMaxCorePermille = 620; midLayout.pAvgPermille = 155;
        assert(gov.step(midLayout).pTier == gkepss::kBurstGear);
    }

    // 4. Non-interactive background single-core compute (700 permille, no input, no frames)
    //    MUST NOT leak boostUntilMs into interactive fast-ramp across subsequent ticks!
    {
        gkepss::Governor gov{};
        settleSplit(gov);
        for (uint64_t t = 6100; t <= 6300; t += 20) {
            gkepss::Sample bg{};
            bg.nowMs = t; bg.tempDeciC = 420;
            bg.splitClusters = true; bg.splitFresh = true;
            bg.pMaxCorePermille = 700; bg.pAvgPermille = 175;
            auto d = gov.step(bg);
            assert(d.pTier == gkepss::kForegroundGear);
            assert(d.eTier == gkepss::kQuietGear);
        }
    }

    // 5. Over-budget frame (lastFrameCostUs >= overUs) from Gear 0 jumps straight to G5
    //    when fastInteractiveRamp=true, vs G4 when fastInteractiveRamp=false.
    {
        gkepss::Governor fastGov{}, legacyGov{};
        legacyGov.fastInteractiveRamp = false;
        settleSplit(fastGov);
        settleSplit(legacyGov);

        gkepss::Sample over{};
        over.nowMs = 6100; over.tempDeciC = 420; over.frameDelta = 1;
        over.lastFrameCostUs = 7500u; over.lastGapUs = 8333u;
        over.splitClusters = true; over.splitFresh = true;
        assert(fastGov.step(over).pTier == gkepss::kBurstGear);
        assert(legacyGov.step(over).pTier == gkepss::kForegroundGear);
    }

    // 6. Safety invariants: thermal cap (61 C -> G4), GPU yield (G3), and LMh (G4)
    //    strictly override fastInteractiveRamp!
    {
        gkepss::Governor gov{};
        settleSplit(gov);
        gkepss::Sample hot{};
        hot.nowMs = 6100; hot.tempDeciC = 610; hot.inputSeq = 1;
        hot.splitClusters = true; hot.splitFresh = true;
        hot.pMaxCorePermille = 800; hot.pAvgPermille = 300;
        assert(gov.step(hot).pTier == gkepss::kForegroundGear);

        gkepss::Sample yld{};
        yld.nowMs = 6120; yld.tempDeciC = 550; yld.gpuTempDeciC = 580; yld.gpuLevel = 5;
        yld.lastFlushUs = 1000; yld.inputSeq = 2;
        yld.splitClusters = true; yld.splitFresh = true;
        yld.pMaxCorePermille = 800; yld.pAvgPermille = 300;
        assert(gov.step(yld).pTier == gkepss::kNormalGear);

        gkepss::Sample lmh{};
        lmh.nowMs = 6140; lmh.tempDeciC = 450; lmh.gpuTempDeciC = 450; lmh.gpuLevel = 1;
        lmh.requestedBigKHz = 2688000u; lmh.observedBigKHz = 2400000u; lmh.inputSeq = 3;
        lmh.splitClusters = true; lmh.splitFresh = true;
        lmh.pMaxCorePermille = 800; lmh.pAvgPermille = 300;
        assert(gov.step(lmh).pTier == gkepss::kForegroundGear);
    }
}

} // namespace

int main() {
    testPerfLadderAndSingleCoreBoostFilter();
    testCpuSampler();
    testBootAndSmoothQuietDecay();
    testInputPreBoostAnd120HzFrameDeadline();
    testProgressiveJointThermalAndGpuYield();
    testLmhSustainedClampBackoffAndRelease();
    testPostBurstDecayUnmeasuredAndMidBandFrames();
    testPanelOffStandbyMediaAndStaticPin();
    testClusterBusySamplerAndDecoupledDvfs();
    testClusterStaleExpiryAndRollbackRejoin();
    testThermalAndLmhPClusterThrottleSignal();
    testSingleBoostLutProbeAndFastInteractiveRamp();
    puts("PASS gaokun_epss_host (6-gear LUT, 120Hz deadline, joint thermal, GPU yield, LMh backoff/release, unmeasured/mid-band decay, standby, staticPin, split E/P DVFS, stale expiry, rollback/rejoin, thermal STP backoff, LUT single-boost probe & interactive fast ramp)");
    return 0;
}
