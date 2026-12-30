// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ host-testable model for gaokun3 native IOHIDEventService sensors.
// Strictly integer-only (-mgeneral-regs-only safe for XNU kernel builds),
// zero fabrication (stale/absent channels report invalid -> copyEvent() returns nullptr),
// and collision-free against macOS 27.3 thermalmonitord (K114cAP / MAC configs).
#pragma once

#include "GaokunThermalMap.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::hid_sensors {

// Apple HID sensor usage pages / usages / IOHIDEvent types (verified in 26C62 IOHIDFamily
// & AppleARMPMUTempSensor / AppleARMPMUPowerSensor).
// Note: 0xFF08/1 (Power) is matched by thermalmonitord and unused by Stats.app -> forbidden.
// Note: 0xFF08/2 (Current) is omitted because Apple Silicon PMU rails are unsigned while
// EC battery current is signed (Stats.app strictly drops values < 0.0).
constexpr uint32_t kUsagePageAppleVendor = 0xff00u;
constexpr uint32_t kUsageTemperature     = 5u;
constexpr uint32_t kUsagePagePower       = 0xff08u;
constexpr uint32_t kUsageVoltage         = 3u;

constexpr uint32_t kEventTypeTemperature = 15u; // kIOHIDEventTypeTemperature
constexpr uint32_t kEventTypePower       = 25u; // kIOHIDEventTypePower
constexpr uint32_t kPowerTypeVoltage     = 2u;  // AppleARMPMUPowerSensor voltage type
constexpr uint32_t kPowerSubTypeNone     = 0u;

// Private non-4CC LocationID range: top byte 0x00 can never equal a printable
// ASCII 4CC (e.g. 'Te3z' = 0x5465337a) in thermalmonitord's HidSensors predicate.
constexpr uint32_t kLocationIdBase = 0x00010001u;

// Valid physical bounds matching GaokunThermalMap.h and EC hardware contracts.
constexpr int32_t  kEcTempMinDeciC = -200;   // -20.0 C
constexpr int32_t  kEcTempMaxDeciC = 1000;   // +100.0 C
constexpr uint32_t kBattVoltMinMv  = 1000u;  // 1.0 V (2S pack nominal ~7.7-8.7 V)
constexpr uint32_t kBattVoltMaxMv  = 25000u; // 25.0 V (well under Stats.app 300.0 cap)

enum SensorId : uint8_t {
    kCpuSilver   = 0,  // A78C 4-core dual-probe peak: max(tsens0/1[1..4])
    kCpuGold     = 1,  // X1C  4-core dual-probe peak: max(tsens0/1[5..8])
    kGpuAdreno   = 2,  // Adreno 690 8-probe peak:     max(tsens2/3[1..4])
    kHexagonNsp  = 3,  // Hexagon NSP:                 max(tsens0/1[10..11], tsens2[9..10])
    kIrisVideo   = 4,  // Iris Video VPU:              tsens2[8]
    kLpassAudio  = 5,  // LPASS Audio DSP:             tsens2[7]
    kSpectraIsp  = 6,  // Spectra Camera ISP:          max(tsens0[13], tsens1[13])
    kLpddrCh0    = 7,  // LPDDR5 Ch0:                  tsens1[15] (ddrss-0)
    kLpddrCh1    = 8,  // LPDDR5 Ch1:                  tsens2[6]  (ddrss-1)
    kAoss        = 9,  // SC8280XP AOSS:               max(tsens0..3[0])
    kPcieNvme    = 10, // PCIe NVMe Controller:        tsens1[14] (pcie-0)
    kEcChassis   = 11, // EC Chassis Thermal:          EC 20-NTC median
    kEcBatTemp   = 12, // EC Battery Pack:             EC 0x9C
    kEcBatVolt   = 13, // EC Battery Voltage:          EC 0x92 (0xFF08/3, Q16.16 V)
    kSensorCount = 14,
};

enum SourceClass : uint8_t {
    kSourceTsens   = 0,
    kSourceEcNtc   = 1,
    kSourceEcBat   = 2,
};

struct SensorSpec {
    SensorId    id;
    SourceClass source;
    uint32_t    usagePage;
    uint32_t    usage;
    uint32_t    eventType;
    uint32_t    locationId;
    const char *transport;
    const char *manufacturer;
    const char *product;
};

