// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ host-testable macOS 27.3 Low Power Mode / High Power Mode parser
// (thermalmonitord -> AppleSMC 'zETM' 120-byte SMCSensorEx_Jumbo payload)
// and EPSS gear clamp helper for SC8280XP (gaokun3).
// Strictly integer-only (-mgeneral-regs-only safe for XNU kernel builds).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun::pm {

constexpr uint32_t kBitLowPower      = 1u << 0; // macOS Low Power Mode (zETM[18] powerSaveActive)
constexpr uint32_t kBitProMode       = 1u << 1; // macOS High Power Mode (zETM[27] proModeActive)
constexpr unsigned kLowPowerMaxGear  = 3u;      // EPSS kNormalGear ceiling (preserves lower thermal/standby caps)

// Verified macOS 27.3 thermalmonitord SensorExchangeHelper 'zETM' wire contract:
// 4-byte SMCSensorExchangeHeader + 29 little-endian IEEE-754 float32 slots = 120 bytes.
constexpr uint32_t kSmcKeyZetm       = 0x7A45544Du; // 'zETM'
constexpr size_t   kZetmHeaderBytes  = 4u;
constexpr size_t   kZetmMinSensors   = 28u;         // covers indices 0..27 (powerSaveActive + proModeActive)
constexpr size_t   kZetmMaxSensors   = 29u;
constexpr size_t   kZetmPayloadBytes = 120u;
constexpr uint8_t  kZetmVersion      = 1u;
constexpr size_t   kZetmIdxLowPower  = 18u;         // 0x12: MitigationController powerSaveActive
constexpr size_t   kZetmIdxProMode   = 27u;         // 0x1b: MitigationController proModeActive

constexpr uint32_t kFloat32PosZero   = 0x00000000u; // +0.0f
constexpr uint32_t kFloat32NegZero   = 0x80000000u; // -0.0f
constexpr uint32_t kFloat32PosOne    = 0x3F800000u; // +1.0f

static_assert(kZetmHeaderBytes + kZetmMaxSensors * 4u == kZetmPayloadBytes,
              "zETM payload size must be 120 bytes");
static_assert(kZetmHeaderBytes + kZetmIdxLowPower * 4u == 76u,
              "zETM powerSaveActive slot must be at byte offset 76");
static_assert(kZetmHeaderBytes + kZetmIdxProMode * 4u == 112u,
              "zETM proModeActive slot must be at byte offset 112");
static_assert(kZetmIdxLowPower < kZetmMinSensors && kZetmIdxProMode < kZetmMinSensors,
              "zETM LPM/ProMode indices must be within kZetmMinSensors");

constexpr uint32_t applySettingBit(uint32_t mask, uint32_t bit, bool enabled) {
    return enabled ? (mask | bit) : (mask & ~bit);
}

constexpr bool effectiveLowPower(uint32_t mask) {
    return ((mask & kBitLowPower) != 0u) && ((mask & kBitProMode) == 0u);
}

constexpr unsigned clampGearForLowPower(unsigned tier, bool lowPower,
                                        unsigned capGear = kLowPowerMaxGear) {
    return (lowPower && tier > capGear) ? capGear : tier;
}

constexpr uint32_t readLe32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

// Pure-integer IEEE-754 binary32 boolean validator (thermalmonitord converts BOOL 0/1
// via ucvtf s0, w0 -> exact 0.0f or 1.0f; rejects NaN/Inf/corrupt payloads).
constexpr bool decodeZetmBoolFloat32(uint32_t bits, bool &out) {
    if (bits == kFloat32PosZero || bits == kFloat32NegZero) {
        out = false;
        return true;
    }
    if (bits == kFloat32PosOne) {
        out = true;
        return true;
    }
    return false;
}

struct ZetmSample {
    uint8_t numSensors = 0u;
    uint8_t version    = 0u;
    uint8_t seq        = 0u;
    bool    lowPower   = false;
    bool    proMode    = false;
};

inline bool parseSmcZetmPayload(const uint8_t *payload, size_t len, ZetmSample &out) {
    if (!payload || len != kZetmPayloadBytes) return false;
    const uint8_t numSensors = payload[0];
    const uint8_t version    = payload[1];
    const uint8_t seq        = payload[2];
    if (version != kZetmVersion || numSensors < kZetmMinSensors || numSensors > kZetmMaxSensors)
        return false;

    const uint32_t lpmBits = readLe32(payload + kZetmHeaderBytes + kZetmIdxLowPower * 4u);
    const uint32_t proBits = readLe32(payload + kZetmHeaderBytes + kZetmIdxProMode * 4u);
    bool lpm = false;
    bool pro = false;
    if (!decodeZetmBoolFloat32(lpmBits, lpm) || !decodeZetmBoolFloat32(proBits, pro))
        return false;

    out.numSensors = numSensors;
    out.version    = version;
    out.seq        = seq;
    out.lowPower   = lpm;
    out.proMode    = pro;
    return true;
}

struct PolicyState {
    uint32_t mask        = 0u;
    bool     lowPower    = false;
    uint32_t writes      = 0u;
    uint32_t transitions = 0u;
    uint8_t  lastSeq     = 0u;

    // Applies a validated 'zETM' sample. Returns true when effective lowPower changed.
    bool applyZetm(const ZetmSample &s) {
        ++writes;
        lastSeq = s.seq;
        mask = (s.lowPower ? kBitLowPower : 0u) | (s.proMode ? kBitProMode : 0u);
        const bool next = effectiveLowPower(mask);
        if (next != lowPower) {
            lowPower = next;
            ++transitions;
            return true;
        }
        return false;
    }
};

} // namespace gaokun::pm
