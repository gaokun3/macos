// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for GaokunSlpiAlsModel.h and SlpiSnapshot HID suffix formatting.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "GaokunSlpiAlsModel.h"

using namespace gaokun::slpi_als;

static void testThermalMonitorSafety() {
    assert(isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, kAlsLocationId,
                                kAlsTransport, kAlsManufacturer, kAlsProduct));
    assert(!isPrintableAscii4cc(kAlsLocationId));
    assert(kAlsLocationId < kHidSensorsLocFirst || kAlsLocationId > kHidSensorsLocLast);

    // Reject wrong usage page / usage (never allow Power/Current/Temp collisions).
    assert(!isThermalMonitorSafe(0xff08u, 1u, kAlsLocationId, kAlsTransport, kAlsManufacturer, kAlsProduct));
    assert(!isThermalMonitorSafe(0xff08u, 2u, kAlsLocationId, kAlsTransport, kAlsManufacturer, kAlsProduct));
    assert(!isThermalMonitorSafe(0xff00u, 5u, kAlsLocationId, kAlsTransport, kAlsManufacturer, kAlsProduct));

    // Reject 0, 'Te3z', printable 4CC, and GaokunHidSensors LocationID range.
    assert(!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, 0u, kAlsTransport, kAlsManufacturer, kAlsProduct));
    assert(!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, 0x5465337au, kAlsTransport, kAlsManufacturer, kAlsProduct));
    assert(!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, 0x414c5330u /* 'ALS0' */, kAlsTransport, kAlsManufacturer, kAlsProduct));
    for (uint32_t loc = kHidSensorsLocFirst; loc <= kHidSensorsLocLast; ++loc) {
        assert(!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, loc, kAlsTransport, kAlsManufacturer, kAlsProduct));
    }

    // Reject thermalmonitord product patterns and empty identity strings.
    assert(!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, kAlsLocationId, kAlsTransport, kAlsManufacturer, "Max: ALS"));
    assert(!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, kAlsLocationId, kAlsTransport, kAlsManufacturer, "gas gauge battery"));
    assert(!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, kAlsLocationId, "", kAlsManufacturer, kAlsProduct));
    assert(!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, kAlsLocationId, kAlsTransport, "", kAlsProduct));
    assert(!isThermalMonitorSafe(kUsagePageAppleVendor, kUsageAmbientLight, kAlsLocationId, kAlsTransport, kAlsManufacturer, ""));
}

static void testMilliLuxAndRawConversion() {
    uint32_t lux = 999u;
    // Negative invalid
    assert(!milliLuxToLux(-1, lux));
    assert(!milliLuxToLux(INT32_MIN, lux));

    // 0 mlux (pitch dark) is VALID -> 0 lux
    assert(milliLuxToLux(0, lux) && lux == 0u);
    assert(milliLuxToLux(499, lux) && lux == 0u);
    assert(milliLuxToLux(500, lux) && lux == 1u);
    // Live Batch 48v2 physical TCS3701 sample: 68700 mlux -> 69 lux, raw 2953306 -> 2953
    assert(milliLuxToLux(68700, lux) && lux == 69u);
    assert(milliRawToChannel(2953306) == 2953u);
    assert(milliRawToChannel(2953500) == 2954u);
    assert(milliRawToChannel(0) == 0u);
    assert(milliRawToChannel(-1) == 0u);

    // Upper clamp at 100,000 lux
    assert(milliLuxToLux(100000000, lux) && lux == 100000u);
    assert(milliLuxToLux(INT32_MAX, lux) && lux == 100000u);
}

