// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ host-testable model for SC8280XP (gaokun3) SLPI TCS3701 Ambient Light
// Sensor -> macOS 27.3 IOHIDEventService (0xFF00/4) bridge.
//
// Design invariants:
//   - Strictly integer-only (-mgeneral-regs-only safe for XNU kernel builds).
//   - Strictly zero-fabrication: absent, negative, faulted, clock-skewed, or stale
//     (>10 s) samples evaluate invalid -> copyEvent() returns nullptr & CurrentLux
//     is removed from IORegistry.
//   - Collision-free against macOS 27.3 thermalmonitord (private non-4CC LocationID
//     0x00010101 disjoint from GaokunHidSensors 0x00010001..0x0001000E, honest product).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::slpi_als {

constexpr uint32_t kUsagePageAppleVendor       = 0xff00u;
constexpr uint32_t kUsageAmbientLight          = 4u;
constexpr uint32_t kEventTypeAmbientLight      = 12u; // kIOHIDEventTypeAmbientLightSensor

// Private non-4CC LocationID (top byte 0x00 cannot match printable ASCII 4CC,
// and disjoint from GaokunHidSensors 0x00010001..0x0001000E).
constexpr uint32_t kAlsLocationId              = 0x00010101u;
constexpr uint32_t kHidSensorsLocFirst         = 0x00010001u;
constexpr uint32_t kHidSensorsLocLast          = 0x0001000eu;

// CoreBrightness / AppleEmbeddedLightSensor front-facing non-color lux ALS identity.
constexpr uint32_t kAlsPlacementFront          = 1u;
constexpr uint32_t kAlsOrientationFront        = 1u;
constexpr uint32_t kAlsSensorTypeLux           = 1u;
constexpr uint32_t kAlsQueueSize               = 16384u;
constexpr uint32_t kSensorPropertyReportInt    = 1u; // kSensorPropertyReportInterval

// ReportInterval bounds & monotonic freshness/heartbeat policy.
constexpr uint32_t kDefaultReportIntervalUs    = 500000u;  // 500 ms (matches 2 Hz TCS3701)
constexpr uint32_t kMinReportIntervalUs        = 50000u;   // 50 ms floor (20 Hz max)
constexpr uint32_t kMaxReportIntervalUs        = 5000000u; // 5 s ceiling
constexpr uint32_t kInitialTickMs              = 50u;
constexpr uint32_t kWakeTickMs                 = 10u;
constexpr uint32_t kHeartbeatMs                = 1000u;
constexpr uint64_t kStaleTtlMs                 = 10000ULL; // 10 s staleness TTL (20 missed 2 Hz frames)

// Physical illuminance clamp (matches HID Sensor Ambient Light 0..100,000 lux).
constexpr int32_t  kMaxMilliLux                = 100000000;
constexpr uint32_t kMaxLux                     = 100000u;

inline constexpr const char *kAlsTransport     = "SLPI";
inline constexpr const char *kAlsManufacturer  = "Qualcomm";
inline constexpr const char *kAlsProduct       = "TCS3701 Ambient Light Sensor";

struct AlsSample {
    uint32_t seq           = 0u;
    int32_t  milliLux      = -1;
    int32_t  rawClearMilli = -1;
    int32_t  accuracy      = -1;
    uint64_t sampleMs      = 0ULL;
    uint64_t sampleAbs     = 0ULL;
    bool     fault         = false;
};

struct AlsReading {
    bool     valid = false;
    uint32_t lux   = 0u;
    uint32_t ch0   = 0u;
    uint64_t tsAbs = 0ULL;
};

struct DispatchTracker {
    uint32_t lastSeq        = 0u;
    uint32_t quietMs        = 0u;
    bool     hasCurrentLux  = false;
    uint32_t lastCurrentLux = 0u;
};

inline bool isPrintableAscii4cc(uint32_t v) {
    for (unsigned shift = 0u; shift < 32u; shift += 8u) {
        const uint32_t b = (v >> shift) & 0xffu;
        if (b < 0x20u || b > 0x7eu) return false;
    }
    return true;
}

