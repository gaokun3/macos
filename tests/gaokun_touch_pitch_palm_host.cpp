// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for GaokunTouchPitchPalm.h:
//   - CSOT (W273AS2700/2710) & BOE (W273AS1300/1310) Dim1 60-col pitch remap
//     verified pixel-by-pixel against TSAPrmt.dll floating-point tables
//   - Lock-free 64-bit StylusPose packing/unpacking
//   - EGoTouchRev StylusAft dual-circle InFanArea geometry (R/L-hand + vertical)
//   - 200 ms full withdraw + 800 ms directional fan-cone + sticky lift + moved-far
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

#include "Himax/GaokunTouchPitchPalm.h"
#include "GaokunPenSolver.h"

namespace {

using namespace gaokun::touch_opt;

double referenceDim1PitchPx(int x, PanelPitchKind kind) {
    if (kind == PanelPitchKind::Even) return double(x);
    const double p0 = (kind == PanelPitchKind::Csot) ? (126.0 / 128.0) : (132.0 / 128.0);
    const double p1 = (kind == PanelPitchKind::Csot) ? (129.0 / 128.0) : (126.0 / 128.0);
    double table[61]{};
    table[0] = 0.0;
    for (int k = 0; k < 60; ++k) {
        const double step = (k < 10 || k >= 50) ? p0 : p1;
        table[k + 1] = table[k] + step;
    }
    assert(fabs(table[30] - 30.0) < 1e-12);
    assert(fabs(table[60] - 60.0) < 1e-12);

    const double col = double(x) * 60.0 / 2560.0;
    int cell = int(col);
    if (cell >= 60) cell = 59;
    const double frac = col - double(cell);
    const double mappedCol = table[cell] * (1.0 - frac) + table[cell + 1] * frac;
    return mappedCol * 2560.0 / 60.0;
}

void testPanelPitchClassificationAndRemap() {
    assert(classifyPanelPitch(0, 0) == PanelPitchKind::Csot);
    assert(classifyPanelPitch(0, 1) == PanelPitchKind::Boe);
    assert(classifyPanelPitch(1, 0) == PanelPitchKind::Even);
    assert(classifyPanelPitch(1, 1) == PanelPitchKind::Even);

    // Out-of-bounds clamping.
    assert(remapFingerPitchX(-100, PanelPitchKind::Even) == 0);
    assert(remapFingerPitchX(9999, PanelPitchKind::Even) == 2559);
    assert(remapFingerPitchX(-1, PanelPitchKind::Csot) == 0);
    assert(remapFingerPitchX(2600, PanelPitchKind::Boe) == 2559);

    const PanelPitchKind kinds[] = {PanelPitchKind::Even, PanelPitchKind::Boe, PanelPitchKind::Csot};
    for (PanelPitchKind kind : kinds) {
        int32_t prev = -1;
        for (int x = 0; x < 2560; ++x) {
            const int32_t got = remapFingerPitchX(x, kind);
            assert(got >= 0 && got <= 2559);
            assert(got >= prev); // strictly non-decreasing
            prev = got;

            const double ref = referenceDim1PitchPx(x, kind);
            double refClamped = ref < 0.0 ? 0.0 : (ref > 2559.0 ? 2559.0 : ref);
            assert(fabs(double(got) - refClamped) <= 0.5001);

            if (kind == PanelPitchKind::Even) {
                assert(got == x);
            }
        }
        // Endpoints & exact zero-shift center linearity!
        assert(remapFingerPitchX(0, kind) == 0);
        assert(remapFingerPitchX(1280, kind) == 1280);
        assert(remapFingerPitchX(2559, kind) == 2559);

        // Palindrome symmetry: remap commutes with 2559 - x flip (within 1 px rounding).
        for (int x = 0; x < 2560; ++x) {
            const int32_t a = remapFingerPitchX(x, kind);
            const int32_t b = 2559 - remapFingerPitchX(2559 - x, kind);
            assert(abs(a - b) <= 1);
        }
    }

    // Verify exact col-10 (x=427) and col-50 (x=2133) factory edge offsets!
    assert(remapFingerPitchX(427, PanelPitchKind::Csot) == 420);  // -7 px (-6.67 px)
    assert(remapFingerPitchX(2133, PanelPitchKind::Csot) == 2140); // +7 px (+6.67 px)
    assert(remapFingerPitchX(427, PanelPitchKind::Boe) == 440);   // +13 px (+13.33 px)
    assert(remapFingerPitchX(2133, PanelPitchKind::Boe) == 2120); // -13 px (-13.33 px)

    // Cross-check parity with GaokunPenSolver.h::colPitchMap at integer columns 0..59.
    for (unsigned pk = 0; pk <= 2; ++pk) {
        const auto kind = static_cast<PanelPitchKind>(pk);
        for (int col = 0; col < 60; ++col) {
            const int x = (col * 2560 + 30) / 60;
            const int penMappedCol = ego_pen::solver::colPitchMap(col * ego_pen::solver::kUnit, pk);
            const int penPx = int((int64_t(penMappedCol) * 2560LL + (60LL * 1024LL) / 2) / (60LL * 1024LL));
            const int fingerPx = remapFingerPitchX(x, kind);
            assert(abs(fingerPx - penPx) <= 1);
        }
    }
}

void testStylusPosePacking() {
    StylusPalmState st{};
    const uint64_t p = packStylusPose(1923, 1147, -42, 67, true, true);
    unpackStylusPose(p, st);
    assert(st.stylusX == 1923 && st.stylusY == 1147);
    assert(st.palmTiltX == -42 && st.palmTiltY == 67);
    assert(st.poseValid && st.tipDown);

    // Clearing tipDown preserves pose & tilt for post-hover 800 ms fan cone.
    unpackStylusPose(p & ~kPoseBitTipDown, st);
    assert(st.stylusX == 1923 && st.stylusY == 1147);
    assert(st.palmTiltX == -42 && st.palmTiltY == 67);
    assert(st.poseValid && !st.tipDown);

    // Clamping extremes.
    const uint64_t c = packStylusPose(-50, 9999, -120, 120, true, false);
    unpackStylusPose(c, st);
    assert(st.stylusX == 0 && st.stylusY == 1599);
    assert(st.palmTiltX == -90 && st.palmTiltY == 90);
    assert(st.poseValid && !st.tipDown);
}

void testInFanAreaGeometry() {
    // 1. Vertical pen (tilt 0,0): symmetric circle of radius farR = 566 px around tip.
    assert(inFanArea(1280, 800, 1280, 800, 0, 0));
    assert(inFanArea(1280 + 565, 800, 1280, 800, 0, 0));
    assert(!inFanArea(1280 + 566, 800, 1280, 800, 0, 0));
    assert(inFanArea(1280 - 565, 800, 1280, 800, 0, 0));
    assert(!inFanArea(1280 - 566, 800, 1280, 800, 0, 0));

    // 2. Right-handed writer at (1280, 800), barrel leaning bottom-right (+35, +25):
    //    tx=210, ty=150 -> L=258 -> nearR=1806, farR=1290, far=(2330, 1550).
    //    Writing palm resting bottom-right at (1850, 1200) MUST be inside fan!
    assert(inFanArea(1850, 1200, 1280, 800, 35, 25));
    //    Non-writing left hand on left side at (500, 800) MUST be OUTSIDE fan!
    assert(!inFanArea(500, 800, 1280, 800, 35, 25));
    assert(!inFanArea(800, 400, 1280, 800, 35, 25));

    // 3. Left-handed writer at (1280, 800), barrel leaning bottom-left (-35, +25):
    //    Writing palm resting bottom-left at (710, 1200) MUST be inside fan!
    assert(inFanArea(710, 1200, 1280, 800, -35, 25));
    //    Non-writing right hand at (2060, 800) MUST be OUTSIDE fan!
    assert(!inFanArea(2060, 800, 1280, 800, -35, 25));

    // 4. Extreme tilt (+90, +90) and corners: no integer overflow!
    assert(inFanArea(2559, 1599, 2000, 1200, 90, 90));
    assert(!inFanArea(0, 0, 2000, 1200, 90, 90));
}

void testStylusPalmFilterStateMachine() {
    StylusPalmFilter f{};
    bool rej[kMaxTouchSlots]{};

    // 1. Disabled -> passes everything.
    StylusPalmState st{};
    int32_t ids[2] = {1, 2};
    int32_t xs[2]  = {500, 1850};
    int32_t ys[2]  = {800, 1200};
    bool palms[2]  = {false, false};
    auto r = f.evaluate(st, ids, xs, ys, palms, 2, rej);
    assert(!r.fullWithdraw && !r.anyFanRejected && !rej[0] && !rej[1]);

    // 2. Pen hovering right-handed (+35, +25) at (1280, 800):
    //    Left hand (id=1 at 500,800) PASSES; right resting palm (id=2 at 1850,1200) REJECTED!
    st.enabled = true;
    st.poseValid = true;
    st.tipDown = false;
    st.sinceRangeMs = 10ULL;
    st.sinceTipMs = 1000ULL;
    st.stylusX = 1280;
    st.stylusY = 800;
    st.palmTiltX = 35;
    st.palmTiltY = 25;
    r = f.evaluate(st, ids, xs, ys, palms, 2, rej);
    assert(!r.fullWithdraw && r.anyFanRejected);
    assert(!rej[0] && rej[1]); // id=1 non-writing passes; id=2 palm rejected!
    assert(f.fanRejects == 1U && f.passedOutsideFan == 1U);

    // 3. Pen leaves (> 800 ms): id=2 stays STICKY withdrawn until it physically lifts,
    //    preventing a phantom tap from the resting wrist!
    st.sinceRangeMs = 1200ULL;
    r = f.evaluate(st, ids, xs, ys, palms, 2, rej);
    assert(!r.fullWithdraw && r.anyFanRejected);
    assert(!rej[0] && rej[1]);

    // 4. Palm (id=2) lifts, then new finger reuses id=2 -> passes cleanly!
    r = f.evaluate(st, ids, xs, ys, palms, 1, rej); // only id=1 present -> slot 2 cleared!
    assert(!r.fullWithdraw && !r.anyFanRejected && !rej[0]);
    r = f.evaluate(st, ids, xs, ys, palms, 2, rej); // id=2 lands fresh outside window
    assert(!r.fullWithdraw && !r.anyFanRejected && !rej[0] && !rej[1]);

    // 5. Active writing (tipDown=true) -> Tier 1 full withdraw rejects ALL contacts,
    //    AND latches sticky withdrawal on id=2 inside fan (not id=1 outside fan)!
    f.reset();
    st.tipDown = true;
    st.sinceRangeMs = 0ULL;
    st.sinceTipMs = 0ULL;
    r = f.evaluate(st, ids, xs, ys, palms, 2, rej);
    assert(r.fullWithdraw && rej[0] && rej[1]);

    // Still inside 200 ms post-tip withdraw (199 ms) -> still full withdraw.
    st.tipDown = false;
    st.sinceRangeMs = 199ULL;
    st.sinceTipMs = 199ULL;
    r = f.evaluate(st, ids, xs, ys, palms, 2, rej);
    assert(r.fullWithdraw && rej[0] && rej[1]);

    // At exactly 200 ms -> transitions to Tier 2 directional fan (200..800 ms):
    // id=1 (left hand outside fan) IMMEDIATELY resumes; id=2 (resting wrist inside fan) stays blocked!
    st.sinceRangeMs = 200ULL;
    st.sinceTipMs = 200ULL;
    r = f.evaluate(st, ids, xs, ys, palms, 2, rej);
    assert(!r.fullWithdraw && r.anyFanRejected);
    assert(!rej[0] && rej[1]);

    // 6. Moved-far guard: finger starting outside fan and dragging > 116 px into fan
    //    is NOT killed mid-drag!
    f.reset();
    st.tipDown = false;
    st.sinceRangeMs = 50ULL;
    st.sinceTipMs = 1000ULL;
    int32_t dragId[1] = {3};
    int32_t dragX[1]  = {1000}; // outside fan of (1280,800,+35,+25)? Let's use (400, 800)!
    int32_t dragY[1]  = {800};
    bool dragPalm[1]  = {false};
    dragX[0] = 400;
    r = f.evaluate(st, dragId, dragX, dragY, dragPalm, 1, rej);
    assert(!r.fullWithdraw && !r.anyFanRejected && !rej[0]);
    dragX[0] = 1700; // dragged 1300 px (> 116 px) into fan area!
    dragY[0] = 1100;
    assert(inFanArea(dragX[0], dragY[0], st.stylusX, st.stylusY, st.palmTiltX, st.palmTiltY));
    r = f.evaluate(st, dragId, dragX, dragY, dragPalm, 1, rej);
    assert(!r.fullWithdraw && !r.anyFanRejected && !rej[0]); // deliberate drag preserved!

    // 7. Pose-less fallback (e.g. USB pressure arrived before SPI20 pose):
    //    Full withdraw < 200 ms, then resumes cleanly at >= 200 ms.
    f.reset();
    st = {};
    st.enabled = true;
    st.poseValid = false;
    st.sinceRangeMs = 50ULL;
    r = f.evaluate(st, ids, xs, ys, palms, 1, rej);
    assert(r.fullWithdraw && rej[0]);
    st.sinceRangeMs = 200ULL;
    r = f.evaluate(st, ids, xs, ys, palms, 1, rej);
    assert(!r.fullWithdraw && !r.anyFanRejected && !rej[0]);
}

} // namespace

int main() {
    testPanelPitchClassificationAndRemap();
    testStylusPosePacking();
    testInFanAreaGeometry();
    testStylusPalmFilterStateMachine();
    puts("PASS gaokun_touch_pitch_palm_host (CSOT/BOE Dim1 pitch, 64-bit pose, InFanArea R/L, 200ms/800ms StylusPalmFilter)");
    return 0;
}
