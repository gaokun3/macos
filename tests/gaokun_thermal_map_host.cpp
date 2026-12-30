// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for GaokunThermalMap.h (46-ch TSENS decode & zone
// aggregation, 'mTPL' hysteresis/dwell state machine, IOPM warning policy,
// and AppleSMCSensorDispatcher 60B/88B wire ABI).
#include "GaokunThermalMap.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace gaokun::thermal;

static uint32_t makeTsensRaw(int deciC, bool valid = true) {
    const uint32_t code12 = static_cast<uint32_t>(deciC) & 0xfffu;
    return (valid ? kTsensValidBit : 0u) | code12;
}

int main() {
    // 1. TSENS v2 12-bit two's complement decoding & validity checks.
    {
        int16_t out = 0;
        assert(decodeTsensStatus(makeTsensRaw(425), out) && out == 425);
        assert(decodeTsensStatus(makeTsensRaw(0), out) && out == 0);
        // Negative temperature: -5.5 C == -55 == 0xFC9 in 12-bit two's complement
        assert((makeTsensRaw(-55) & 0xfffu) == 0xfc9u);
        assert(decodeTsensStatus(makeTsensRaw(-55), out) && out == -55);
        assert(decodeTsensStatus(makeTsensRaw(-400), out) && out == -400);
        assert(decodeTsensStatus(makeTsensRaw(1350), out) && out == 1350);

        // Invalid bit, bus abort, and out-of-range rejected.
        assert(!decodeTsensStatus(makeTsensRaw(450, false), out));
        assert(!decodeTsensStatus(UINT32_MAX, out));
        assert(!decodeTsensStatus(makeTsensRaw(-401), out));
        assert(!decodeTsensStatus(makeTsensRaw(1351), out));
    }

    // 2. Full 46-channel TSENS aggregation across tsens0..3 + skin slot.
    {
        TsensRaw46 r{};
        // tsens0: aoss0=350, E0..3=400..430, P0..3=500..530, cpuss0=480, nsp0=460/470
        r.t0[0] = 350; r.m0 |= (1u << 0);
        for (unsigned i = 1; i <= 4; ++i) { r.t0[i] = int16_t(390 + 10 * i); r.m0 |= (1u << i); }
        for (unsigned i = 5; i <= 8; ++i) { r.t0[i] = int16_t(450 + 10 * i); r.m0 |= (1u << i); }
        r.t0[9] = 480; r.m0 |= (1u << 9);
        r.t0[10] = 460; r.t0[11] = 470; r.m0 |= (1u << 10) | (1u << 11);

        // tsens1: hotter B-probe on cpu2 (455) and cpu7 (585), cpuss1=510, nsp=495, pcie0(14)=440, ddrss0(15)=415
        r.t1[3] = 455; r.m1 |= (1u << 3);
        r.t1[8] = 585; r.m1 |= (1u << 8);
        r.t1[9] = 510; r.m1 |= (1u << 9);
        r.t1[10] = 495; r.m1 |= (1u << 10);
        r.t1[14] = 440; r.m1 |= (1u << 14);
        r.t1[15] = 415; r.m1 |= (1u << 15);

        // tsens2: gpuss0..3=520..550, pcie1(5)=430, ddrss1(6)=425, audio(7)=370, video(8)=465, nsp(9)=505
        for (unsigned i = 1; i <= 4; ++i) { r.t2[i] = int16_t(510 + 10 * i); r.m2 |= (1u << i); }
        r.t2[5] = 430; r.t2[6] = 425; r.t2[7] = 370; r.t2[8] = 465; r.t2[9] = 505;
        r.m2 |= (1u << 5) | (1u << 6) | (1u << 7) | (1u << 8) | (1u << 9);

        // tsens3: gpuss4..7=560..590
        for (unsigned i = 1; i <= 4; ++i) { r.t3[i] = int16_t(550 + 10 * i); r.m3 |= (1u << i); }

        const ThermalZones z = aggregateZones(r, 345, true);
        assert(z.cpu10Mask == 0x3ffu);
        assert(z.cpu10[0] == 350);
        assert(z.cpu10[1] == 400 && z.cpu10[2] == 410 && z.cpu10[3] == 455 && z.cpu10[4] == 430);
        assert(z.cpu10[5] == 500 && z.cpu10[6] == 510 && z.cpu10[7] == 520 && z.cpu10[8] == 585);
        assert(z.cpu10[9] == 510);

        assert(z.gpuMask == 0xffu);
        assert(z.gpuPeak == 590);
        assert(z.gpuAvg == 555); // avg(520,530,540,550,560,570,580,590) == 555

        assert(z.extMask == 0xffu);
        assert(z.ext[kExtCpuss] == 510);
        assert(z.ext[kExtNsp]   == 505);
        assert(z.ext[kExtDram]  == 425);
        assert(z.ext[kExtNvme]  == 440);
        assert(z.ext[kExtWifi]  == 430);
        assert(z.ext[kExtAudio] == 370);
        assert(z.ext[kExtVideo] == 465);
        assert(z.ext[kExtSkin]  == 345);
        assert(z.socValid && z.socMax == 590);

        // Out-of-range open-NTC skin value rejected cleanly.
        const ThermalZones zBadSkin = aggregateZones(r, 2500, true);
        assert((zBadSkin.extMask & (1u << kExtSkin)) == 0u);
        assert(zBadSkin.ext[kExtSkin] == kInvalidDeciC);
    }

    // 3. 'mTPL' hysteresis & dwell state machine: escalation (3 s), hysteresis hold, de-escalation (5 s).
    {
        PressureGovernor g{};
        // No valid sensors -> stays Nominal (never false-trap).
        assert(g.step({kInvalidDeciC, false, kInvalidDeciC, false, kInvalidDeciC, false, 1000}) == kLevelNominal);

        // Cool -> Nominal.
        assert(g.step({550, true, 360, true, 310, true, 2000}) == kLevelNominal);

        // Transient 2.5 s spike at 78 C -> does NOT escalate.
        assert(g.step({780, true, 360, true, 310, true, 3000}) == kLevelNominal);
        assert(g.step({780, true, 360, true, 310, true, 5500}) == kLevelNominal);
        // Sustained 3.0 s -> escalates to Moderate (1).
        assert(g.step({780, true, 360, true, 310, true, 6000}) == kLevelModerate);
        assert(g.changes == 1u && g.highest == kLevelModerate);

        // Drops into hysteresis band (72.0 C, between 70.0 release and 75.0 enter) -> holds Moderate forever!
        assert(g.step({720, true, 360, true, 310, true, 7000}) == kLevelModerate);
        assert(g.step({720, true, 360, true, 310, true, 20000}) == kLevelModerate);

        // Skin OR-gate escalates to Heavy (2) after 3 s even while SoC is cool (65 C).
        assert(g.step({650, true, 545, true, 310, true, 21000}) == kLevelModerate);
        assert(g.step({650, true, 545, true, 310, true, 23999}) == kLevelModerate);
        assert(g.step({650, true, 545, true, 310, true, 24000}) == kLevelHeavy);

        // Cool SoC (60 C) but skin still above 50.5 C release (51.5 C) -> holds Heavy (AND-gate de-escalation).
        assert(g.step({600, true, 515, true, 310, true, 30000}) == kLevelHeavy);
        assert(g.step({600, true, 515, true, 310, true, 40000}) == kLevelHeavy);

        // Both SoC (<=70 C) and Skin (<=45 C) cool -> needs 5 s dwell to drop to Nominal.
        assert(g.step({600, true, 440, true, 310, true, 41000}) == kLevelHeavy);
        assert(g.step({600, true, 440, true, 310, true, 45999}) == kLevelHeavy);
        assert(g.step({600, true, 440, true, 310, true, 46000}) == kLevelNominal);

        // Battery critical >= 52.0 C sustained 3 s escalates to Sleeping (4).
        assert(g.step({500, true, 380, true, 525, true, 50000}) == kLevelNominal);
        assert(g.step({500, true, 380, true, 525, true, 53000}) == kLevelSleeping);
        assert(g.highest == kLevelSleeping);
    }

    // 3b. Per-threshold dwell isolation regressions (PR #92 review):
    {
        // (a) Holding 76.0 C (level 1) at t=0,1,2s followed by a SINGLE 105.0 C spike at t=3s
        //     must escalate only to level 1 (genuinely sustained 3 s >= 75 C) and NEVER jump
        //     straight to level 4 / OverTemp!
        PressureGovernor g{};
        IopmThermalNotifier iopm{};
        assert(g.step({760, true, 350, true, 300, true,    0}) == kLevelNominal);
        assert(g.step({760, true, 350, true, 300, true, 1000}) == kLevelNominal);
        assert(g.step({760, true, 350, true, 300, true, 2000}) == kLevelNominal);
        const uint32_t lvlAtSpike = g.step({1050, true, 350, true, 300, true, 3000});
        assert(lvlAtSpike == kLevelModerate);
        auto dSpike = iopm.step(lvlAtSpike, 3000);
        assert(!dSpike.sendOverTemp && dSpike.warningValue == 0u);

        // If 105.0 C drops back to 76.0 C at t=4s, L2..L4 timers reset cleanly.
        assert(g.step({760, true, 350, true, 300, true, 4000}) == kLevelModerate);
        assert(g.step({1050, true, 350, true, 300, true, 6500}) == kLevelModerate);

        // Sustained 105.0 C for 3 full seconds (6500 -> 9500) DOES reach Sleeping (4) + OverTemp.
        assert(g.step({1050, true, 350, true, 300, true, 9499}) == kLevelModerate);
        const uint32_t lvlSustained = g.step({1050, true, 350, true, 300, true, 9500});
        assert(lvlSustained == kLevelSleeping);
        auto dOver = iopm.step(lvlSustained, 9500);
        assert(dOver.notifyWarning && dOver.warningValue == 110u && dOver.sendOverTemp);

        // (b) Oscillating 105 C <-> 98 C every 1 s must NOT starve Trapping (3), while still
        //     preventing spurious Sleeping (4)!
        PressureGovernor gOsc{};
        assert(gOsc.step({1050, true, 350, true, 300, true,    0}) == kLevelNominal);
        assert(gOsc.step({ 980, true, 350, true, 300, true, 1000}) == kLevelNominal);
        assert(gOsc.step({1050, true, 350, true, 300, true, 2000}) == kLevelNominal);
        assert(gOsc.step({ 980, true, 350, true, 300, true, 3000}) == kLevelTrapping);
        assert(gOsc.step({1050, true, 350, true, 300, true, 4000}) == kLevelTrapping);

        // (c) Symmetric de-escalation guard: holding 85 C (floor=2) from level 3 for 4 s followed
        //     by a single 60 C cool glitch at t=5s drops only to level 2, NOT straight to Nominal!
        assert(gOsc.step({850, true, 350, true, 300, true, 10000}) == kLevelTrapping);
        assert(gOsc.step({850, true, 350, true, 300, true, 14000}) == kLevelTrapping);
        assert(gOsc.step({600, true, 350, true, 300, true, 15000}) == kLevelHeavy);
        // Sustained 60 C for 5 full seconds from t=15s -> t=20s then drops to Nominal.
        assert(gOsc.step({600, true, 350, true, 300, true, 19999}) == kLevelHeavy);
        assert(gOsc.step({600, true, 350, true, 300, true, 20000}) == kLevelNominal);
    }

    // 4. IOPMrootDomain ThermalTrap.app silence rule & 10 s clear-hold debounce.
    {
        assert(iopmWarningForLevel(kLevelNominal)  == 0u);
        assert(iopmWarningForLevel(kLevelModerate) == 0u);
        assert(iopmWarningForLevel(kLevelHeavy)    == 0u);
        assert(iopmWarningForLevel(kLevelTrapping) == 100u);
        assert(iopmWarningForLevel(kLevelSleeping) == 110u);

        IopmThermalNotifier n{};
        // Initial Nominal notifies 0 once, then Moderate & Heavy emit ZERO IOPM updates.
        auto d0 = n.step(kLevelNominal, 1000);
        assert(d0.notifyWarning && d0.warningValue == 0u && !d0.sendOverTemp);
        auto d1 = n.step(kLevelModerate, 2000);
        assert(!d1.notifyWarning && !d1.sendOverTemp);
        auto d2 = n.step(kLevelHeavy, 3000);
        assert(!d2.notifyWarning && !d2.sendOverTemp);

        // Trapping raises 100 immediately without OverTemp.
        auto d3 = n.step(kLevelTrapping, 4000);
        assert(d3.notifyWarning && d3.warningValue == 100u && !d3.sendOverTemp);

        // Sleeping raises 110 + single OverTemp edge pulse.
        auto d4a = n.step(kLevelSleeping, 5000);
        assert(d4a.notifyWarning && d4a.warningValue == 110u && d4a.sendOverTemp);
        auto d4b = n.step(kLevelSleeping, 6000);
        assert(!d4b.notifyWarning && !d4b.sendOverTemp);

        // Dropping back to Heavy holds 110 for 10 s clear-hold before clearing to 0.
        auto d5 = n.step(kLevelHeavy, 10000);
        assert(!d5.notifyWarning && !d5.sendOverTemp);
        auto d6 = n.step(kLevelHeavy, 19999);
        assert(!d6.notifyWarning);
        auto d7 = n.step(kLevelHeavy, 20000);
        assert(d7.notifyWarning && d7.warningValue == 0u);
    }

    // 5. AppleSMCSensorDispatcher 60-byte wire frames.
    {
        uint32_t keys[kDispatcherSlots]{};
        uint32_t vals[kDispatcherSlots]{};
        fillDispatcherKeys(keys);
        assert(keys[0] == 0x6d54504cu);
        for (uint32_t i = 1; i < kDispatcherSlots; ++i) assert(keys[i] == 0u);

        fillDispatcherValues(vals, kLevelHeavy);
        assert(vals[0] == kLevelHeavy);
        for (uint32_t i = 1; i < kDispatcherSlots; ++i) assert(vals[i] == 0u);

        // Out-of-range level clamps safely to Nominal.
        fillDispatcherValues(vals, 99u);
        assert(vals[0] == kLevelNominal);

        // Selector 3 write frame validation (88 B, 0..5 pairs).
        uint8_t wr[kDispatcherWriteBytes]{};
        wr[0] = 0u;
        assert(validateDispatcherWrite(wr, sizeof(wr)));
        wr[0] = 5u;
        assert(validateDispatcherWrite(wr, sizeof(wr)));
        wr[0] = 6u;
        assert(!validateDispatcherWrite(wr, sizeof(wr)));
        wr[0] = 1u;
        assert(!validateDispatcherWrite(wr, sizeof(wr) - 1u));
        assert(!validateDispatcherWrite(nullptr, sizeof(wr)));
    }

    puts("PASS gaokun_thermal_map_host");
    return 0;
}