inline bool isThermalMonitorSafe(uint32_t usagePage, uint32_t usage, uint32_t locationId,
                                 const char *transport, const char *manufacturer,
                                 const char *product) {
    if (usagePage != kUsagePageAppleVendor || usage != kUsageAmbientLight) return false;
    if (locationId == 0u || locationId == 0x5465337au /* 'Te3z' */ || isPrintableAscii4cc(locationId)) {
        return false;
    }
    if (locationId >= kHidSensorsLocFirst && locationId <= kHidSensorsLocLast) return false;
    if (!transport || !transport[0] || !manufacturer || !manufacturer[0] || !product || !product[0]) {
        return false;
    }
    if (strncmp(product, "Max: ", 5) == 0) return false;
    if (strcmp(product, "gas gauge battery") == 0) return false;
    return true;
}

inline bool milliLuxToLux(int32_t milliLux, uint32_t &outLux) {
    if (milliLux < 0) return false;
    const uint64_t clamped = (milliLux > kMaxMilliLux)
                                 ? static_cast<uint64_t>(kMaxMilliLux)
                                 : static_cast<uint64_t>(milliLux);
    outLux = static_cast<uint32_t>((clamped + 500ULL) / 1000ULL);
    if (outLux > kMaxLux) outLux = kMaxLux;
    return true;
}

inline uint32_t milliRawToChannel(int32_t rawMilli) {
    if (rawMilli <= 0) return 0u;
    const uint64_t v = (static_cast<uint64_t>(rawMilli) + 500ULL) / 1000ULL;
    return (v > UINT32_MAX) ? UINT32_MAX : static_cast<uint32_t>(v);
}

inline bool isSampleFresh(const AlsSample &s, uint64_t nowMs) {
    if (s.fault || s.seq == 0u || s.milliLux < 0) return false;
    if (nowMs < s.sampleMs) return false;
    return (nowMs - s.sampleMs) <= kStaleTtlMs;
}

inline AlsReading evaluateSample(const AlsSample &s, uint64_t nowMs) {
    AlsReading r{};
    if (!isSampleFresh(s, nowMs)) return r;
    uint32_t lux = 0u;
    if (!milliLuxToLux(s.milliLux, lux)) return r;
    r.valid = true;
    r.lux = lux;
    r.ch0 = milliRawToChannel(s.rawClearMilli);
    r.tsAbs = s.sampleAbs;
    return r;
}

// Clamp ReportInterval in microseconds from 64-bit OSNumber value.
// Explicit 0 pauses periodic event dispatch; non-zero values clamp to [50 ms, 5 s].
inline uint32_t clampReportIntervalUs(uint64_t requestedUs) {
    if (requestedUs == 0ULL) return 0u;
    if (requestedUs < kMinReportIntervalUs) return kMinReportIntervalUs;
    if (requestedUs > kMaxReportIntervalUs) return kMaxReportIntervalUs;
    return static_cast<uint32_t>(requestedUs);
}

inline uint32_t reportIntervalToTimerMs(uint32_t intervalUs) {
    if (intervalUs == 0u) return 0u;
    const uint32_t clamped = clampReportIntervalUs(intervalUs);
    const uint32_t ms = (clamped + 500u) / 1000u;
    return (ms < (kMinReportIntervalUs / 1000u)) ? (kMinReportIntervalUs / 1000u) : ms;
}

inline bool shouldDispatchOnTick(DispatchTracker &tr, uint32_t seq, uint32_t elapsedMs, bool forceNow) {
    if (seq == 0u) return false;
    const uint32_t nextQuiet = (elapsedMs > (kHeartbeatMs - tr.quietMs))
                                   ? kHeartbeatMs
                                   : (tr.quietMs + elapsedMs);
    if (forceNow || seq != tr.lastSeq || nextQuiet >= kHeartbeatMs) {
        tr.lastSeq = seq;
        tr.quietMs = 0u;
        return true;
    }
    tr.quietMs = nextQuiet;
    return false;
}

inline bool shouldRearmOnIntervalChange(uint32_t prevUs, uint32_t nextUs) {
    return prevUs != nextUs;
}

} // namespace gaokun::slpi_als