inline constexpr SensorSpec kSensors[kSensorCount] = {
    {kCpuSilver,  kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 0u,  "SoC", "Qualcomm", "SC8280XP CPU Silver"},
    {kCpuGold,    kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 1u,  "SoC", "Qualcomm", "SC8280XP CPU Gold"},
    {kGpuAdreno,  kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 2u,  "SoC", "Qualcomm", "Adreno 690 GPU"},
    {kHexagonNsp, kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 3u,  "SoC", "Qualcomm", "Hexagon NSP"},
    {kIrisVideo,  kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 4u,  "SoC", "Qualcomm", "Iris Video VPU"},
    {kLpassAudio, kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 5u,  "SoC", "Qualcomm", "LPASS Audio DSP"},
    {kSpectraIsp, kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 6u,  "SoC", "Qualcomm", "Spectra Camera ISP"},
    {kLpddrCh0,   kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 7u,  "SoC", "Qualcomm", "LPDDR5 Ch0"},
    {kLpddrCh1,   kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 8u,  "SoC", "Qualcomm", "LPDDR5 Ch1"},
    {kAoss,       kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 9u,  "SoC", "Qualcomm", "SC8280XP AOSS"},
    {kPcieNvme,   kSourceTsens, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 10u, "SoC", "Qualcomm", "PCIe NVMe Controller"},
    {kEcChassis,  kSourceEcNtc, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 11u, "EC",  "Huawei",   "EC Chassis Thermal"},
    {kEcBatTemp,  kSourceEcBat, kUsagePageAppleVendor, kUsageTemperature, kEventTypeTemperature, kLocationIdBase + 12u, "EC",  "Huawei",   "EC Battery Pack"},
    {kEcBatVolt,  kSourceEcBat, kUsagePagePower,       kUsageVoltage,     kEventTypePower,       kLocationIdBase + 13u, "EC",  "Huawei",   "EC Battery Voltage"},
};

constexpr unsigned kTemperatureSensorCount = 13u;
constexpr unsigned kVoltageSensorCount     = 1u;
static_assert(kTemperatureSensorCount + kVoltageSensorCount == kSensorCount,
              "Curated HID sensor count must equal temp + voltage count");

// Verify a SensorSpec cannot collide with thermalmonitord's HidSensors matching predicate:
// - Never registers 0xFF08/1 (Power) or 0xFF08/2 (Current)
// - LocationID never encodes a printable ASCII 4CC (and specifically != 'Te3z')
// - Product is non-empty and never matches "Max: *" or "gas gauge battery"
inline bool isPrintableAscii4cc(uint32_t v) {
    for (unsigned shift = 0u; shift < 32u; shift += 8u) {
        const uint32_t b = (v >> shift) & 0xffu;
        if (b < 0x20u || b > 0x7eu) return false;
    }
    return true;
}

inline bool isThermalMonitorSafe(const SensorSpec &s) {
    const bool validTemp = (s.usagePage == kUsagePageAppleVendor &&
                            s.usage == kUsageTemperature &&
                            s.eventType == kEventTypeTemperature);
    const bool validVolt = (s.usagePage == kUsagePagePower &&
                            s.usage == kUsageVoltage &&
                            s.eventType == kEventTypePower);
    if (!validTemp && !validVolt) return false;
    if (s.locationId == 0u || s.locationId == 0x5465337au /* 'Te3z' */ || isPrintableAscii4cc(s.locationId))
        return false;
    if (!s.product || !s.product[0] || !s.transport || !s.manufacturer) return false;
    if (strncmp(s.product, "Max: ", 5) == 0) return false;
    if (strcmp(s.product, "gas gauge battery") == 0) return false;
    return true;
}

// Integer-only Q16.16 conversion (deci-Celsius -> IOFixed Celsius).
// Matches IOHIDEventGetFloatValue's `scvtf d0, w8, #16` (0x80000000 -> NaN).
inline bool deciCToFixedQ16(int32_t deciC, int32_t &outFixed,
                            int32_t minDeciC = gaokun::thermal::kMinValidDeciC,
                            int32_t maxDeciC = gaokun::thermal::kMaxValidDeciC) {
    if (deciC < minDeciC || deciC > maxDeciC) return false;
    const int64_t num = static_cast<int64_t>(deciC) * 65536LL;
    const int64_t q16 = (num >= 0) ? ((num + 5LL) / 10LL) : ((num - 5LL) / 10LL);
    if (q16 <= INT32_MIN || q16 > INT32_MAX) return false;
    outFixed = static_cast<int32_t>(q16);
    return true;
}

// Integer-only Q16.16 conversion (millivolts -> IOFixed Volts).
inline bool milliVoltsToFixedQ16(uint32_t mv, int32_t &outFixed) {
    if (mv < kBattVoltMinMv || mv > kBattVoltMaxMv) return false;
    const int64_t q16 = (static_cast<int64_t>(mv) * 65536LL + 500LL) / 1000LL;
    if (q16 <= 0 || q16 > INT32_MAX) return false;
    outFixed = static_cast<int32_t>(q16);
    return true;
}

struct SensorSources {
    gaokun::thermal::TsensRaw46 tsens{};
    bool     tsensValid      = false;
    int32_t  ecNtcMedianDeciC = gaokun::thermal::kInvalidDeciC;
    bool     ecNtcValid      = false;
    int32_t  ecBatTempDeciC  = gaokun::thermal::kInvalidDeciC;
    bool     ecBatTempValid  = false;
    uint32_t ecBatVoltMv     = 0u;
    bool     ecBatVoltValid  = false;
};

