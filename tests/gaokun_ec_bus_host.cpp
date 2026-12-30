// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan unit tests for GaokunEcBus.h (2.2 ms bus spacing pacer,
// battery identity sanitization, centi-Celsius / health helpers, and 20-ch NTC).
#include "GaokunEcBus.h"
#include "GaokunBatteryEstimate.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gaokun_ec;

static void testBusPacer() {
    BusPacer pacer{};
    uint64_t nowUs = 10000ULL;
    uint32_t sleeps = 0U;
    uint32_t delays = 0U;
    uint64_t lastDelayUs = 0ULL;
    uint64_t prevEndUs = 0ULL;

    auto clockFn = [&]() { return nowUs; };
    auto sleepFn = [&](unsigned ms) {
        ++sleeps;
        nowUs += uint64_t(ms) * 1000ULL;
    };
    auto delayFn = [&](unsigned us) {
        ++delays;
        lastDelayUs = us;
        nowUs += us;
    };

    // 1. First transaction needs no pre-wait, sleeps 3 ms post-transfer.
    int rc = pacer.execute(clockFn, sleepFn, delayFn, [&]() {
        nowUs += 400ULL; // simulated I2C wire time
        return 0;
    });
    assert(rc == 0);
    assert(pacer.txCount == 1U && pacer.txErrors == 0U);
    assert(pacer.paceWaits == 0U && pacer.paceTopups == 0U);
    assert(sleeps == 1U && delays == 0U);
    prevEndUs = pacer.lastXferEndUs;

    // 2. Immediate back-to-back call after 3 ms post-transfer sleep: zero extra pre-wait!
    rc = pacer.execute(clockFn, sleepFn, delayFn, [&]() {
        assert(nowUs >= prevEndUs + kBusMinSpacingUs);
        nowUs += 300ULL;
        return -110;
    });
    assert(rc == -110);
    assert(pacer.txCount == 2U && pacer.txErrors == 1U);
    assert(pacer.paceWaits == 0U && pacer.paceTopups == 0U);

    // 3. Early IOSleep wakeup (only 1200 us instead of 3000 us): post-topup fills remaining 1000 us.
    auto shortSleepFn = [&](unsigned) {
        ++sleeps;
        nowUs += 1200ULL;
    };
    uint64_t xferEndUs = 0ULL;
    rc = pacer.execute(clockFn, shortSleepFn, delayFn, [&]() {
        nowUs += 200ULL;
        xferEndUs = nowUs;
        return 0;
    });
    assert(rc == 0);
    assert(pacer.paceTopups == 1U);
    assert(lastDelayUs == 1000ULL);
    assert(nowUs - xferEndUs == kBusMinSpacingUs);

    // 4. Clock rollback / premature re-entry forces pre-wait >= 2200 us.
    assert(pacer.preWaitUs(pacer.lastXferEndUs - 500ULL) == kBusMinSpacingUs);
    assert(pacer.preWaitUs(pacer.lastXferEndUs + 700ULL) == 1500ULL);
    assert(pacer.preWaitUs(pacer.lastXferEndUs + kBusMinSpacingUs) == 0ULL);

    // Force a sub-ms pre-wait via delayUs.
    pacer.lastXferEndUs = nowUs - 1600ULL;
    rc = pacer.execute(clockFn, sleepFn, delayFn, [&]() {
        assert(nowUs >= pacer.lastXferEndUs + kBusMinSpacingUs);
        return 0;
    });
    assert(rc == 0 && pacer.paceWaits == 1U && pacer.maxDeficitUs == 600ULL);

    // Force a >= 1 ms pre-wait that wakes early and needs a delayUs top-up.
    pacer.lastXferEndUs = nowUs - 200ULL; // deficit = 2000 us
    rc = pacer.execute(clockFn, shortSleepFn, delayFn, [&]() {
        assert(nowUs >= pacer.lastXferEndUs + kBusMinSpacingUs);
        return 0;
    });
    assert(rc == 0 && pacer.paceWaits == 2U && pacer.maxDeficitUs == 2000ULL);

    // 5. Zero-advance sleepMs (afterSleep == afterXfer, or t1 == t0 on pre-wait) must NEVER
    //    bypass the 2.2 ms EC quiet window: unconditionally runs delayUs top-up and latches hasLast.
    BusPacer zeroAdvPacer{};
    uint64_t zClock = 50000ULL;
    unsigned zSleeps = 0U, zDelays = 0U;
    uint64_t zLastDelay = 0ULL;
    rc = zeroAdvPacer.execute(
        [&]() { return zClock; },
        [&](unsigned) { ++zSleeps; /* intentionally does not advance zClock */ },
        [&](unsigned us) { ++zDelays; zLastDelay = us; zClock += us; },
        []() { return 0; });
    assert(rc == 0 && zSleeps == 1U && zDelays == 1U && zLastDelay == kBusMinSpacingUs);
    assert(zeroAdvPacer.hasLast && zeroAdvPacer.lastXferEndUs == 50000ULL && zeroAdvPacer.paceTopups == 1U);

    // Zero-advance sleepMs on a >= 1 ms pre-wait also forces delayUs top-up.
    zeroAdvPacer.lastXferEndUs = zClock - 200ULL; // deficit = 2000 us
    rc = zeroAdvPacer.execute(
        [&]() { return zClock; },
        [&](unsigned) { ++zSleeps; /* does not advance */ },
        [&](unsigned us) { ++zDelays; zLastDelay = us; zClock += us; },
        []() { return 0; });
    assert(rc == 0 && zeroAdvPacer.paceWaits == 1U && zeroAdvPacer.paceTopups == 3U);
    assert(zDelays == 3U && zLastDelay == kBusMinSpacingUs);
}

