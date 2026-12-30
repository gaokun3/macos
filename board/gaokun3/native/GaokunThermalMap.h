// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++ host-testable 46-channel SC8280XP TSENS aggregation, macOS 'mTPL'
// thermal pressure hysteresis governor, IOPMrootDomain warning policy, and
// AppleSMCSensorDispatcher wire protocol helpers.
// Strictly integer-only (-mgeneral-regs-only safe for XNU kernel builds).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::thermal {

// SC8280XP TSENS v2 TM physical bases (strictly read-only; never map SROT pages).
constexpr uint32_t kTsens0TmBase    = 0x0c263000u; // 14 channels (0..13)
constexpr uint32_t kTsens1TmBase    = 0x0c265000u; // 16 channels (0..15)
constexpr uint32_t kTsens23TmBase   = 0x0c250000u; // 0x4000 window: tsens2 @ +0x1000 (11ch), tsens3 @ +0x2000 (5ch)
constexpr uint32_t kTsensTmMapBytes = 0x200u;      // covers 0xA0 + 4*15 = 0xDC
constexpr uint32_t kTsens23MapBytes = 0x4000u;
constexpr uint32_t kTsensStatusBase = 0x00a0u;
constexpr uint32_t kTsensValidBit   = 1u << 21;

constexpr unsigned kTsens0Channels  = 14u;
constexpr unsigned kTsens1Channels  = 16u;
constexpr unsigned kTsens2Channels  = 11u;
constexpr unsigned kTsens3Channels  = 5u;
constexpr unsigned kTsensTotalCount = kTsens0Channels + kTsens1Channels + kTsens2Channels + kTsens3Channels;
static_assert(kTsensTotalCount == 46u, "SC8280XP has 46 TSENS channels across tsens0..3");
static_assert(kTsensStatusBase + 4u * kTsens1Channels <= kTsensTmMapBytes);

// Unified temperature unit: signed 0.1 C (deci-Celsius).
constexpr int16_t kInvalidDeciC  = static_cast<int16_t>(-32768);
constexpr int32_t kMinValidDeciC = -400;  // -40.0 C
constexpr int32_t kMaxValidDeciC = 1350;  // +135.0 C

// Extended zone slot layout for extern "C" gaokun_tsens_ext_temperatures(int outDeciC[8]).
enum ExtSlot : unsigned {
    kExtCpuss = 0u, // max(tsens0[9], tsens1[9])                       -> TC0P / TC0D
    kExtNsp   = 1u, // max(tsens0[10..11], tsens1[10..11], tsens2[9..10]) -> TN0P
    kExtDram  = 2u, // max(tsens1[15], tsens2[6])                      -> Tm02 / TM0P
    kExtNvme  = 3u, // tsens1[14] (pcie-0)                             -> TH0x / TH0A
    kExtWifi  = 4u, // tsens2[5]  (pcie-1)                             -> TW0P
    kExtAudio = 5u, // tsens2[7]  (audio)
    kExtVideo = 6u, // tsens2[8]  (video)
    kExtSkin  = 7u, // skin / board thermal (SPMI or EC NTC fallback)  -> Ts0P / Ts1P
    kExtCount = 8u,
};

// AppleSMCSensorDispatcher wire protocol (macOS 27.3 26C62 thermalmonitord ABI).
constexpr uint32_t kDispatcherSelCount   = 0u;
constexpr uint32_t kDispatcherSelKeys    = 1u;
constexpr uint32_t kDispatcherSelValues  = 2u;
constexpr uint32_t kDispatcherSelWrite   = 3u;
constexpr uint32_t kDispatcherSelectors  = 4u;
constexpr uint32_t kDispatcherSlots      = 15u;
constexpr size_t   kDispatcherArrayBytes = 4u * kDispatcherSlots;
constexpr size_t   kDispatcherWriteBytes = 88u;
constexpr uint32_t kDispatcherWritePairs = 5u;
constexpr uint32_t kDispatcherKeyCount   = 1u;
constexpr uint32_t kKeyMtpl              = 0x6d54504cu; // 'mTPL'
constexpr const char *kDispatcherEntitlement = "com.apple.private.smcsensor.user-access";

static_assert(kDispatcherArrayBytes == 60u, "AppleSMCSensorDispatcher key/value frame is 60 bytes");
static_assert(kDispatcherWriteBytes == 88u, "AppleSMCSensorDispatcher write frame is 88 bytes");

