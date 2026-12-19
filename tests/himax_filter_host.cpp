// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/native/Himax/GaokunHimaxFilter.h"

#include <assert.h>
#include <stdio.h>
#include <stdlib.h>

using namespace gaokun::himax;

static void testTransformOrderAndClamp() {
    // Non-commutative check: invert X first (2559 - rawX), then swap X/Y.
    Point p = transformPanelPoint(0, 0);
    assert(p.x == 0 && p.y == 2559);

    Point p2 = transformPanelPoint(2559, 1599);
    assert(p2.x == 1599 && p2.y == 0);

    // Out-of-bounds clamp before invert & swap.
    Point clamped = transformPanelPoint(-50, 9999);
    assert(clamped.x == 1599 && clamped.y == 2559);

    Point mid = transformPanelPoint(100, 200);
    assert(mid.x == 200 && mid.y == 2459);
}

static void testAlphaAndSqrt() {
    assert(isqrt64(0ULL) == 0U);
    assert(isqrt64(1ULL) == 1U);
    assert(isqrt64(10000ULL) == 100U);
    assert(isqrt64(100000000ULL) == 10000U);

    const uint32_t aSlow = oneEuroAlphaQ16(1000, 120);
    const uint32_t aFast = oneEuroAlphaQ16(100000, 120);
    // Higher cutoff -> larger alpha (closer to 1.0 in Q16 = 65536).
    assert(aSlow > 0U && aSlow < 5000U);
    assert(aFast > aSlow && aFast < 65536U);
    assert(oneEuroAlphaQ16(0, 120) == 0U);
}

static void testTapLockAndLiftGuard() {
    TrackFilter tf{};
    tf.reset();

    // Touch-down at (500, 500) with strong signal 4000 -> zero lag.
    Point p = tf.begin(500, 500, 4000, kGaokun3Defaults);
    assert(p.x == 500 && p.y == 500 && tf.tapLocked);

    // Small wobble within tapRadius (20) stays anchored.
    p = tf.update(512, 508, 3900, kGaokun3Defaults);
    assert(p.x == 500 && p.y == 500 && tf.tapLocked);

    // Lift-off signal collapse (1200 < 60% of 4000) with 35-unit centroid jump:
    // exceeds tapRadius (20) but below tapHardRadius (60) -> must STAY locked!
    p = tf.update(535, 500, 1200, kGaokun3Defaults);
    assert(p.x == 500 && p.y == 500 && tf.tapLocked);

    // Real intentional drag with healthy signal (3800) beyond tapRadius -> releases & snaps.
    p = tf.update(530, 500, 3800, kGaokun3Defaults);
    assert(!tf.tapLocked && p.x == 530 && p.y == 500);
}

static void testOneEuroSlowSmoothVsFastFlick() {
    FilterConfig cfg = kGaokun3Defaults;
    cfg.tapRadius = 0; // Test pure One Euro response.

    // 1. Slow jitter (+/- 4 units around 1000) should be strongly damped.
    TrackFilter slow{};
    slow.reset();
    slow.begin(1000, 1000, 3000, cfg);
    int32_t maxDev = 0;
    for (int i = 0; i < 20; ++i) {
        const int32_t rawX = 1000 + ((i & 1) ? 4 : -4);
        Point out = slow.update(rawX, 1000, 3000, cfg);
        const int32_t dev = abs(out.x - 1000);
        if (dev > maxDev) {
            maxDev = dev;
        }
    }
    assert(maxDev <= 1);

    // 2. Fast flick (+80 units per frame at 120 Hz = 9600 units/s) should track closely.
    TrackFilter fast{};
    fast.reset();
    int32_t x = 100;
    fast.begin(x, 500, 3000, cfg);
    Point last{};
    for (int i = 0; i < 10; ++i) {
        x += 80;
        last = fast.update(x, 500, 3000, cfg);
    }
    // After 10 fast frames, lag must be much smaller than 1 frame (< 20 units vs 80/frame).
    assert(abs(x - last.x) < 20);
}

int main() {
    testTransformOrderAndClamp();
    testAlphaAndSqrt();
    testTapLockAndLiftGuard();
    testOneEuroSlowSmoothVsFastFlick();
    printf("PASS GaokunHimaxFilter Track C2: invert-then-swap, tap-lock lift guard & fixed-point One Euro\n");
    return 0;
}
