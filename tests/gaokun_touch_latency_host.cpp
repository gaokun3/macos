// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for touch first-tap / edge-tap latency invariants:
//   - gk_hx_starting() wakes immediately on active debouncing tracks (not only after debounce==0)
//   - gk_hx_decode() avoids stacking track_start_debounce on top of debounce_base (age >= start)
//   - single-frame noise spikes (weak or strong) and palms remain rejected
//   - SpiReportPace keeps 120 Hz warm cadence across interactive pauses and never wipes 60 Hz edges
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "Himax/GaokunSpiRetry.h"
#include "Himax/HimaxFrame.h"
#include "hx-algo.h"

namespace {

// Deterministic mock implementation of hx-algo hooks driven by HimaxFrame.c.
struct MockScenario {
    int mode = 0; // 0=empty, 1=weak_edge_tap, 2=strong_tap, 3=single_frame_strong_spike, 4=palm_only
    unsigned frameIdx = 0;
};
MockScenario gScen{};

void makeValidFrame(uint16_t (&frame)[5132 / 2]) {
    memset(frame, 0, sizeof(frame));
    frame[0] = 0xa55aU;
    frame[2] = 0x0100U;
    uint32_t sum = 0U;
    for (unsigned i = 2U; i < 2U + HX_PIXELS + 128U; ++i) sum += frame[i];
    frame[1] = static_cast<uint16_t>(0U - sum);
}

} // namespace

extern "C" {

void hx_algo_init_defaults(struct hx_algo *a) {
    memset(a, 0, sizeof(*a));
    a->track_start_debounce = 2U;
}
void hx_preprocess_frame(struct hx_algo *, const u16 *) {}
void hx_detect_macro_zones(struct hx_algo *) {}
void hx_reject_palms(struct hx_algo *) {}
void hx_hand_update(struct hx_algo *) {}
void hx_detect_peaks(struct hx_algo *) {}
void hx_hand_filter(struct hx_algo *) {}
void hx_expand_and_resolve(struct hx_algo *, struct input_mt_pos *, int *n) { *n = 0; }

void hx_track_contacts(struct hx_algo *a, struct input_mt_pos *, int) {
    ++gScen.frameIdx;
    struct hx_track *t = &a->tracks[0];
    if (gScen.mode == 0) {
        memset(a->tracks, 0, sizeof(a->tracks));
        return;
    }
    if (gScen.mode == 1) {
        // Weak/top-edge Control Center tap: debounce_base=2 -> 1 -> 0 over 3 frames.
        if (gScen.frameIdx == 1U) {
            t->active = true; t->palm = false; t->debounce = 2U; t->age = 1U; t->x = 40; t->y = 1580;
        } else if (gScen.frameIdx == 2U) {
            t->debounce = 1U; t->age = 2U;
        } else {
            t->debounce = 0U; t->age = static_cast<u8>(gScen.frameIdx);
        }
    } else if (gScen.mode == 2) {
        // Strong center tap: debounce_strong sets debounce=0 immediately (age=1, then age=2).
        t->active = true; t->palm = false; t->debounce = 0U; t->age = static_cast<u8>(gScen.frameIdx);
        t->x = 1280; t->y = 800;
    } else if (gScen.mode == 3) {
        // Single-frame strong noise spike: present on frame 1, gone on frame 2.
        if (gScen.frameIdx == 1U) {
            t->active = true; t->palm = false; t->debounce = 0U; t->age = 1U; t->x = 500; t->y = 500;
        } else {
            memset(a->tracks, 0, sizeof(a->tracks));
        }
    } else if (gScen.mode == 4) {
        // Palm-only contact: never wakes starting-contact or counts as aged finger.
        t->active = true; t->palm = true; t->debounce = 0U; t->age = 5U; t->x = 1000; t->y = 800;
    }
}

int hx_count_stable_tracks(struct hx_algo *a) {
    int c = 0;
    for (unsigned i = 0; i < HIMAX_MAX_TOUCH; ++i) {
        if (a->tracks[i].active && !a->tracks[i].debounce) ++c;
    }
    return c;
}

void hx_track_report_pos(const struct hx_algo *, const struct hx_track *t, s32 *x, s32 *y) {
    *x = t->x;
    *y = t->y;
}

} // extern "C"