inline bool validateDispatcherWrite(const uint8_t *req, size_t size) {
    return req != nullptr && size == kDispatcherWriteBytes && req[0] <= kDispatcherWritePairs;
}

// macOS OSThermalPressureLevel (libkern/OSThermalNotification.h).
enum PressureLevel : uint32_t {
    kLevelNominal  = 0u,
    kLevelModerate = 1u,
    kLevelHeavy    = 2u,
    kLevelTrapping = 3u,
    kLevelSleeping = 4u,
};

inline void fillDispatcherKeys(uint32_t out[kDispatcherSlots]) {
    for (uint32_t i = 0; i < kDispatcherSlots; ++i) out[i] = 0u;
    out[0] = kKeyMtpl;
}

inline void fillDispatcherValues(uint32_t out[kDispatcherSlots], uint32_t mtpl) {
    for (uint32_t i = 0; i < kDispatcherSlots; ++i) out[i] = 0u;
    out[0] = (mtpl <= kLevelSleeping) ? mtpl : kLevelNominal;
}

// Decode a single TSENS v2 TM_Sn_STATUS register word into signed deci-Celsius.
inline bool decodeTsensStatus(uint32_t raw, int16_t &outDeciC) {
    if (raw == UINT32_MAX || !(raw & kTsensValidBit)) return false;
    const int32_t deciC = static_cast<int32_t>((raw & 0xfffu) ^ 0x800u) - 0x800;
    if (deciC < kMinValidDeciC || deciC > kMaxValidDeciC) return false;
    outDeciC = static_cast<int16_t>(deciC);
    return true;
}

struct TsensRaw46 {
    int16_t  t0[kTsens0Channels]{};
    int16_t  t1[kTsens1Channels]{};
    int16_t  t2[kTsens2Channels]{};
    int16_t  t3[kTsens3Channels]{};
    uint32_t m0 = 0u;
    uint32_t m1 = 0u;
    uint32_t m2 = 0u;
    uint32_t m3 = 0u;
};

struct ThermalZones {
    int32_t  cpu10[10]{};   // 0=aoss0, 1..4=E0..3, 5..8=P0..3, 9=cpussMax
    uint32_t cpu10Mask = 0u;
    int32_t  gpuPeak   = 0;
    int32_t  gpuAvg    = 0;
    uint32_t gpuMask   = 0u;
    int32_t  ext[kExtCount]{};
    uint32_t extMask   = 0u;
    int32_t  socMax    = 0;
    bool     socValid  = false;
};

inline void foldMax(bool &have, int32_t &acc, bool valid, int32_t val) {
    if (!valid) return;
    if (!have || val > acc) {
        acc = val;
        have = true;
    }
}