struct SensorReading {
    bool    valid    = false;
    int32_t fixedQ16 = 0;
};

inline SensorReading extractSensorReading(SensorId id, const SensorSources &src) {
    SensorReading out{};
    const auto get0 = [&](unsigned ch, int32_t &v) -> bool {
        if (src.tsensValid && ch < gaokun::thermal::kTsens0Channels &&
            (src.tsens.m0 & (1u << ch))) {
            v = src.tsens.t0[ch];
            return true;
        }
        return false;
    };
    const auto get1 = [&](unsigned ch, int32_t &v) -> bool {
        if (src.tsensValid && ch < gaokun::thermal::kTsens1Channels &&
            (src.tsens.m1 & (1u << ch))) {
            v = src.tsens.t1[ch];
            return true;
        }
        return false;
    };
    const auto get2 = [&](unsigned ch, int32_t &v) -> bool {
        if (src.tsensValid && ch < gaokun::thermal::kTsens2Channels &&
            (src.tsens.m2 & (1u << ch))) {
            v = src.tsens.t2[ch];
            return true;
        }
        return false;
    };
    const auto get3 = [&](unsigned ch, int32_t &v) -> bool {
        if (src.tsensValid && ch < gaokun::thermal::kTsens3Channels &&
            (src.tsens.m3 & (1u << ch))) {
            v = src.tsens.t3[ch];
            return true;
        }
        return false;
    };

    bool have = false;
    int32_t deciC = gaokun::thermal::kInvalidDeciC;
    int32_t v = 0;

    switch (id) {
        case kCpuSilver:
            for (unsigned ch = 1u; ch <= 4u; ++ch) {
                if (get0(ch, v)) gaokun::thermal::foldMax(have, deciC, true, v);
                if (get1(ch, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            }
            out.valid = have && deciCToFixedQ16(deciC, out.fixedQ16);
            return out;

        case kCpuGold:
            for (unsigned ch = 5u; ch <= 8u; ++ch) {
                if (get0(ch, v)) gaokun::thermal::foldMax(have, deciC, true, v);
                if (get1(ch, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            }
            out.valid = have && deciCToFixedQ16(deciC, out.fixedQ16);
            return out;

        case kGpuAdreno:
            for (unsigned ch = 1u; ch <= 4u; ++ch) {
                if (get2(ch, v)) gaokun::thermal::foldMax(have, deciC, true, v);
                if (get3(ch, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            }
            out.valid = have && deciCToFixedQ16(deciC, out.fixedQ16);
            return out;

        case kHexagonNsp:
            if (get0(10u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            if (get0(11u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            if (get1(10u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            if (get1(11u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            if (get2(9u, v))  gaokun::thermal::foldMax(have, deciC, true, v);
            if (get2(10u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            out.valid = have && deciCToFixedQ16(deciC, out.fixedQ16);
            return out;

        case kIrisVideo:
            if (get2(8u, v)) out.valid = deciCToFixedQ16(v, out.fixedQ16);
            return out;

        case kLpassAudio:
            if (get2(7u, v)) out.valid = deciCToFixedQ16(v, out.fixedQ16);
            return out;

        case kSpectraIsp:
            if (get0(13u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            if (get1(13u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            out.valid = have && deciCToFixedQ16(deciC, out.fixedQ16);
            return out;

        case kLpddrCh0:
            if (get1(15u, v)) out.valid = deciCToFixedQ16(v, out.fixedQ16);
            return out;

        case kLpddrCh1:
            if (get2(6u, v)) out.valid = deciCToFixedQ16(v, out.fixedQ16);
            return out;

        case kAoss:
            if (get0(0u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            if (get1(0u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            if (get2(0u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            if (get3(0u, v)) gaokun::thermal::foldMax(have, deciC, true, v);
            out.valid = have && deciCToFixedQ16(deciC, out.fixedQ16);
            return out;

        case kPcieNvme:
            if (get1(14u, v)) out.valid = deciCToFixedQ16(v, out.fixedQ16);
            return out;

        case kEcChassis:
            if (src.ecNtcValid) {
                out.valid = deciCToFixedQ16(src.ecNtcMedianDeciC, out.fixedQ16,
                                            kEcTempMinDeciC, kEcTempMaxDeciC);
            }
            return out;

        case kEcBatTemp:
            if (src.ecBatTempValid) {
                out.valid = deciCToFixedQ16(src.ecBatTempDeciC, out.fixedQ16,
                                            kEcTempMinDeciC, kEcTempMaxDeciC);
            }
            return out;

        case kEcBatVolt:
            if (src.ecBatVoltValid) {
                out.valid = milliVoltsToFixedQ16(src.ecBatVoltMv, out.fixedQ16);
            }
            return out;

        default:
            return out;
    }
}

} // namespace gaokun::hid_sensors