namespace {

void testWeakEdgeTapWakesImmediatelyAndReportsOnFrame3() {
    struct hx_algo algo{};
    uint16_t frame[5132 / 2];
    struct GkContact out[10]{};
    makeValidFrame(frame);

    gk_hx_begin(&algo);
    gScen = {1, 0};

    // Frame 1: debounce=2, age=1 -> not reported yet, MUST wake out of idle!
    assert(gk_hx_decode(&algo, frame, sizeof(frame), out) == 0);
    assert(gk_hx_starting(&algo) == true);

    // Frame 2: debounce=1, age=2 -> still debouncing, MUST stay out of idle!
    assert(gk_hx_decode(&algo, frame, sizeof(frame), out) == 0);
    assert(gk_hx_starting(&algo) == true);

    // Frame 3: debounce=0, age=3 >= track_start_debounce(2) -> reported immediately (NOT delayed to frame 4!)
    assert(gk_hx_decode(&algo, frame, sizeof(frame), out) == 1);
    assert(out[0].id == 1 && out[0].x == 2559 - 40 && out[0].y == 1599 - 1580 && !out[0].palm);
    assert(gk_hx_starting(&algo) == false); // touch_active is now true
}

void testStrongTapStillRequiresTwoFrames() {
    struct hx_algo algo{};
    uint16_t frame[5132 / 2];
    struct GkContact out[10]{};
    makeValidFrame(frame);

    gk_hx_begin(&algo);
    gScen = {2, 0};

    // Frame 1: debounce=0, age=1 < 2 -> suppressed, starting=true.
    assert(gk_hx_decode(&algo, frame, sizeof(frame), out) == 0);
    assert(gk_hx_starting(&algo) == true);

    // Frame 2: debounce=0, age=2 >= 2 -> reported on Frame 2.
    assert(gk_hx_decode(&algo, frame, sizeof(frame), out) == 1);
    assert(gk_hx_starting(&algo) == false);
}

void testSingleFrameNoiseRejected() {
    struct hx_algo algo{};
    uint16_t frame[5132 / 2];
    struct GkContact out[10]{};
    makeValidFrame(frame);

    gk_hx_begin(&algo);
    gScen = {3, 0};

    assert(gk_hx_decode(&algo, frame, sizeof(frame), out) == 0);
    assert(gk_hx_starting(&algo) == true);

    // Frame 2: noise vanished -> zero contacts, starting returns false immediately.
    assert(gk_hx_decode(&algo, frame, sizeof(frame), out) == 0);
    assert(gk_hx_starting(&algo) == false);
}

void testPalmDoesNotWakeStarting() {
    struct hx_algo algo{};
    uint16_t frame[5132 / 2];
    struct GkContact out[10]{};
    makeValidFrame(frame);

    gk_hx_begin(&algo);
    gScen = {4, 0};

    // Frame 1: palm has age=5, debounce=0 -> does not satisfy aged non-palm check.
    assert(gk_hx_decode(&algo, frame, sizeof(frame), out) == 0);
    // Still does not get stuck if palm disappears.
    gScen = {0, 0};
    assert(gk_hx_decode(&algo, frame, sizeof(frame), out) == 0);
    assert(gk_hx_starting(&algo) == false);
}

void testPaceWarmAndIdlePolicy() {
    gaokun::SpiReportPace pace{};
    assert(pace.isIdle(false, 0));
    assert(pace.idleSkipMs(120U) == 6U);
    assert(pace.idleWaitMs(120U) == 12U);
    assert(pace.idleSkipMs(60U) == 0U);
    assert(pace.idleWaitMs(60U) == 18U);
    assert(pace.idleSkipMs(0U) == 0U);
    assert(pace.idleWaitMs(0U) == 18U);

    // Touch activates 180-scan (~1.5 s @ 120 Hz) warm window.
    assert(pace.waitMs(true, 0) == 18U);
    assert(pace.warm == gaokun::SpiReportPace::kWarmScans);
    for (unsigned i = 0; i < gaokun::SpiReportPace::kWarmScans; ++i) {
        assert(!pace.isIdle(false, 0));
        assert(pace.waitMs(false, 0) == 18U);
    }
    assert(pace.isIdle(false, 0));
}

} // namespace

int main() {
    testWeakEdgeTapWakesImmediatelyAndReportsOnFrame3();
    testStrongTapStillRequiresTwoFrames();
    testSingleFrameNoiseRejected();
    testPalmDoesNotWakeStarting();
    testPaceWarmAndIdlePolicy();
    puts("PASS gaokun_touch_latency_host (debouncing wake, aged start, noise guard, 120/60Hz idle pace)");
    return 0;
}