inline ThermalZones aggregateZones(const TsensRaw46 &raw,
                                   int32_t skinDeciC = kInvalidDeciC,
                                   bool skinValid = false) {
    ThermalZones z{};
    for (unsigned i = 0; i < 10u; ++i) z.cpu10[i] = kInvalidDeciC;
    for (unsigned i = 0; i < kExtCount; ++i) z.ext[i] = kInvalidDeciC;

    auto get0 = [&](unsigned ch, int32_t &v) -> bool {
        if (ch < kTsens0Channels && (raw.m0 & (1u << ch))) { v = raw.t0[ch]; return true; }
        return false;
    };
    auto get1 = [&](unsigned ch, int32_t &v) -> bool {
        if (ch < kTsens1Channels && (raw.m1 & (1u << ch))) { v = raw.t1[ch]; return true; }
        return false;
    };
    auto get2 = [&](unsigned ch, int32_t &v) -> bool {
        if (ch < kTsens2Channels && (raw.m2 & (1u << ch))) { v = raw.t2[ch]; return true; }
        return false;
    };
    auto get3 = [&](unsigned ch, int32_t &v) -> bool {
        if (ch < kTsens3Channels && (raw.m3 & (1u << ch))) { v = raw.t3[ch]; return true; }
        return false;
    };

    // cpu10[0]: AOSS0 (tsens0[0])
    {
        int32_t v = 0;
        if (get0(0u, v)) {
            z.cpu10[0] = v;
            z.cpu10Mask |= 1u;
        }
    }
    // cpu10[1..9]: dual-probe max(tsens0[i], tsens1[i]) across E0..3, P0..3, CPUSS
    for (unsigned i = 1u; i <= 9u; ++i) {
        bool have = false;
        int32_t mx = 0, v = 0;
        if (get0(i, v)) foldMax(have, mx, true, v);
        if (get1(i, v)) foldMax(have, mx, true, v);
        if (have) {
            z.cpu10[i] = mx;
            z.cpu10Mask |= (1u << i);
            foldMax(z.socValid, z.socMax, true, mx);
        }
    }

    // GPUSS 8 probes: tsens2[1..4] (bits 0..3) and tsens3[1..4] (bits 4..7)
    int64_t gpuSum = 0;
    unsigned gpuCnt = 0u;
    for (unsigned id = 1u; id <= 4u; ++id) {
        int32_t v = 0;
        if (get2(id, v)) {
            if (!gpuCnt || v > z.gpuPeak) z.gpuPeak = v;
            gpuSum += v;
            ++gpuCnt;
            z.gpuMask |= (1u << (id - 1u));
            foldMax(z.socValid, z.socMax, true, v);
        }
    }
    for (unsigned id = 1u; id <= 4u; ++id) {
        int32_t v = 0;
        if (get3(id, v)) {
            if (!gpuCnt || v > z.gpuPeak) z.gpuPeak = v;
            gpuSum += v;
            ++gpuCnt;
            z.gpuMask |= (1u << (4u + id - 1u));
            foldMax(z.socValid, z.socMax, true, v);
        }
    }
    if (gpuCnt) {
        z.gpuAvg = static_cast<int32_t>(gpuSum / int64_t(gpuCnt));
    }

    auto setExt = [&](ExtSlot slot, bool ok, int32_t val, bool contributesSoc) {
        if (!ok) return;
        z.ext[slot] = val;
        z.extMask |= (1u << slot);
        if (contributesSoc) foldMax(z.socValid, z.socMax, true, val);
    };

    // Ext[0]: CPUSS max
    setExt(kExtCpuss, (z.cpu10Mask & (1u << 9u)) != 0u, z.cpu10[9], false);

    // Ext[1]: Hexagon NSP max (tsens0[10..11], tsens1[10..11], tsens2[9..10])
    {
        bool have = false;
        int32_t mx = 0, v = 0;
        if (get0(10u, v)) foldMax(have, mx, true, v);
        if (get0(11u, v)) foldMax(have, mx, true, v);
        if (get1(10u, v)) foldMax(have, mx, true, v);
        if (get1(11u, v)) foldMax(have, mx, true, v);
        if (get2(9u, v))  foldMax(have, mx, true, v);
        if (get2(10u, v)) foldMax(have, mx, true, v);
        setExt(kExtNsp, have, mx, true);
    }

    // Ext[2]: LPDDR max (tsens1[15], tsens2[6])
    {
        bool have = false;
        int32_t mx = 0, v = 0;
        if (get1(15u, v)) foldMax(have, mx, true, v);
        if (get2(6u, v))  foldMax(have, mx, true, v);
        setExt(kExtDram, have, mx, true);
    }

    // Ext[3..6]: PCIe0 (NVMe), PCIe1 (Wi-Fi), Audio, Video
    {
        int32_t v = 0;
        if (get1(14u, v)) setExt(kExtNvme, true, v, true);
        if (get2(5u, v))  setExt(kExtWifi, true, v, true);
        if (get2(7u, v))  setExt(kExtAudio, true, v, true);
        if (get2(8u, v))  setExt(kExtVideo, true, v, true);
    }

    // Ext[7]: Skin / board thermal (strictly validated range [-20.0 C .. +100.0 C])
    if (skinValid && skinDeciC >= -200 && skinDeciC <= 1000) {
        setExt(kExtSkin, true, skinDeciC, false);
    }
    return z;
}

// Dual-rail SoC + Skin + Battery thermal pressure governor with 3 s escalation
// dwell and 5 s de-escalation dwell + 4-5 C release hysteresis bands.
struct PressureInput {
    int32_t  socDeciC  = kInvalidDeciC;
    bool     socValid  = false;
    int32_t  skinDeciC = kInvalidDeciC;
    bool     skinValid = false;
    int32_t  batDeciC  = kInvalidDeciC;
    bool     batValid  = false;
    uint64_t nowMs     = 0ULL;
};

struct PressureGovernor {
    static constexpr uint64_t kEscalateHoldMs   = 3000ULL;
    static constexpr uint64_t kDeescalateHoldMs = 5000ULL;