static void testIdentityAndUnits() {
    char out[16] = {};

    // Normal vendor with NUL + trailing spaces.
    const uint8_t vendorRaw[15] = {' ', 'S', 'U', 'N', 'W', 'O', 'D', 'A', ' ', ' ', 0, 0, 0, 0, 0};
    assert(sanitizeEcAscii(vendorRaw, sizeof(vendorRaw), out, sizeof(out)) == 7U);
    assert(strcmp(out, "SUNWODA") == 0);

    // Model string filling all 15 bytes with no NUL.
    const uint8_t modelRaw[15] = {'H','B','3','0','A','8','P','9','E','C','W','-','2','2','A'};
    assert(sanitizeEcAscii(modelRaw, sizeof(modelRaw), out, sizeof(out)) == 15U);
    assert(strcmp(out, "HB30A8P9ECW-22A") == 0);

    // 0xFF-terminated EEPROM padding.
    const uint8_t ffRaw[15] = {'D','Y','N','A', 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
    assert(sanitizeEcAscii(ffRaw, sizeof(ffRaw), out, sizeof(out)) == 4U);
    assert(strcmp(out, "DYNA") == 0);

    // Corrupt non-printable bytes rejected.
    const uint8_t badRaw[15] = {'S','U', 0x01, 'N', 0};
    assert(sanitizeEcAscii(badRaw, sizeof(badRaw), out, sizeof(out)) == 0U && out[0] == '\0');

    // All-zero / all-space / all-0xFF rejected.
    const uint8_t zeroRaw[15] = {};
    const uint8_t spaceRaw[15] = {' ',' ',' ', 0};
    assert(sanitizeEcAscii(zeroRaw, sizeof(zeroRaw), out, sizeof(out)) == 0U);
    assert(sanitizeEcAscii(spaceRaw, sizeof(spaceRaw), out, sizeof(out)) == 0U);

    // Serial formatting.
    char serial[5] = {};
    assert(!formatSerialHex(0x0000U, serial) && serial[0] == '\0');
    assert(!formatSerialHex(0xFFFFU, serial) && serial[0] == '\0');
    assert(formatSerialHex(0x0042U, serial) && strcmp(serial, "0042") == 0);
    assert(formatSerialHex(0x1A2BU, serial) && strcmp(serial, "1A2B") == 0);

    // Temperature conversion: 0.1 K -> deciC -> non-negative centi-Celsius (never wraps uint32_t).
    assert(validTemp(3031U));
    assert(deciC(3031U) == 300);
    assert(tempCentiC(3031U) == 3000U);
    assert(tempCentiC(3000U) == 2690U);
    assert(tempCentiC(2731U) == 0U);
    assert(validTemp(2700U) && deciC(2700U) == -31 && tempCentiC(2700U) == 0U);
    assert(validTemp(2331U) && deciC(2331U) == -400 && tempCentiC(2331U) == 0U);
    assert(tempCentiC(0U) == 0U);

    // Battery health percentage.
    assert(maxCapacityPercent(0U, 5430U) == 0U);
    assert(maxCapacityPercent(5000U, 0U) == 0U);
    assert(maxCapacityPercent(5000U, 5430U) == 92U);
    assert(maxCapacityPercent(5600U, 5430U) == 100U);
    assert(maxCapacityPercent(10U, 5430U) == 1U);

    // 2S per-cell voltage validation (EC 0x5A/0x5C vs pack 0x92).
    assert(validCellVoltages2S(4233U, 4230U, 8463U));  // Batch 32 discharge exact sum
    assert(validCellVoltages2S(4315U, 4315U, 8630U));  // Batch 32 AC charge exact sum
    assert(validCellVoltages2S(2500U, 2500U, 5000U));  // lower boundary
    assert(validCellVoltages2S(4600U, 4600U, 9200U));  // upper boundary
    assert(validCellVoltages2S(4200U, 4200U, 8600U));  // +200 mV tolerance edge
    assert(validCellVoltages2S(4200U, 4200U, 8200U));  // -200 mV tolerance edge
    assert(!validCellVoltages2S(4200U, 4200U, 8601U)); // +201 mV skew rejected
    assert(!validCellVoltages2S(4200U, 4200U, 8199U)); // -201 mV skew rejected
    assert(!validCellVoltages2S(2499U, 4200U, 6699U)); // below cell min rejected
    assert(!validCellVoltages2S(4200U, 4601U, 8801U)); // above cell max rejected
    assert(!validCellVoltages2S(0U, 0U, 8463U));       // unpopulated zeros rejected
    assert(!validCellVoltages2S(0xFFFFU, 0xFFFFU, 8463U));
    assert(!validCellVoltages2S(4200U, 4200U, 0U));    // invalid pack voltage rejected
}

static void testNtcRoundRobin() {
    NtcRoundRobin rr{};
    assert(rr.snap.validMask == 0U);
    assert(rr.snap.maxDeciC == kInvalidTempDeciC);
    assert(rr.snap.medianDeciC == kInvalidTempDeciC);

    // Verify 20-channel unsigned LE16 decoding and open/unpopulated NTC filtering (0x0000, 0xFFFF, >120.0 C).
    assert(decodeNtcLe16(0x5EU, 0x01U) == 350);                // 35.0 C
    assert(decodeNtcLe16(0x00U, 0x00U) == kInvalidTempDeciC);  // 0x0000 uninitialized rejected
    assert(decodeNtcLe16(0xFFU, 0xFFU) == kInvalidTempDeciC);  // 0xFFFF open NTC rejected (never -0.1 C)
    assert(decodeNtcLe16(0x9CU, 0xFFU) == kInvalidTempDeciC);  // 0xFF9C rejected
    assert(decodeNtcLe16(0xB1U, 0x04U) == kInvalidTempDeciC);  // 1201 (120.1 C) rejected
    assert(decodeNtcLe16(0xB0U, 0x04U) == 1200);               // 120.0 C upper bound
    assert(validNtcDeciC(1));
    assert(validNtcDeciC(1200));
    assert(!validNtcDeciC(0));
    assert(!validNtcDeciC(-1));
    assert(!validNtcDeciC(1201));
    assert(!validNtcDeciC(kInvalidTempDeciC));

    // 5 batches of 4 channels sweep all 20 unique sensor IDs.
    std::vector<uint8_t> seenIds;
    for (int batch = 0; batch < 5; ++batch) {
        const bool any = rr.pollBatch([&](uint8_t id, int16_t &outDeciC) -> bool {
            seenIds.push_back(id);
            if (id == 0x08U) { outDeciC = 2500; return true; }  // out-of-range open NTC
            if (id == 0x15U) { return false; }                   // I2C read failure
            outDeciC = static_cast<int16_t>(250 + id * 5);       // deterministic valid temp
            return true;
        });
        assert(any);
    }
    assert(seenIds.size() == kNtcChannelCount);
    for (size_t i = 0; i < kNtcChannelCount; ++i) {
        assert(seenIds[i] == kNtcSensorIds[i]);
    }
    // Channel 2 (0x08) and channel 6 (0x15) must be invalid; the other 18 must be valid.
    const uint32_t expectedMask = ((1U << kNtcChannelCount) - 1U) & ~(1U << 2U) & ~(1U << 6U);
    assert(rr.snap.validMask == expectedMask);
    assert(rr.snap.deciC[2] == kInvalidTempDeciC);
    assert(rr.snap.deciC[6] == kInvalidTempDeciC);
    // Max ID is 0x2A (42) -> 250 + 42 * 5 = 460 (46.0 C).
    assert(rr.snap.maxDeciC == 460);
    // Valid IDs sorted: {5,7,14,15,18,30,31,32,33,34,35,36,37,38,39,40,41,42} (18 values).
    // Middle pair (indices 8, 9): IDs 33 and 34 -> (415 + 420) / 2 = 417.
    assert(rr.snap.medianDeciC == 417);

    // Fault reset clears mask and all channels cleanly.
    rr.reset();
    assert(rr.snap.validMask == 0U && rr.cursor == 0U);
    assert(rr.snap.maxDeciC == kInvalidTempDeciC && rr.snap.medianDeciC == kInvalidTempDeciC);
    for (size_t i = 0; i < kNtcChannelCount; ++i) {
        assert(rr.snap.deciC[i] == kInvalidTempDeciC);
        assert(rr.snap.sampleMs[i] == 0ULL);
    }

    // Per-channel acquisition timestamp expiry (PR #92 follow-up):
    // (a) Healthy 4-of-20 cadence (5 s/batch -> 25 s full sweep, starting at t=0 ms!) stays 100% valid.
    NtcRoundRobin timed{};
    for (uint64_t batch = 0; batch < 5ULL; ++batch) {
        const uint64_t ts = batch * 5000ULL; // 0, 5s, 10s, 15s, 20s
        assert(timed.pollBatch([&](uint8_t id, int16_t &out) -> bool {
            out = static_cast<int16_t>(300 + int(batch) * 100); // batch0=300..batch4=700
            (void)id;
            return true;
        }, ts));
    }
    int16_t outCh[kNtcChannelCount]{}, outMax = 0, outMed = 0;
    // At t=45000 ms, batch0 (ts=0) has age 45000 <= 45000 -> all 20 channels still fresh!
    assert(timed.snap.readFresh(45000ULL, outCh, &outMax, &outMed) == ((1U << kNtcChannelCount) - 1U));
    assert(outMax == 700 && outMed == 500);

    // (b) At t=45001 ms, batch0 (ts=0, ch 0..3 @ 300) expires; batches 1..4 (ch 4..19 @ 400..700) stay fresh!
    const uint32_t mPart = timed.snap.readFresh(45001ULL, outCh, &outMax, &outMed);
    assert(mPart == (((1U << kNtcChannelCount) - 1U) & ~0x0FU));
    assert(outCh[0] == kInvalidTempDeciC && outCh[3] == kInvalidTempDeciC && outCh[4] == 400);
    // Remaining 16 values: four each of {400, 500, 600, 700} -> middle pair (idx 7, 8) = (500, 600) -> 550.
    assert(outMax == 700 && outMed == 550);

    // (c) At t=65001 ms (>45 s after batch4 @ 20s), ALL channels expired -> mask=0 & kInvalidTempDeciC!
    assert(timed.snap.readFresh(65001ULL, outCh, &outMax, &outMed) == 0U);
    assert(outMax == kInvalidTempDeciC && outMed == kInvalidTempDeciC);
    for (size_t i = 0; i < kNtcChannelCount; ++i) assert(outCh[i] == kInvalidTempDeciC);
}

static void testBatteryTelemetryFreshness() {
    static_assert(kBatteryTelemetryMaxAgeMs == 30000ULL, "EC battery TTL must be 30 s");
    static_assert(kNtcMaxAgeMs == 45000ULL, "EC NTC TTL must remain 45 s");

    // Invalid snapshots are never fresh regardless of timestamps.
    assert(!isBatteryTelemetryFresh(false, 0ULL, 0ULL));
    assert(!isBatteryTelemetryFresh(false, 10000ULL, 10000ULL));
    assert(!isBatteryTelemetryFresh(false, 10000ULL, 40000ULL));
    assert(!isBatteryTelemetryFresh(false, 10000ULL, 70000ULL));

    // Early boot t=0 ms is fresh through exact 30 s boundary, expired at 30001 ms.
    assert(isBatteryTelemetryFresh(true, 0ULL, 0ULL));
    assert(isBatteryTelemetryFresh(true, 0ULL, 30000ULL));
    assert(!isBatteryTelemetryFresh(true, 0ULL, 30001ULL));

    // Normal monotonic publish: fresh at age == 0 and age == 30000 ms, expired at 30001 ms & 60000 ms.
    assert(isBatteryTelemetryFresh(true, 10000ULL, 10000ULL));
    assert(isBatteryTelemetryFresh(true, 10000ULL, 40000ULL));
    assert(!isBatteryTelemetryFresh(true, 10000ULL, 40001ULL));
    assert(!isBatteryTelemetryFresh(true, 10000ULL, 70000ULL));

    // Benign reader-before-writer skew (nowMs < updatedMs) matches NtcSnapshot::isChannelFresh
    // with zero unsigned underflow.
    assert(isBatteryTelemetryFresh(true, 10000ULL, 9999ULL));

    // High uptime (1e11 ms) boundary without overflow.
    constexpr uint64_t kHigh = 100000000000ULL;
    assert(isBatteryTelemetryFresh(true, kHigh, kHigh + kBatteryTelemetryMaxAgeMs));
    assert(!isBatteryTelemetryFresh(true, kHigh, kHigh + kBatteryTelemetryMaxAgeMs + 1ULL));

    // Custom maxAgeMs override.
    assert(isBatteryTelemetryFresh(true, 5000ULL, 5000ULL, 0ULL));
    assert(!isBatteryTelemetryFresh(true, 5000ULL, 5001ULL, 0ULL));
}

int main() {
    testBusPacer();
    testIdentityAndUnits();
    testBatteryTelemetryFreshness();
    testNtcRoundRobin();
    puts("PASS gaokun_ec_bus_host");
    return 0;
}
