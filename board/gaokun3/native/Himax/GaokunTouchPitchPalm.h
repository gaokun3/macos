// SPDX-License-Identifier: BSD-2-Clause-Patent AND MIT
// Pure integer (-mgeneral-regs-only, zero FP, zero alloc, zero static state)
// finger Dim1 non-uniform electrode pitch remap + stylus-aware directional
// fan-cone palm rejection for HUAWEI MateBook E Go (gaokun3, HX83121A 60x40).
//
// Grounded in awarson2233/EGoTouchRev (MIT, Copyright 2025 Detach2233):
//   - TSAPrmt.dll FlashPrmt +0xA0 dim1PitchMap[0..60]:
//       CSOT (W273AS2700/2710): [(126, 10), (129, 40), (126, 10)] / 128
//       BOE  (W273AS1300/1310): [(132, 10), (126, 40), (132, 10)] / 128
//       dim2PitchMap[0] == 100.0 sentinel (vertical 40 rows uniform)
//   - TsaCore StylusAft.cpp (200 ms full withdraw, 800 ms tilt-projected
//     dual-circle InFanArea cone, moved-far guard, sticky per-contact withdraw).
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace gaokun {
namespace touch_opt {

constexpr int32_t kPanelWidthPx  = 2560;
constexpr int32_t kPanelHeightPx = 1600;
constexpr unsigned kMaxTouchSlots = 10U;

// Matches GaokunPenProtocol.h::PenCtrl::panelKind (0=even, 1=BOE, 2=CSOT).
enum class PanelPitchKind : uint8_t {
    Even = 0U,
    Boe  = 1U,
    Csot = 2U,
};

// Mirrors panel-himax-hx83121a.c:818-850 & GaokunDsiProbe::classifyPanelVendor():
// GPIO102 (id0) = 0, GPIO91 (id1) = 1 -> BOE (W273AS1300/1310)
// GPIO102 (id0) = 0, GPIO91 (id1) = 0 -> CSOT (W273AS2700/2710)
// Otherwise -> Even (fail-safe uniform linear identity).
inline PanelPitchKind classifyPanelPitch(uint8_t id0, uint8_t id1) {
    if (id0 == 0U && id1 == 1U) return PanelPitchKind::Boe;
    if (id0 == 0U && id1 == 0U) return PanelPitchKind::Csot;
    return PanelPitchKind::Even;
}

inline const char *panelPitchName(PanelPitchKind kind) {
    switch (kind) {
        case PanelPitchKind::Boe:  return "boe";
        case PanelPitchKind::Csot: return "csot";
        default:                   return "even";
    }
}

// Exact integer piecewise-linear Dim1 (60-column horizontal) pitch remap on
// landscape pixel coordinate x in [0..2559].
// Identity: 2560 * 3 == 7680 == 60 * 128, so u = x * 3 represents column * 128
// with zero truncation error. Breakpoints col=10 (u=1280) and col=50 (u=6400)
// are palindrome-symmetric around center col=30 (x=1280 -> 1280 exact, 0 px
// shift), so this remap commutes with the horizontal panel flip (2559 - x).
inline int32_t remapFingerPitchX(int32_t x, PanelPitchKind kind) {
    if (x < 0) x = 0;
    else if (x >= kPanelWidthPx) x = kPanelWidthPx - 1;
    if (kind == PanelPitchKind::Even) return x;

    const int64_t p0 = (kind == PanelPitchKind::Csot) ? 126LL : 132LL;
    const int64_t p1 = (kind == PanelPitchKind::Csot) ? 129LL : 126LL;
    constexpr int64_t kEdgeU    = 10LL * 128LL; // 1280 (col 10)
    constexpr int64_t kMidSpanU = 40LL * 128LL; // 5120 (cols 10..50)
    constexpr int64_t kMidEndU  = 50LL * 128LL; // 6400 (col 50)

    const int64_t u = int64_t(x) * 3LL;
    int64_t mapped128 = 0;
    if (u <= kEdgeU) {
        mapped128 = u * p0;
    } else if (u <= kMidEndU) {
        mapped128 = kEdgeU * p0 + (u - kEdgeU) * p1;
    } else {
        mapped128 = kEdgeU * p0 + kMidSpanU * p1 + (u - kMidEndU) * p0;
    }
    int32_t out = int32_t((mapped128 + 192LL) / 384LL);
    if (out < 0) out = 0;
    else if (out >= kPanelWidthPx) out = kPanelWidthPx - 1;
    return out;
}

// Single-word atomic packing for lock-free GaokunPen -> GaokunTouch pose handoff.
// Bits [11:0]  = stylusX    [0..2559]  (landscape display px)
// Bits [22:12] = stylusY    [0..1599]  (landscape display px)
// Bits [31:24] = palmTiltX  [-90..+90] (deg, +X = pen barrel leans right toward palm)
// Bits [39:32] = palmTiltY  [-90..+90] (deg, +Y = pen barrel leans down  toward palm)
// Bit  40      = poseValid
// Bit  41      = tipDown
constexpr uint64_t kPoseBitValid   = 1ULL << 40;
constexpr uint64_t kPoseBitTipDown = 1ULL << 41;

inline int32_t clampDeg90(int32_t v) {
    return v < -90 ? -90 : (v > 90 ? 90 : v);
}

inline uint64_t packStylusPose(int32_t x, int32_t y, int32_t palmTiltX, int32_t palmTiltY,
                               bool poseValid, bool tipDown) {
    if (x < 0) x = 0;
    else if (x >= kPanelWidthPx) x = kPanelWidthPx - 1;
    if (y < 0) y = 0;
    else if (y >= kPanelHeightPx) y = kPanelHeightPx - 1;
    const uint8_t tx = static_cast<uint8_t>(static_cast<int8_t>(clampDeg90(palmTiltX)));
    const uint8_t ty = static_cast<uint8_t>(static_cast<int8_t>(clampDeg90(palmTiltY)));
    return (uint64_t(x) & 0xfffULL) |
           ((uint64_t(y) & 0x7ffULL) << 12) |
           (uint64_t(tx) << 24) |
           (uint64_t(ty) << 32) |
           (poseValid ? kPoseBitValid : 0ULL) |
           (tipDown ? kPoseBitTipDown : 0ULL);
}

struct StylusPalmState {
    bool     enabled      = false;
    bool     poseValid    = false;
    bool     tipDown      = false;
    uint64_t sinceRangeMs = UINT64_MAX;
    uint64_t sinceTipMs   = UINT64_MAX;
    int32_t  stylusX      = 0;
    int32_t  stylusY      = 0;
    int32_t  palmTiltX    = 0; // +X points from pen tip toward barrel (writer's hand)
    int32_t  palmTiltY    = 0; // +Y points from pen tip toward barrel (writer's hand)
};

inline void unpackStylusPose(uint64_t packed, StylusPalmState &out) {
    out.stylusX   = int32_t(packed & 0xfffULL);
    out.stylusY   = int32_t((packed >> 12) & 0x7ffULL);
    out.palmTiltX = int32_t(static_cast<int8_t>((packed >> 24) & 0xffU));
    out.palmTiltY = int32_t(static_cast<int8_t>((packed >> 32) & 0xffU));
    out.poseValid = (packed & kPoseBitValid) != 0ULL;
    out.tipDown   = (packed & kPoseBitTipDown) != 0ULL;
}

// Exact floor integer sqrt for 64-bit unsigned inputs (zero FP/NEON).
inline uint32_t isqrtU64(uint64_t x) {
    uint64_t res = 0ULL;
    uint64_t bit = 1ULL << 62;
    while (bit > x) bit >>= 2;
    while (bit != 0ULL) {
        if (x >= res + bit) {
            x -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return uint32_t(res);
}

// Exact port of EGoTouchRev StylusAft.cpp:109-121 StylusAft_InFanArea():
// Intersection of two disks in landscape display pixels (2560x1600):
//   Disk 1 (tip):    center (sx, sy),                         R1 = max(7 * L, 800)
//   Disk 2 (barrel): center (sx + 30*txDeg, sy + 30*tyDeg),   R2 = max(5 * L, 566)
// where L = floor(sqrt((6*txDeg)^2 + (6*tyDeg)^2)).
// Projects a lune/fan rejection cone in the direction the pen barrel leans
// (toward the writer's palm) while leaving the opposite non-writing side open.
inline bool inFanArea(int32_t x, int32_t y, int32_t sx, int32_t sy,
                      int32_t palmTiltX, int32_t palmTiltY) {
    constexpr int64_t kTiltScale     = 6LL;
    constexpr int64_t kFarTiltScale  = 30LL;
    constexpr uint32_t kNearTiltMult = 7U;
    constexpr uint32_t kFarTiltMult  = 5U;
    constexpr uint32_t kNearMinR     = 800U;
    constexpr uint32_t kFarMinR      = 566U; // 0x236

    const int64_t tx = int64_t(clampDeg90(palmTiltX)) * kTiltScale;
    const int64_t ty = int64_t(clampDeg90(palmTiltY)) * kTiltScale;
    const uint32_t tilt = isqrtU64(uint64_t(tx * tx + ty * ty));

    uint32_t nearR = tilt * kNearTiltMult;
    if (nearR < kNearMinR) nearR = kNearMinR;
    uint32_t farR = tilt * kFarTiltMult;
    if (farR < kFarMinR) farR = kFarMinR;

    const int64_t farX = int64_t(sx) + int64_t(clampDeg90(palmTiltX)) * kFarTiltScale;
    const int64_t farY = int64_t(sy) + int64_t(clampDeg90(palmTiltY)) * kFarTiltScale;

    const int64_t dx1 = int64_t(x) - int64_t(sx);
    const int64_t dy1 = int64_t(y) - int64_t(sy);
    const int64_t dx2 = int64_t(x) - farX;
    const int64_t dy2 = int64_t(y) - farY;

    const uint64_t d1Sq = uint64_t(dx1 * dx1 + dy1 * dy1);
    const uint64_t d2Sq = uint64_t(dx2 * dx2 + dy2 * dy2);
    // Exact equivalence: floor(sqrt(dSq)) < R  <=>  dSq < R*R (for integer R > 0).
    return d1Sq < uint64_t(nearR) * uint64_t(nearR) &&
           d2Sq < uint64_t(farR) * uint64_t(farR);
}

// Stylus-aware directional palm rejection filter:
//  - Tier 1 (200 ms full withdraw): active tip-down writing, within 200 ms of
//    tip lift, or pose-less proximity fallback within 200 ms.
//  - Tier 2 (800 ms directional InFanArea): while pen hovers or within 800 ms
//    of hover/writing with valid pose, rejects contacts inside the tilt-projected
//    fan cone (sticky until that contact lifts, unless it deliberately moved
//    > ~12.2 mm from its start), while allowing non-writing hand gestures
//    (pinch, scroll, tap) outside the cone!
struct StylusPalmFilter {
    static constexpr uint64_t kFullWithdrawMs = 200ULL;
    static constexpr uint64_t kFanWindowMs    = 800ULL;
    // StylusAft.cpp kMovedFar = 150 mm^2 at ~9.45 px/mm (2560px / 271mm) -> ~13400 px^2 (~116 px).
    static constexpr uint64_t kMovedFarSqPx   = 13400ULL;

    struct SlotState {
        bool     active      = false;
        bool     withdrawn   = false;
        int32_t  startX      = 0;
        int32_t  startY      = 0;
        uint64_t maxSqDistPx = 0ULL;
    };

    SlotState slots[kMaxTouchSlots]{};
    uint32_t  fullRejects      = 0U;
    uint32_t  fanRejects       = 0U;
    uint32_t  passedOutsideFan = 0U;

    void reset() {
        for (unsigned s = 0U; s < kMaxTouchSlots; ++s) slots[s] = SlotState{};
    }

    struct Result {
        bool fullWithdraw   = false;
        bool anyFanRejected = false;
    };

    Result evaluate(const StylusPalmState &st,
                    const int32_t *ids, const int32_t *xs, const int32_t *ys,
                    const bool *alreadyPalm, unsigned count,
                    bool rejectedOut[kMaxTouchSlots]) {
        bool seen[kMaxTouchSlots]{};
        const unsigned n = count > kMaxTouchSlots ? kMaxTouchSlots : count;
        for (unsigned i = 0U; i < n; ++i) {
            rejectedOut[i] = false;
            if (ids[i] < 1 || ids[i] > int32_t(kMaxTouchSlots)) continue;
            const unsigned s = unsigned(ids[i] - 1);
            seen[s] = true;
            auto &slot = slots[s];
            if (!slot.active) {
                slot.active = true;
                slot.withdrawn = false;
                slot.startX = xs[i];
                slot.startY = ys[i];
                slot.maxSqDistPx = 0ULL;
            } else {
                const int64_t dx = int64_t(xs[i]) - int64_t(slot.startX);
                const int64_t dy = int64_t(ys[i]) - int64_t(slot.startY);
                const uint64_t dSq = uint64_t(dx * dx + dy * dy);
                if (dSq > slot.maxSqDistPx) slot.maxSqDistPx = dSq;
            }
        }
        for (unsigned s = 0U; s < kMaxTouchSlots; ++s) {
            if (!seen[s]) slots[s] = SlotState{};
        }

        Result res{};
        if (!st.enabled) return res;

        const bool fullWithdraw =
            st.tipDown ||
            (st.sinceTipMs < kFullWithdrawMs) ||
            (!st.poseValid && st.sinceRangeMs < kFullWithdrawMs);
        const bool fanActive = st.poseValid && (st.sinceRangeMs < kFanWindowMs);

        res.fullWithdraw = fullWithdraw;
        if (fullWithdraw && n > 0U) ++fullRejects;

        for (unsigned i = 0U; i < n; ++i) {
            if (alreadyPalm && alreadyPalm[i]) continue;
            if (ids[i] < 1 || ids[i] > int32_t(kMaxTouchSlots)) {
                if (fullWithdraw) rejectedOut[i] = true;
                continue;
            }
            auto &slot = slots[unsigned(ids[i] - 1)];
            // Even during Tier 1 (active writing), latch sticky withdrawal on
            // stationary contacts inside the fan cone so lifting the pen does
            // not leak a resting wrist into a phantom tap once 200 ms elapses.
            if (fanActive && !slot.withdrawn && slot.maxSqDistPx <= kMovedFarSqPx) {
                if (inFanArea(xs[i], ys[i], st.stylusX, st.stylusY, st.palmTiltX, st.palmTiltY)) {
                    slot.withdrawn = true;
                }
            }
            if (fullWithdraw) {
                rejectedOut[i] = true;
            } else if (slot.withdrawn) {
                rejectedOut[i] = true;
                res.anyFanRejected = true;
                ++fanRejects;
            } else if (fanActive) {
                ++passedOutsideFan;
            }
        }
        return res;
    }
};

} // namespace touch_opt
} // namespace gaokun