    // Escalation thresholds (0.1 C) for levels 1..4 (OR across valid rails).
    static constexpr int32_t kSocEsc[4]  = { 750, 860, 960, 1040 };
    static constexpr int32_t kSkinEsc[4] = { 480, 540, 590,  680 };
    static constexpr int32_t kBatEsc[4]  = { 440, 470, 500,  520 };

    // Release thresholds (0.1 C) to drop below levels 1..4 (AND across all valid rails).
    static constexpr int32_t kSocRel[4]  = { 700, 810, 900,  950 };
    static constexpr int32_t kSkinRel[4] = { 450, 505, 550,  600 };
    static constexpr int32_t kBatRel[4]  = { 410, 440, 460,  480 };

    uint32_t level           = kLevelNominal;
    uint32_t highest         = kLevelNominal;
    uint32_t changes         = 0u;
    uint8_t  escActiveMask   = 0u; // bit (lvl-1): wantHigh >= lvl continuously since escSinceMs[lvl-1]
    uint64_t escSinceMs[4]{};
    uint8_t  deescActiveMask = 0u; // bit target: floorLow <= target < level continuously since deescSinceMs[target]
    uint64_t deescSinceMs[4]{};

    static uint32_t rawEscalateLevel(const PressureInput &in) {
        uint32_t want = kLevelNominal;
        for (uint32_t lvl = 1u; lvl <= kLevelSleeping; ++lvl) {
            const unsigned idx = lvl - 1u;
            const bool hitSoc  = in.socValid  && in.socDeciC  >= kSocEsc[idx];
            const bool hitSkin = in.skinValid && in.skinDeciC >= kSkinEsc[idx];
            const bool hitBat  = in.batValid  && in.batDeciC  >= kBatEsc[idx];
            if (hitSoc || hitSkin || hitBat) want = lvl;
        }
        return want;
    }

    static uint32_t hysteresisFloor(const PressureInput &in, uint32_t cur) {
        if (cur == kLevelNominal) return kLevelNominal;
        if (!in.socValid && !in.skinValid && !in.batValid) return kLevelNominal;
        uint32_t floorLvl = cur;
        while (floorLvl > kLevelNominal) {
            const unsigned idx = floorLvl - 1u;
            const bool socBelow  = !in.socValid  || in.socDeciC  <= kSocRel[idx];
            const bool skinBelow = !in.skinValid || in.skinDeciC <= kSkinRel[idx];
            const bool batBelow  = !in.batValid  || in.batDeciC  <= kBatRel[idx];
            if (socBelow && skinBelow && batBelow) {
                --floorLvl;
            } else {
                break;
            }
        }
        return floorLvl;
    }

