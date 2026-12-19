// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stdint.h>

namespace gaokun::himax {

// Grounded in gaokun3/linux (dev @ fc0dc32e1):
//   - arch/arm64/boot/dts/qcom/sc8280xp-huawei-gaokun3.dts (&spi6 touchscreen@0)
//   - drivers/input/touchscreen/hx-algo.c (commits b538d8874, 8ba909d94, fafd4f3b6, fff3f6b05)
//
// Pure integer / fixed-point (zero floating-point) coordinate transform,
// tap-lock anchor, and per-track One Euro filter suitable for XNU kernel space.

constexpr int32_t kPanelSizeX = 2560;
constexpr int32_t kPanelSizeY = 1600;

constexpr int32_t kDefaultFilterHz = 120;
constexpr int64_t kFilterMaxMHz = 10000000LL;

struct FilterConfig {
    int32_t rateHz;           // Nominal touch report rate (120 Hz on HX83121A SPI)
    int32_t minCutoffMHz;     // Minimum cutoff in mHz (0 disables filter; default 1000)
    int32_t beta;             // Speed slope coefficient (default 15)
    int32_t dCutoffMHz;       // Derivative cutoff in mHz (default 30000)
    int32_t tapRadius;        // Anchor lock radius in panel units (0 disables; default 20)
    int32_t tapHardRadius;    // Hard release radius during lift-off collapse (default 60)
    int32_t tapFallPct;       // Signal % of peak below which lift-off guard applies (default 60)
};

constexpr FilterConfig kGaokun3Defaults = {
    kDefaultFilterHz,
    1000,
    15,
    30000,
    20,
    60,
    60,
};

struct Point {
    int32_t x;
    int32_t y;
};

constexpr int32_t clampI32(int32_t v, int32_t lo, int32_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

constexpr int64_t clampI64(int64_t v, int64_t lo, int64_t hi) {
    return (v < lo) ? lo : ((v > hi) ? hi : v);
}

// Exact integer square root of a 64-bit unsigned integer (no FPU / libm).
inline uint32_t isqrt64(uint64_t n) {
    uint64_t res = 0ULL;
    uint64_t bit = 1ULL << 62;
    while (bit > n) {
        bit >>= 2;
    }
    while (bit != 0ULL) {
        if (n >= res + bit) {
            n -= res + bit;
            res = (res >> 1) + bit;
        } else {
            res >>= 1;
        }
        bit >>= 2;
    }
    return static_cast<uint32_t>(res);
}

// Huawei MateBook E Go HX83121A DTS transform:
//   touchscreen-size-x = 2560, touchscreen-size-y = 1600
//   touchscreen-inverted-x + touchscreen-swapped-x-y
// Note from gaokun3.dts: invert MUST happen before swap (non-commutative).
inline Point transformPanelPoint(int32_t rawX, int32_t rawY,
                                 int32_t sizeX = kPanelSizeX,
                                 int32_t sizeY = kPanelSizeY,
                                 bool invertX = true,
                                 bool swapXY = true) {
    if (sizeX <= 0 || sizeY <= 0) {
        return {0, 0};
    }
    int32_t x = clampI32(rawX, 0, sizeX - 1);
    int32_t y = clampI32(rawY, 0, sizeY - 1);
    if (invertX) {
        x = (sizeX - 1) - x;
    }
    if (swapXY) {
        const int32_t tmp = x;
        x = y;
        y = tmp;
    }
    return {x, y};
}

// First-order low-pass alpha in Q16: w / (1 + w), where w = 2*pi*f / rate.
// 2*pi * 1000 ~= 6283.
inline uint32_t oneEuroAlphaQ16(int64_t cutoffMHz, int32_t rateHz) {
    if (cutoffMHz <= 0 || rateHz <= 0) {
        return 0U;
    }
    const uint64_t clamped = static_cast<uint64_t>(clampI64(cutoffMHz, 0LL, kFilterMaxMHz));
    const uint64_t w = clamped * 6283ULL;
    const uint64_t denom = w + static_cast<uint64_t>(rateHz) * 1000000ULL;
    return static_cast<uint32_t>((w << 16) / denom);
}

struct TrackFilter {
    bool active;
    bool tapLocked;
    int32_t anchorX;
    int32_t anchorY;
    int32_t peakSignal;
    int32_t fxQ8;    // Filtered X in Q8
    int32_t fyQ8;    // Filtered Y in Q8
    int32_t fvx;     // Filtered velocity X (panel units / sec)
    int32_t fvy;     // Filtered velocity Y (panel units / sec)

    void reset() {
        active = false;
        tapLocked = false;
        anchorX = 0;
        anchorY = 0;
        peakSignal = 0;
        fxQ8 = 0;
        fyQ8 = 0;
        fvx = 0;
        fvy = 0;
    }

    // Touch-down starts exactly on the measured point (zero initial lag).
    Point begin(int32_t x, int32_t y, int32_t signal, const FilterConfig &cfg) {
        active = true;
        tapLocked = (cfg.tapRadius > 0);
        anchorX = x;
        anchorY = y;
        peakSignal = (signal > 0) ? signal : 0;
        fxQ8 = x << 8;
        fyQ8 = y << 8;
        fvx = 0;
        fvy = 0;
        return {x, y};
    }

    // Subsequent touch frame update: applies tap-lock guard and One Euro filter.
    Point update(int32_t x, int32_t y, int32_t signal, const FilterConfig &cfg) {
        if (!active) {
            return begin(x, y, signal, cfg);
        }
        if (signal > peakSignal) {
            peakSignal = signal;
        }

        if (tapLocked) {
            const int64_t dx = static_cast<int64_t>(x) - static_cast<int64_t>(anchorX);
            const int64_t dy = static_cast<int64_t>(y) - static_cast<int64_t>(anchorY);
            const uint64_t dist2 = static_cast<uint64_t>(dx * dx + dy * dy);

            // During finger lift-off, capacitive signal collapses and centroid can jump;
            // require tapHardRadius to release while signal is below tapFallPct% of peak.
            const bool collapsing = (peakSignal > 0 && cfg.tapFallPct > 0 &&
                                     static_cast<int64_t>(signal) * 100LL <
                                         static_cast<int64_t>(peakSignal) * cfg.tapFallPct);
            const int32_t effRadius = (collapsing && cfg.tapHardRadius > cfg.tapRadius)
                                          ? cfg.tapHardRadius
                                          : cfg.tapRadius;
            const uint64_t thresh2 = static_cast<uint64_t>(effRadius) *
                                     static_cast<uint64_t>(effRadius);
            if (dist2 <= thresh2) {
                return {anchorX, anchorY};
            }
            // Released from tap lock: snap filter to current contact to avoid lag spike.
            tapLocked = false;
            fxQ8 = x << 8;
            fyQ8 = y << 8;
            fvx = static_cast<int32_t>(dx * cfg.rateHz);
            fvy = static_cast<int32_t>(dy * cfg.rateHz);
            return {x, y};
        }

        if (cfg.minCutoffMHz <= 0 || cfg.rateHz <= 0) {
            fxQ8 = x << 8;
            fyQ8 = y << 8;
            fvx = 0;
            fvy = 0;
            return {x, y};
        }

        const int32_t exQ8 = (x << 8) - fxQ8;
        const int32_t eyQ8 = (y << 8) - fyQ8;

        const uint32_t aDeriv = oneEuroAlphaQ16(cfg.dCutoffMHz, cfg.rateHz);
        const int64_t instVx = (static_cast<int64_t>(exQ8) * cfg.rateHz) >> 8;
        const int64_t instVy = (static_cast<int64_t>(eyQ8) * cfg.rateHz) >> 8;
        fvx += static_cast<int32_t>((static_cast<int64_t>(aDeriv) * (instVx - fvx)) >> 16);
        fvy += static_cast<int32_t>((static_cast<int64_t>(aDeriv) * (instVy - fvy)) >> 16);

        const uint64_t speed2 = static_cast<uint64_t>(static_cast<int64_t>(fvx) * fvx +
                                                      static_cast<int64_t>(fvy) * fvy);
        const uint32_t speed = isqrt64(speed2);
        const int64_t beta = (cfg.beta > 0) ? cfg.beta : 0;
        const int64_t cutoffMHz = static_cast<int64_t>(cfg.minCutoffMHz) +
                                  beta * static_cast<int64_t>(speed);
        const uint32_t aPos = oneEuroAlphaQ16(cutoffMHz, cfg.rateHz);

        fxQ8 += static_cast<int32_t>((static_cast<int64_t>(aPos) * exQ8 + (1LL << 15)) >> 16);
        fyQ8 += static_cast<int32_t>((static_cast<int64_t>(aPos) * eyQ8 + (1LL << 15)) >> 16);
        return {(fxQ8 + 128) >> 8, (fyQ8 + 128) >> 8};
    }
};

} // namespace gaokun::himax
