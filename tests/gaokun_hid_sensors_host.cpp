// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for GaokunHidSensorsModel.h (SC8280XP native IOHIDEventService bus).
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <set>
#include <string>

#include "GaokunHidSensorsModel.h"

namespace {
using namespace gaokun::hid_sensors;

void testSensorTableSafetyAndUniqueness() {
    assert(kSensorCount == 14u);
    unsigned tempCount = 0u;
    unsigned voltCount = 0u;
    std::set<uint32_t> locIds;
    std::set<std::string> products;

    for (unsigned i = 0u; i < kSensorCount; ++i) {
        const auto &s = kSensors[i];
        assert(s.id == static_cast<SensorId>(i));
        assert(isThermalMonitorSafe(s));
        assert(locIds.insert(s.locationId).second);
        assert(products.insert(s.product).second);
        // Never register 0xFF08/1 (Power) or 0xFF08/2 (Current)
        assert(!(s.usagePage == kUsagePagePower && s.usage == 1u));
        assert(!(s.usagePage == kUsagePagePower && s.usage == 2u));
        if (s.usagePage == kUsagePageAppleVendor && s.usage == kUsageTemperature) {
            assert(s.eventType == kEventTypeTemperature);
            ++tempCount;
        } else {
            assert(s.usagePage == kUsagePagePower && s.usage == kUsageVoltage);
            assert(s.eventType == kEventTypePower);
            ++voltCount;
        }
    }
    assert(tempCount == kTemperatureSensorCount);
    assert(voltCount == kVoltageSensorCount);

    // Negative safety tests for isThermalMonitorSafe()
    SensorSpec bad = kSensors[0];
    bad.locationId = 0x5465337au; // 'Te3z' (K114cAP thermalmonitord sensor!)
    assert(!isThermalMonitorSafe(bad));

    bad = kSensors[0];
    bad.locationId = 0x54433050u; // 'TC0P' (printable 4CC rejected!)
    assert(!isThermalMonitorSafe(bad));

    bad = kSensors[0];
    bad.locationId = 0u;
    assert(!isThermalMonitorSafe(bad));

    bad = kSensors[0];
    bad.product = "Max: eACC MTR Temp Sensor3";
    assert(!isThermalMonitorSafe(bad));

    bad = kSensors[0];
    bad.product = "gas gauge battery";
    assert(!isThermalMonitorSafe(bad));

    bad = kSensors[kEcBatVolt];
    bad.usage = 1u; // 0xFF08/1 Power forbidden
    assert(!isThermalMonitorSafe(bad));

    bad = kSensors[kEcBatVolt];
    bad.usage = 2u; // 0xFF08/2 Current forbidden
    assert(!isThermalMonitorSafe(bad));
}

void testFixedPointConversionsAndBounds() {
    int32_t q16 = 0;

    // Exact integer Celsius values
    assert(deciCToFixedQ16(0, q16) && q16 == 0);
    assert(deciCToFixedQ16(450, q16) && q16 == (45 << 16));
    assert(deciCToFixedQ16(-50, q16) && q16 == -(5 << 16));

    // Fractional Celsius rounding (45.5 C, -5.5 C, 52.3 C)
    assert(deciCToFixedQ16(455, q16) && q16 == (45 << 16) + 32768);
    assert(deciCToFixedQ16(-55, q16) && q16 == -((5 << 16) + 32768));
    assert(deciCToFixedQ16(523, q16));
    assert(fabs(double(q16) / 65536.0 - 52.3) < 1e-4);

    // Bounds enforcement (rejects out-of-range and invalid sentinel)
    assert(deciCToFixedQ16(gaokun::thermal::kMinValidDeciC, q16));
    assert(deciCToFixedQ16(gaokun::thermal::kMaxValidDeciC, q16));
    assert(!deciCToFixedQ16(gaokun::thermal::kMinValidDeciC - 1, q16));
    assert(!deciCToFixedQ16(gaokun::thermal::kMaxValidDeciC + 1, q16));
    assert(!deciCToFixedQ16(gaokun::thermal::kInvalidDeciC, q16));

    // Voltage mV -> Q16.16 V
    assert(milliVoltsToFixedQ16(8000u, q16) && q16 == (8 << 16));
    assert(milliVoltsToFixedQ16(8500u, q16) && q16 == (8 << 16) + 32768);
    assert(milliVoltsToFixedQ16(8463u, q16));
    assert(fabs(double(q16) / 65536.0 - 8.463) < 1e-4);
    assert(milliVoltsToFixedQ16(kBattVoltMinMv, q16));
    assert(milliVoltsToFixedQ16(kBattVoltMaxMv, q16));
    assert(!milliVoltsToFixedQ16(0u, q16));
    assert(!milliVoltsToFixedQ16(kBattVoltMinMv - 1u, q16));
    assert(!milliVoltsToFixedQ16(kBattVoltMaxMv + 1u, q16));
}

void testExtractionAll14SensorsAndZeroFabrication() {
    // 1. Empty / stale sources -> ALL 14 sensors return valid=false (zero fabrication!)
    SensorSources empty{};
    for (unsigned i = 0u; i < kSensorCount; ++i) {
        const SensorReading r = extractSensorReading(static_cast<SensorId>(i), empty);
        assert(!r.valid);
    }

    // 2. Populate all 46 TSENS channels + EC NTC + EC Battery with distinct traceable values
    SensorSources src{};
    src.tsensValid = true;
    // AOSS: tsens0..3[0] -> max = 41.2 C (tsens2[0])
    src.tsens.t0[0] = 390; src.tsens.m0 |= (1u << 0u);
    src.tsens.t1[0] = 401; src.tsens.m1 |= (1u << 0u);
    src.tsens.t2[0] = 412; src.tsens.m2 |= (1u << 0u);
    src.tsens.t3[0] = 385; src.tsens.m3 |= (1u << 0u);
    // Silver A78C: tsens0/1[1..4] -> max = 51.5 C (tsens1[3])
    for (unsigned ch = 1u; ch <= 4u; ++ch) {
        src.tsens.t0[ch] = int16_t(450 + ch * 5); src.tsens.m0 |= (1u << ch);
        src.tsens.t1[ch] = int16_t(460 + ch * 5); src.tsens.m1 |= (1u << ch);
    }
    src.tsens.t1[3] = 515;
    // Gold X1C: tsens0/1[5..8] -> max = 64.0 C (tsens0[7])
    for (unsigned ch = 5u; ch <= 8u; ++ch) {
        src.tsens.t0[ch] = int16_t(520 + ch * 5); src.tsens.m0 |= (1u << ch);
        src.tsens.t1[ch] = int16_t(530 + ch * 5); src.tsens.m1 |= (1u << ch);
    }
    src.tsens.t0[7] = 640;
    // GPU Adreno 690: tsens2/3[1..4] -> max = 58.5 C (tsens3[4])
    for (unsigned ch = 1u; ch <= 4u; ++ch) {
        src.tsens.t2[ch] = int16_t(480 + ch * 10); src.tsens.m2 |= (1u << ch);
        src.tsens.t3[ch] = int16_t(490 + ch * 10); src.tsens.m3 |= (1u << ch);
    }
    src.tsens.t3[4] = 585;
    // Hexagon NSP: tsens0/1[10..11], tsens2[9..10] -> max = 49.0 C (tsens2[10])
    src.tsens.t0[10] = 440; src.tsens.m0 |= (1u << 10u);
    src.tsens.t0[11] = 450; src.tsens.m0 |= (1u << 11u);
    src.tsens.t1[10] = 460; src.tsens.m1 |= (1u << 10u);
    src.tsens.t1[11] = 470; src.tsens.m1 |= (1u << 11u);
    src.tsens.t2[9]  = 480; src.tsens.m2 |= (1u << 9u);
    src.tsens.t2[10] = 490; src.tsens.m2 |= (1u << 10u);
    // Iris Video VPU: tsens2[8] = 47.5 C
    src.tsens.t2[8] = 475; src.tsens.m2 |= (1u << 8u);
    // LPASS Audio DSP: tsens2[7] = 43.0 C
    src.tsens.t2[7] = 430; src.tsens.m2 |= (1u << 7u);
    // Spectra ISP: max(tsens0[13], tsens1[13]) = 46.5 C (tsens1[13])
    src.tsens.t0[13] = 425; src.tsens.m0 |= (1u << 13u);
    src.tsens.t1[13] = 465; src.tsens.m1 |= (1u << 13u);
    // LPDDR5 Ch0: tsens1[15] = 44.5 C, Ch1: tsens2[6] = 45.0 C
    src.tsens.t1[15] = 445; src.tsens.m1 |= (1u << 15u);
    src.tsens.t2[6]  = 450; src.tsens.m2 |= (1u << 6u);
    // PCIe NVMe Controller: tsens1[14] = 50.5 C
    src.tsens.t1[14] = 505; src.tsens.m1 |= (1u << 14u);
    // EC Chassis median: 36.5 C; EC Battery: 34.0 C, 8463 mV
    src.ecNtcMedianDeciC = 365; src.ecNtcValid = true;
    src.ecBatTempDeciC   = 340; src.ecBatTempValid = true;
    src.ecBatVoltMv      = 8463u; src.ecBatVoltValid = true;

    auto expectTemp = [&](SensorId id, int32_t expectedDeciC) {
        const SensorReading r = extractSensorReading(id, src);
        int32_t want = 0;
        assert(deciCToFixedQ16(expectedDeciC, want));
        assert(r.valid && r.fixedQ16 == want);
    };

    expectTemp(kCpuSilver,  515);
    expectTemp(kCpuGold,    640);
    expectTemp(kGpuAdreno,  585);
    expectTemp(kHexagonNsp, 490);
    expectTemp(kIrisVideo,  475);
    expectTemp(kLpassAudio, 430);
    expectTemp(kSpectraIsp, 465);
    expectTemp(kLpddrCh0,   445);
    expectTemp(kLpddrCh1,   450);
    expectTemp(kAoss,       412);
    expectTemp(kPcieNvme,   505);
    expectTemp(kEcChassis,  365);
    expectTemp(kEcBatTemp,  340);

    {
        const SensorReading r = extractSensorReading(kEcBatVolt, src);
        int32_t want = 0;
        assert(milliVoltsToFixedQ16(8463u, want));
        assert(r.valid && r.fixedQ16 == want);
    }

    // 3. Partial mask: if tsens2/3 expire (m2=m3=0), GPU/Video/Audio/Ch1 return invalid
    //    while Silver/Gold/ISP/Ch0/NVMe/AOSS/EC remain valid!
    SensorSources partial = src;
    partial.tsens.m2 = 0u;
    partial.tsens.m3 = 0u;
    assert(!extractSensorReading(kGpuAdreno, partial).valid);
    assert(!extractSensorReading(kIrisVideo, partial).valid);
    assert(!extractSensorReading(kLpassAudio, partial).valid);
    assert(!extractSensorReading(kLpddrCh1, partial).valid);
    assert(extractSensorReading(kCpuSilver, partial).valid);
    assert(extractSensorReading(kLpddrCh0, partial).valid);
    assert(extractSensorReading(kHexagonNsp, partial).valid); // still has tsens0/1[10..11]
    assert(extractSensorReading(kAoss, partial).valid);       // still has tsens0/1[0]

    // 4. Out-of-range EC values rejected cleanly (zero fabrication)
    SensorSources badEc = src;
    badEc.ecNtcMedianDeciC = 1050; // > 100.0 C
    badEc.ecBatTempDeciC   = -250; // < -20.0 C
    badEc.ecBatVoltMv      = 500u; // < 1.0 V
    assert(!extractSensorReading(kEcChassis, badEc).valid);
    assert(!extractSensorReading(kEcBatTemp, badEc).valid);
    assert(!extractSensorReading(kEcBatVolt, badEc).valid);
}

} // namespace

int main() {
    testSensorTableSafetyAndUniqueness();
    testFixedPointConversionsAndBounds();
    testExtractionAll14SensorsAndZeroFabrication();
    puts("PASS gaokun_hid_sensors_host");
    return 0;
}