    uint32_t step(const PressureInput &in) {
        const uint32_t prev = level;
        const uint32_t wantHigh = rawEscalateLevel(in);

        // Per-threshold escalation dwell timers (lvl = 1..4): prevents a single
        // transient high spike from inheriting dwell accumulated at a lower level,
        // while still allowing oscillating high inputs to reach the sustained floor.
        for (uint32_t lvl = 1u; lvl <= kLevelSleeping; ++lvl) {
            const unsigned idx = lvl - 1u;
            const uint8_t bit = static_cast<uint8_t>(1u << idx);
            if (lvl <= level || wantHigh < lvl) {
                escActiveMask = static_cast<uint8_t>(escActiveMask & ~bit);
                escSinceMs[idx] = 0ULL;
            } else if ((escActiveMask & bit) == 0u || in.nowMs < escSinceMs[idx]) {
                escActiveMask = static_cast<uint8_t>(escActiveMask | bit);
                escSinceMs[idx] = in.nowMs;
            }
        }

        if (wantHigh > level) {
            deescActiveMask = 0u;
            for (unsigned i = 0; i < 4u; ++i) deescSinceMs[i] = 0ULL;

            uint32_t promoted = level;
            for (uint32_t lvl = level + 1u; lvl <= kLevelSleeping; ++lvl) {
                const unsigned idx = lvl - 1u;
                const uint8_t bit = static_cast<uint8_t>(1u << idx);
                if ((escActiveMask & bit) != 0u &&
                    in.nowMs >= escSinceMs[idx] &&
                    (in.nowMs - escSinceMs[idx]) >= kEscalateHoldMs) {
                    promoted = lvl;
                }
            }
            if (promoted > level) {
                level = promoted;
                for (uint32_t lvl = 1u; lvl <= level; ++lvl) {
                    const unsigned idx = lvl - 1u;
                    escActiveMask = static_cast<uint8_t>(escActiveMask & ~(1u << idx));
                    escSinceMs[idx] = 0ULL;
                }
            }
        } else {
            // Symmetric per-threshold de-escalation dwell timers (target = 0..level-1):
            // prevents a single cool glitch from inheriting dwell accumulated at a higher floor.
            const uint32_t floorLow = hysteresisFloor(in, level);
            for (uint32_t target = 0u; target < kLevelSleeping; ++target) {
                const uint8_t bit = static_cast<uint8_t>(1u << target);
                if (target >= level || floorLow > target) {
                    deescActiveMask = static_cast<uint8_t>(deescActiveMask & ~bit);
                    deescSinceMs[target] = 0ULL;
                } else if ((deescActiveMask & bit) == 0u || in.nowMs < deescSinceMs[target]) {
                    deescActiveMask = static_cast<uint8_t>(deescActiveMask | bit);
                    deescSinceMs[target] = in.nowMs;
                }
            }

            uint32_t demoted = level;
            for (uint32_t target = 0u; target < level; ++target) {
                const uint8_t bit = static_cast<uint8_t>(1u << target);
                if ((deescActiveMask & bit) != 0u &&
                    in.nowMs >= deescSinceMs[target] &&
                    (in.nowMs - deescSinceMs[target]) >= kDeescalateHoldMs) {
                    demoted = target;
                    break;
                }
            }
            if (demoted < level) {
                level = demoted;
                for (uint32_t target = level; target < kLevelSleeping; ++target) {
                    deescActiveMask = static_cast<uint8_t>(deescActiveMask & ~(1u << target));
                    deescSinceMs[target] = 0ULL;
                }
            }
        }

        if (level > highest) highest = level;
        if (level != prev) ++changes;
        return level;
    }
};

// Map OSThermalPressureLevel (0..4) to IOPMrootDomain kIOPMThermalLevelWarningKey.
// Levels 0..2 stay at 0 (kIOPMThermalLevelNormal) so ThermalTrap.app never pops up
// during normal/moderate/heavy throttling; only Trapping (3) and Sleeping (4) raise IOPM warnings.
constexpr uint32_t iopmWarningForLevel(uint32_t level) {
    switch (level) {
        case kLevelTrapping: return 100u; // kIOPMThermalLevelWarning
        case kLevelSleeping: return 110u; // kIOPMThermalLevelTrap (+ kIOPMOverTemp)
        case kLevelNominal:
        case kLevelModerate:
        case kLevelHeavy:
        default:             return 0u;   // kIOPMThermalLevelNormal
    }
}

struct IopmDecision {
    bool     notifyWarning = false;
    uint32_t warningValue  = 0u;
    bool     sendOverTemp  = false;
};

struct IopmThermalNotifier {
    static constexpr uint64_t kClearHoldMs = 10000ULL;

    int32_t  lastNotified = -1;
    bool     clearPending = false;
    uint64_t clearSinceMs = 0ULL;
    bool     overTempSent = false;

    IopmDecision step(uint32_t level, uint64_t nowMs) {
        IopmDecision d{};
        const uint32_t raw = iopmWarningForLevel(level);
        uint32_t eff = raw;

        if (raw > 0u) {
            clearPending = false;
            clearSinceMs = 0ULL;
        } else if (lastNotified > 0) {
            if (!clearPending) {
                clearPending = true;
                clearSinceMs = nowMs;
                eff = static_cast<uint32_t>(lastNotified);
            } else if (nowMs >= clearSinceMs && (nowMs - clearSinceMs) >= kClearHoldMs) {
                clearPending = false;
                clearSinceMs = 0ULL;
                eff = 0u;
            } else {
                eff = static_cast<uint32_t>(lastNotified);
            }
        } else {
            clearPending = false;
            clearSinceMs = 0ULL;
        }

        if (static_cast<int32_t>(eff) != lastNotified) {
            lastNotified = static_cast<int32_t>(eff);
            d.notifyWarning = true;
            d.warningValue = eff;
        }

        if (level == kLevelSleeping) {
            if (!overTempSent) {
                overTempSent = true;
                d.sendOverTemp = true;
            }
        } else {
            overTempSent = false;
        }
        return d;
    }
};

} // namespace gaokun::thermal