static void testFreshnessAndZeroFabrication() {
    AlsSample s{};
    // Empty sample invalid
    assert(!evaluateSample(s, 1000ULL).valid);

    s.seq = 1u;
    s.milliLux = 68700;
    s.rawClearMilli = 2953306;
    s.accuracy = 3;
    s.sampleMs = 5000ULL;
    s.sampleAbs = 123456789ULL;
    s.fault = false;

    // Exact timestamp & exact 10 s boundary -> fresh
    AlsReading r = evaluateSample(s, 5000ULL);
    assert(r.valid && r.lux == 69u && r.ch0 == 2953u && r.tsAbs == 123456789ULL);
    r = evaluateSample(s, 5000ULL + kStaleTtlMs);
    assert(r.valid && r.lux == 69u);

    // 1 ms past 10 s TTL -> invalid (zero fabrication!)
    assert(!evaluateSample(s, 5000ULL + kStaleTtlMs + 1ULL).valid);

    // Clock skew (nowMs < sampleMs) -> invalid
    assert(!evaluateSample(s, 4999ULL).valid);

    // Explicit SLPI fault -> immediately invalid even at exact sampleMs
    s.fault = true;
    assert(!evaluateSample(s, 5000ULL).valid);
    s.fault = false;

    // Pitch dark (0 mlux, 0 raw) -> valid 0 lux
    s.milliLux = 0;
    s.rawClearMilli = 0;
    r = evaluateSample(s, 5000ULL);
    assert(r.valid && r.lux == 0u && r.ch0 == 0u);

    // Negative milliLux -> invalid
    s.milliLux = -1;
    assert(!evaluateSample(s, 5000ULL).valid);
}

static void testReportIntervalAndDispatchTracker() {
    // 0 = paused; tiny clamps to 50 ms; huge / >32-bit clamps to 5 s (NEVER wraps to 0!)
    assert(clampReportIntervalUs(0ULL) == 0u);
    assert(reportIntervalToTimerMs(0u) == 0u);
    assert(clampReportIntervalUs(1ULL) == kMinReportIntervalUs);
    assert(clampReportIntervalUs(49999ULL) == kMinReportIntervalUs);
    assert(clampReportIntervalUs(50000ULL) == 50000u);
    assert(clampReportIntervalUs(197380ULL) == 197380u);
    assert(clampReportIntervalUs(500000ULL) == 500000u);
    assert(clampReportIntervalUs(5000001ULL) == kMaxReportIntervalUs);
    assert(clampReportIntervalUs(0x100000000ULL) == kMaxReportIntervalUs);
    assert(clampReportIntervalUs(UINT64_MAX) == kMaxReportIntervalUs);

    assert(reportIntervalToTimerMs(50000u) == 50u);
    assert(reportIntervalToTimerMs(197380u) == 197u);
    assert(reportIntervalToTimerMs(500000u) == 500u);
    assert(reportIntervalToTimerMs(5000000u) == 5000u);

    assert(!shouldRearmOnIntervalChange(500000u, 500000u));
    assert(shouldRearmOnIntervalChange(500000u, 0u));
    assert(shouldRearmOnIntervalChange(0u, 250000u));
    assert(shouldRearmOnIntervalChange(500000u, 200000u));

    // Dispatch cadence: seq change, heartbeat, and force
    DispatchTracker tr{};
    assert(!shouldDispatchOnTick(tr, 0u, 250u, true));
    assert(shouldDispatchOnTick(tr, 1u, 50u, true));
    assert(tr.lastSeq == 1u && tr.quietMs == 0u);

    // Same seq below heartbeat -> skip
    assert(!shouldDispatchOnTick(tr, 1u, 250u, false));
    assert(tr.quietMs == 250u);
    assert(!shouldDispatchOnTick(tr, 1u, 250u, false));
    assert(tr.quietMs == 500u);
    assert(!shouldDispatchOnTick(tr, 1u, 250u, false));
    assert(tr.quietMs == 750u);
    // Hitting 1000 ms heartbeat -> dispatch & reset quietMs
    assert(shouldDispatchOnTick(tr, 1u, 250u, false));
    assert(tr.quietMs == 0u);

    // New seq -> immediate dispatch
    assert(shouldDispatchOnTick(tr, 2u, 250u, false));
    assert(tr.lastSeq == 2u && tr.quietMs == 0u);

    // Force flag -> immediate dispatch even on same seq
    assert(shouldDispatchOnTick(tr, 2u, 10u, true));
    assert(tr.quietMs == 0u);
}

int main() {
    testThermalMonitorSafety();
    testMilliLuxAndRawConversion();
    testFreshnessAndZeroFabrication();
    testReportIntervalAndDispatchTracker();
    puts("PASS gaokun_slpi_als_host");
    return 0;
}
