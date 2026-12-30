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
#include <vector>

#include "Himax/GaokunGeniFrame.h"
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

void testOfflineRecoveryBackoff() {
    gaokun::SpiOfflineRecovery r{};
    assert(r.nextBackoffMs() == 500U && r.attempts == 1U);
    assert(r.nextBackoffMs() == 1000U && r.attempts == 2U);
    assert(r.nextBackoffMs() == 2000U && r.attempts == 3U);
    assert(r.nextBackoffMs() == 4000U && r.attempts == 4U);
    assert(r.nextBackoffMs() == 5000U && r.attempts == 5U);
    assert(r.nextBackoffMs() == 5000U && r.attempts == 6U);
    r.reset();
    assert(r.attempts == 0U && r.nextBackoffMs() == 500U);

    gaokun::SpiResyncPolicy pol{};
    pol.useLinuxFrameLimit();
    for (unsigned i = 0; i < 5U; ++i) (void)pol.onSample(-1);
    assert(pol.resyncs == 1U);
    pol.reset();
    assert(pol.resyncs == 0U && pol.consecutiveFailures == 0U);
}

void testScanMailboxEnterIdleAndQuietChecks() {
    // 1. ScanMailbox::enterIdle() writes zeroed slots+ptr on first use, then valid 0x0a cmd + checksum.
    gaokun::geni_frame::ScanMailbox mb{};
    std::vector<uint32_t> writeAddrs;
    std::vector<std::vector<uint8_t>> writeData;
    unsigned readCount = 0U;
    auto doWrite = [&](uint32_t addr, const uint8_t *p, size_t len) -> bool {
        writeAddrs.push_back(addr);
        writeData.emplace_back(p, p + len);
        return true;
    };
    auto doRead = [&](uint32_t addr, uint8_t *p, size_t len) -> bool {
        assert(addr == 0x10007550U + 16U * mb.slot);
        assert(len == 16U);
        memset(p, 0, len);
        ++readCount;
        return true;
    };

    assert(mb.enterIdle(doWrite, doRead) == gaokun::geni_frame::ScanMailbox::Sent);
    assert(mb.initialized && !mb.failed && mb.slot == 1U && readCount == 1U);
    // 4 writes: slots zero (80 B), ptr zero (4 B), packet body (16 B), trigger header (4 B).
    assert(writeAddrs.size() == 4U);
    assert(writeAddrs[0] == 0x10007550U && writeData[0].size() == 80U);
    assert(writeAddrs[1] == 0x1000753cU && writeData[1].size() == 4U);
    assert(writeAddrs[2] == 0x10007550U && writeData[2].size() == 16U);
    assert(writeData[2][0] == 0x00U && writeData[2][1] == 0x00U &&
           writeData[2][2] == 0x0aU && writeData[2][3] == 0x00U && writeData[2][4] == 0x00U);
    // Verify 16-bit two's-complement checksum over full packet with 0xa8 0x8a header.
    uint8_t fullPkt[16];
    memcpy(fullPkt, writeData[2].data(), 16U);
    fullPkt[0] = writeData[3][0];
    fullPkt[1] = writeData[3][1];
    assert(fullPkt[0] == 0xa8U && fullPkt[1] == 0x8aU);
    uint32_t sum = 0U;
    for (unsigned i = 0; i < 16U; i += 2U)
        sum += uint32_t(fullPkt[i]) | (uint32_t(fullPkt[i + 1U]) << 8);
    assert((sum & 0xffffU) == 0U);

    // Subsequent commands skip zero-init and wrap cleanly across all 5 slots (1->2->3->4->0).
    for (unsigned expectSlot = 1U; expectSlot <= 4U; ++expectSlot) {
        assert(mb.slot == expectSlot);
        assert(mb.enterIdle(doWrite, doRead) == gaokun::geni_frame::ScanMailbox::Sent);
    }
    assert(mb.slot == 0U);
    assert(mb.scan120(doWrite, doRead) == gaokun::geni_frame::ScanMailbox::Sent);
    assert(mb.slot == 1U);

    // Transport failure latches Uncertain until clear().
    auto failRead = [](uint32_t, uint8_t *, size_t) -> bool { return false; };
    assert(mb.enterIdle(doWrite, failRead) == gaokun::geni_frame::ScanMailbox::Reply);
    assert(mb.failed);
    assert(mb.enterIdle(doWrite, doRead) == gaokun::geni_frame::ScanMailbox::Uncertain);
    assert(mb.clear(doWrite));
    assert(!mb.failed && mb.slot == 0U);

    // 1b. Verify 0x0b ForceExitIdle, 0x0c ForceToFreqPoint(0|1), 0x06 ClearStatus(0x04),
    // and Ineligible rejection without latching failed!
    auto checkPacket = [&](uint8_t expectCmd, uint8_t expectParam,
                           gaokun::geni_frame::ScanMailbox::Result r) {
        assert(r == gaokun::geni_frame::ScanMailbox::Sent);
        assert(writeData.size() >= 2U);
        // Last two writes are full 16-byte packet (zeroed magic) then 4-byte trigger.
        const auto &pktW = writeData[writeData.size() - 2U];
        const auto &trigW = writeData[writeData.size() - 1U];
        assert(pktW.size() == 16U && trigW.size() == 4U);
        assert(pktW[2] == expectCmd && pktW[4] == expectParam);
        assert(trigW[0] == 0xa8U && trigW[1] == 0x8aU && trigW[2] == expectCmd);
        uint8_t full[16]{};
        memcpy(full, pktW.data(), 16U);
        full[0] = 0xa8U; full[1] = 0x8aU;
        uint32_t s = 0U;
        for (unsigned i = 0; i < 16U; i += 2U)
            s += uint32_t(full[i]) | (uint32_t(full[i + 1U]) << 8);
        assert((s & 0xffffU) == 0U);
    };
    checkPacket(0x0bU, 0x00U, mb.forceExitIdle(doWrite, doRead));
    checkPacket(0x0cU, 0x00U, mb.forceFreqPoint(0U, doWrite, doRead));
    checkPacket(0x0cU, 0x01U, mb.forceFreqPoint(1U, doWrite, doRead));
    checkPacket(0x06U, 0x04U, mb.clearStatus(gaokun::geni_frame::kClearStatusFreqShift, doWrite, doRead));
    const unsigned slotBefore = mb.slot;
    assert(mb.forceFreqPoint(2U, doWrite, doRead) == gaokun::geni_frame::ScanMailbox::Ineligible);
    assert(mb.clearStatus(0U, doWrite, doRead) == gaokun::geni_frame::ScanMailbox::Ineligible);
    assert(!mb.failed && mb.slot == slotBefore);

    // 2. gk_hx_frame_quiet() rejects fw_finger, zone_count, active tracks, touch_active, and start debounce.
    struct hx_algo algo{};
    gk_hx_begin(&algo);
    assert(gk_hx_frame_quiet(&algo));
    algo.fw_finger = true;
    assert(!gk_hx_frame_quiet(&algo));
    algo.fw_finger = false;
    algo.zone_count = 1U;
    assert(!gk_hx_frame_quiet(&algo));
    algo.zone_count = 0U;
    algo.tracks[3].active = true;
    assert(!gk_hx_frame_quiet(&algo));
    algo.tracks[3].active = false;
    algo.touch_active = true;
    assert(!gk_hx_frame_quiet(&algo));
    algo.touch_active = false;
    algo.touch_start_frames = 1U;
    assert(!gk_hx_frame_quiet(&algo));
    algo.touch_start_frames = 0U;
    assert(gk_hx_frame_quiet(&algo));
    assert(!gk_hx_frame_quiet(nullptr));
}

void testHxIdleControllerAndExtendedWait() {
    gaokun::HxIdleController ctl{};

    // 1. Disabled (gk-touch-idle=0): never requests 0x0a and never enables extended wait.
    assert(!ctl.observeFrame(0ULL, false, false, true, false));
    assert(!ctl.observeFrame(10000ULL, false, false, true, false));
    assert(!ctl.observeFrame(10000ULL, false, true, true, false));
    assert(ctl.state == gaokun::HxIdleController::Busy && ctl.idleFrames == 1U);
    assert(!ctl.useExtendedWait(false, false, 0U));

    // 2. Normal 3000 ms quiet hold -> send 0x0a -> Asked enables extended wait immediately
    // (protects 3-6 s IDLE-entry silence without spurious SPI reads/resyncs).
    ctl = {};
    assert(!ctl.observeFrame(1000ULL, true, false, true, false));
    assert(ctl.state == gaokun::HxIdleController::Wait && ctl.deadlineMs == 4000ULL);
    assert(!ctl.useExtendedWait(true, false, 0U));
    assert(!ctl.observeFrame(3999ULL, true, false, true, false));
    assert(ctl.observeFrame(4000ULL, true, false, true, false)); // exact 3000 ms -> request!
    ctl.onSendResult(gaokun::HxIdleController::SendOk);
    assert(ctl.state == gaokun::HxIdleController::Asked && ctl.idleCmds == 1U);
    assert(ctl.cascadeIdle());
    assert(ctl.useExtendedWait(true, false, 0U));
    assert(!ctl.useExtendedWait(true, true, 0U));  // busy disables extended wait
    assert(!ctl.useExtendedWait(true, false, 1U)); // any failure disables extended wait

    // Retry every 100 ms up to 8x while IC keeps scanning, then 1000 ms give-up -> restart 3000 ms wait.
    for (unsigned r = 2U; r <= gaokun::HxIdleController::kMaxRequests; ++r) {
        const uint64_t t = 4000ULL + (r - 1U) * 100ULL;
        assert(!ctl.observeFrame(t - 1ULL, true, false, true, false));
        assert(ctl.observeFrame(t, true, false, true, false));
        ctl.onSendResult(gaokun::HxIdleController::SendOk);
        assert(ctl.requests == r);
    }
    // 8th request sets 1000 ms give-up window (4700 + 1000 = 5700).
    assert(!ctl.observeFrame(5699ULL, true, false, true, false));
    assert(!ctl.observeFrame(5700ULL, true, false, true, false)); // gives up & restarts 3000 ms wait!
    assert(ctl.state == gaokun::HxIdleController::Wait && ctl.requests == 0U && ctl.deadlineMs == 8700ULL);
    assert(!ctl.useExtendedWait(true, false, 0U));

    // Transient SendRetry (bus busy) increments idleCmdErrors without locking or entering Asked.
    assert(ctl.observeFrame(8700ULL, true, false, true, false));
    ctl.onSendResult(gaokun::HxIdleController::SendRetry);
    assert(ctl.idleCmdErrors == 1U && !ctl.transportLocked && ctl.state == gaokun::HxIdleController::Wait);

    // Next retry succeeds, IC responds with fw[0]==1 -> state On & extended wait active!
    assert(!ctl.cascadeIdle());
    assert(ctl.observeFrame(8800ULL, true, false, true, false));
    ctl.onSendResult(gaokun::HxIdleController::SendOk);
    assert(ctl.state == gaokun::HxIdleController::Asked && ctl.cascadeIdle() && ctl.useExtendedWait(true, false, 0U));
    assert(!ctl.observeFrame(8810ULL, true, true, true, false));
    assert(ctl.state == gaokun::HxIdleController::On && ctl.icIdle && ctl.cascadeIdle() && ctl.idleFrames == 1U);
    assert(ctl.useExtendedWait(true, false, 0U));
    assert(!ctl.useExtendedWait(true, true, 0U));  // busy disables extended wait
    assert(!ctl.useExtendedWait(true, false, 1U)); // any failure disables extended wait

    // Periodic 3 s IC IDLE heartbeat keeps On.
    assert(!ctl.observeFrame(11810ULL, true, true, true, false));
    assert(ctl.state == gaokun::HxIdleController::On && ctl.idleFrames == 2U);

    // Pen activity within 3000 ms immediately forces Busy even if frame reported idle!
    assert(!ctl.observeFrame(11820ULL, true, true, true, true));
    assert(ctl.state == gaokun::HxIdleController::Busy && !ctl.useExtendedWait(true, false, 0U));

    using Idle=gaokun::HxIdleController;
    auto gap=ctl;
    assert(gap.onGap(-1,true,false,false)==Idle::WaitForEdge);
    assert(gap.onGap(-1,true,false,false)==Idle::WaitForEdge);
    assert(gap.onGap(-1,true,false,false)==Idle::FallBack);
    assert(gap.idleFallbacks==1 && gap.idleMisses==3);
    for (int rc:{-2,-10}) assert(gap.onGap(rc,true,false,false)==Idle::Normal);
    assert(gap.onGap(-1,true,true,false)==Idle::Normal);
    assert(gap.onGap(-1,true,false,true)==Idle::Normal);
    assert(gap.onGap(-1,false,false,false)==Idle::Normal);
    assert(gap.onGap(-1,true,false,false)==Idle::WaitForEdge);
    assert(!gap.observeFrame(11840,true,true,true,false) && !gap.missingIdle);
    // Finger wake (quiet=false, fw[0]=0) forces Busy & clears cascadeIdle; re-entering quiet starts fresh 3000 ms wait.
    assert(!ctl.observeFrame(12000ULL, true, false, false, false));
    assert(ctl.state == gaokun::HxIdleController::Busy && !ctl.cascadeIdle());
    assert(!ctl.observeFrame(12008ULL, true, false, true, false));
    assert(ctl.state == gaokun::HxIdleController::Wait && !ctl.cascadeIdle() && ctl.deadlineMs == 15008ULL);

    // Self-wake by IC (On -> frameIcIdle=false, quiet=true) restarts 3000 ms Wait cleanly.
    assert(!ctl.observeFrame(15010ULL, true, true, true, false));
    assert(ctl.state == gaokun::HxIdleController::On && ctl.cascadeIdle());
    assert(!ctl.observeFrame(15020ULL, true, false, true, false));
    assert(ctl.state == gaokun::HxIdleController::Wait && !ctl.cascadeIdle() && ctl.deadlineMs == 18020ULL);

    // SendLocked (ScanMailbox::Uncertain) permanently suppresses retries across transient
    // reset() calls until reset(true) (openSpi / restartRaw) clears transportLocked!
    assert(ctl.observeFrame(18020ULL, true, false, true, false));
    ctl.onSendResult(gaokun::HxIdleController::SendLocked);
    assert(ctl.transportLocked && ctl.idleCmdErrors == 2U && ctl.state == gaokun::HxIdleController::Busy && !ctl.cascadeIdle());
    assert(!ctl.observeFrame(25000ULL, true, false, true, false));
    assert(!ctl.observeFrame(40000ULL, true, false, true, false));
    ctl.reset(); // transient glitch keeps transportLocked!
    assert(ctl.transportLocked);
    assert(!ctl.observeFrame(50000ULL, true, false, true, false));
    ctl.reset(true); // openSpi / restartRaw unlocks!
    assert(!ctl.transportLocked && ctl.state == gaokun::HxIdleController::Busy && !ctl.icIdle && !ctl.cascadeIdle() && ctl.requests == 0U);
    assert(!ctl.observeFrame(50000ULL, true, false, true, false));
    assert(ctl.state == gaokun::HxIdleController::Wait && ctl.deadlineMs == 53000ULL);

    // 3. waitForIdleReport() wakes on 4 ms slice when predicate flips, or returns false at guard expiry.
    unsigned slept = 0U, calls = 0U;
    bool woke = gaokun::waitForIdleReport(
        gaokun::HxIdleController::kIcIdleGuardMs, gaokun::HxIdleController::kIcIdleStepMs,
        [&]() { return slept >= 12U; },
        [&](unsigned ms) { assert(ms == 4U); slept += ms; ++calls; });
    assert(woke && slept == 12U && calls == 3U && gaokun::HxIdleController::kIcIdleGuardMs == 7500U);

    slept = 0U; calls = 0U;
    woke = gaokun::waitForIdleReport(
        10U, 4U,
        []() { return false; },
        [&](unsigned ms) { slept += ms; ++calls; });
    assert(!woke && slept == 10U && calls == 3U); // 4 + 4 + 2 ms
}

void testPostResetDrainAndFreqHopController() {
    // 1. drainPostResetFrames(): live IC drains 3 frames promptly with bounded wait.
    {
        unsigned reads = 0U, slept = 0U, pendingChecks = 0U;
        const unsigned drained = gaokun::drainPostResetFrames(
            3U, 20U,
            [&]() { ++pendingChecks; return (slept % 8U) == 0U && pendingChecks > 1U; },
            [&]() { ++reads; return true; },
            [&](unsigned ms) { slept += ms; });
        assert(drained == 3U && reads == 3U && slept <= 16U);
    }

    // 2. drainPostResetFrames(): dead/silent IC exits promptly after 1 read + 20 ms timeout (never hangs!).
    {
        unsigned reads = 0U, slept = 0U;
        const unsigned drained = gaokun::drainPostResetFrames(
            3U, 20U,
            []() { return false; },
            [&]() { ++reads; return true; },
            [&](unsigned ms) { slept += ms; });
        assert(drained == 1U && reads == 1U && slept == 20U);
    }

    // 3. drainPostResetFrames(): immediate abort on SPI transport error.
    {
        unsigned reads = 0U, slept = 0U;
        const unsigned drained = gaokun::drainPostResetFrames(
            3U, 20U,
            []() { return true; },
            [&]() { ++reads; return reads < 2U; },
            [&](unsigned ms) { slept += ms; });
        assert(drained == 1U && reads == 2U && slept == 0U);
    }

    // 4. HxFreqHopController: disabled (gk-touch-fhop=0) still tracks read-only telemetry!
    {
        gaokun::HxFreqHopController fh{};
        for (unsigned i = 0U; i < 100U; ++i) {
            const auto act = fh.observeFrame(i * 10ULL, /*enabled=*/false, false, true,
                                             /*freqSlot=*/0U, false, 1800U, 200U);
            assert(act == gaokun::HxFreqHopController::None);
        }
        assert(fh.scanFreq == 75U);
        assert(fh.chargerNoiseFrames == 100U);
        assert(fh.noisePeak == 1800U);
        assert(fh.fhopCmds == 0U && fh.fhopAcks == 0U);
    }

    // 5. HxFreqHopController: 1499 is NOT noisy; 60 consecutive quiet noisy frames -> HopToSlot1 -> ClearShiftDone.
    {
        gaokun::HxFreqHopController fh{};
        // Boundary: 1499 must not count as charger noise!
        assert(fh.observeFrame(0ULL, true, false, true, 0U, false, 1499U, 1499U) ==
               gaokun::HxFreqHopController::None);
        assert(fh.chargerNoiseFrames == 0U && fh.noisePeak == 1499U);

        // 59 noisy frames -> still None; non-quiet contact resets streak cleanly!
        for (unsigned i = 1U; i <= 59U; ++i) {
            assert(fh.observeFrame(i * 10ULL, true, false, true, 0U, false, 1500U, 0U) ==
                   gaokun::HxFreqHopController::None);
        }
        assert(fh.noisyStreak == 59U);
        // Active finger touch resets streak so finger capacitance never triggers hop on lift!
        assert(fh.observeFrame(600ULL, true, false, /*quiet=*/false, 0U, false, 1600U, 0U) ==
               gaokun::HxFreqHopController::None);
        assert(fh.noisyStreak == 0U);
        // IC IDLE also resets streak and never hops while IDLE!
        assert(fh.observeFrame(610ULL, true, /*icIdle=*/true, true, 0U, false, 1600U, 0U) ==
               gaokun::HxFreqHopController::None);
        assert(fh.noisyStreak == 0U);

        // 60 consecutive quiet noisy frames on slot 0 -> HopToSlot1!
        uint64_t t = 1000ULL;
        for (unsigned i = 0U; i < 59U; ++i, t += 10ULL) {
            assert(fh.observeFrame(t, true, false, true, 0U, false, 0U, 1500U) ==
                   gaokun::HxFreqHopController::None);
        }
        assert(fh.observeFrame(t, true, false, true, 0U, false, 0U, 1750U) ==
               gaokun::HxFreqHopController::HopToSlot1);
        fh.onHopResult(gaokun::HxFreqHopController::SendOk, t);
        assert(fh.inFlight && fh.targetSlot == 1U && fh.fhopCmds == 1U && fh.noisePeak == 1750U);

        // Still on slot 0 -> wait; switch to slot 1 with freqShiftDone=true -> ClearShiftDone!
        assert(fh.observeFrame(t + 10ULL, true, false, true, 0U, false, 200U, 200U) ==
               gaokun::HxFreqHopController::None);
        assert(fh.observeFrame(t + 20ULL, true, false, true, 1U, true, 200U, 200U) ==
               gaokun::HxFreqHopController::ClearShiftDone);
        fh.onClearResult(gaokun::HxFreqHopController::SendOk, t + 20ULL);
        assert(!fh.inFlight && fh.fhopAcks == 1U && fh.scanFreq == 113U);

        // Cooldown (10 s) suppresses immediate hop even under 60 noisy frames on slot 1!
        uint64_t t2 = t + 5000ULL;
        for (unsigned i = 0U; i < 65U; ++i, t2 += 10ULL) {
            assert(fh.observeFrame(t2, true, false, true, 1U, false, 2000U, 0U) ==
                   gaokun::HxFreqHopController::None);
        }
        assert(fh.fhopCmds == 1U);

        // At t + 10000 ms (cooldown elapsed), slot 1 is ALSO noisy -> hops back to slot 0
        // and escalates cooldown to 30 s dual-noisy anti-oscillation backoff!
        t2 = t + gaokun::HxFreqHopController::kHopCooldownMs;
        assert(fh.observeFrame(t2, true, false, true, 1U, false, 2000U, 0U) ==
               gaokun::HxFreqHopController::HopToSlot0);
        fh.onHopResult(gaokun::HxFreqHopController::SendOk, t2);
        assert(fh.fhopCmds == 2U && fh.cooldownUntilMs == t2 + gaokun::HxFreqHopController::kDualNoisyCooldownMs);

        // Settled fallback without sticky freqShiftDone (3 consecutive frames on target slot).
        for (unsigned i = 1U; i <= 3U; ++i) {
            assert(fh.observeFrame(t2 + i * 10ULL, true, false, true, 0U, false, 100U, 100U) ==
                   gaokun::HxFreqHopController::None);
        }
        assert(!fh.inFlight && fh.scanFreq == 75U);

        // Verify 30 s dual-noisy backoff holds across 20 s (no ping-pong!) and unlocks at 30 s.
        uint64_t t3 = t2 + 20000ULL;
        for (unsigned i = 0U; i < 65U; ++i, t3 += 10ULL) {
            assert(fh.observeFrame(t3, true, false, true, 0U, false, 2100U, 0U) ==
                   gaokun::HxFreqHopController::None);
        }
        t3 = t2 + gaokun::HxFreqHopController::kDualNoisyCooldownMs;
        assert(fh.observeFrame(t3, true, false, true, 0U, false, 2100U, 0U) ==
               gaokun::HxFreqHopController::HopToSlot1);

        // Timeout (2000 ms) clears inFlight if IC never switches slot.
        fh.onHopResult(gaokun::HxFreqHopController::SendOk, t3);
        assert(fh.inFlight);
        assert(fh.observeFrame(t3 + gaokun::HxFreqHopController::kShiftTimeoutMs, true, false, true,
                               0U, false, 100U, 100U) == gaokun::HxFreqHopController::None);
        assert(!fh.inFlight);

        // SendLocked / onTransportLocked suppresses commands across reset(false) until reset(true).
        fh.onTransportLocked();
        assert(fh.transportLocked);
        fh.reset(false);
        assert(fh.transportLocked);
        uint64_t t4 = t3 + 100000ULL;
        for (unsigned i = 0U; i < 70U; ++i, t4 += 10ULL) {
            assert(fh.observeFrame(t4, true, false, true, 0U, false, 2500U, 0U) ==
                   gaokun::HxFreqHopController::None);
        }
        assert(fh.noisePeak == 2500U); // read-only telemetry still live while locked!
        fh.reset(true);
        assert(!fh.transportLocked);
    }

    // 6. PR #136 review repro: persistent ClearShiftDone SendRetry with sticky
    // freqShiftDone MUST cap retries (<= kMaxClearAttempts), space retries by
    // kClearRetryMs, exit inFlight cleanly while preserving cooldownUntilMs, and
    // never block HxIdleController from entering IDLE!
    {
        gaokun::HxFreqHopController fh{};
        gaokun::HxIdleController idle{};
        uint64_t t = 0ULL;
        for (unsigned i = 0U; i < 59U; ++i, t += 1ULL) {
            assert(fh.observeFrame(t, true, false, true, 0U, false, 1800U, 0U) ==
                   gaokun::HxFreqHopController::None);
        }
        t = 100ULL;
        assert(fh.observeFrame(t, true, false, true, 0U, false, 1800U, 0U) ==
               gaokun::HxFreqHopController::HopToSlot1);
        fh.onHopResult(gaokun::HxFreqHopController::SendOk, t);
        assert(fh.inFlight && fh.cooldownUntilMs == 10100ULL);

        bool idleEntered = false;
        unsigned clearCalls = 0U;
        for (uint64_t now = 110ULL; now <= 4200ULL; now += 10ULL) {
            const bool idleReq = idle.observeFrame(now, true, false, !fh.inFlight, false);
            if (idleReq) {
                idle.onSendResult(gaokun::HxIdleController::SendOk);
                idleEntered = true;
            }
            const auto act = fh.observeFrame(now, true, idle.cascadeIdle(), true,
                                             1U, /*freqShiftDone=*/true, 1800U, 0U);
            if (act == gaokun::HxFreqHopController::ClearShiftDone) {
                ++clearCalls;
                fh.onClearResult(gaokun::HxFreqHopController::SendRetry, now);
            } else {
                // Must NEVER re-hop before cooldownUntilMs (10100 ms)!
                assert(act == gaokun::HxFreqHopController::None);
            }
        }
        assert(clearCalls == gaokun::HxFreqHopController::kMaxClearAttempts);
        assert(fh.fhopErrors == gaokun::HxFreqHopController::kMaxClearAttempts);
        assert(!fh.inFlight);
        assert(fh.cooldownUntilMs == 10100ULL);
        assert(idleEntered && idle.state == gaokun::HxIdleController::Asked);
    }

    // 7. Independent shiftDeadlineMs precedence: even with sticky freqShiftDone
    // and clearAttempts < kMaxClearAttempts, nowMs >= shiftDeadlineMs MUST exit
    // inFlight and return None (NOT ClearShiftDone) while preserving cooldownUntilMs!
    {
        gaokun::HxFreqHopController fh{};
        uint64_t t = 0ULL;
        for (unsigned i = 0U; i < 59U; ++i, t += 1ULL) {
            assert(fh.observeFrame(t, true, false, true, 0U, false, 1800U, 0U) ==
                   gaokun::HxFreqHopController::None);
        }
        t = 100ULL;
        assert(fh.observeFrame(t, true, false, true, 0U, false, 1800U, 0U) ==
               gaokun::HxFreqHopController::HopToSlot1);
        fh.onHopResult(gaokun::HxFreqHopController::SendOk, t);
        assert(fh.observeFrame(110ULL, true, false, true, 1U, true, 200U, 0U) ==
               gaokun::HxFreqHopController::ClearShiftDone);
        fh.onClearResult(gaokun::HxFreqHopController::SendRetry, 110ULL);
        assert(fh.inFlight && fh.clearAttempts == 1U && fh.fhopErrors == 1U);
        // Jump straight to shiftDeadlineMs (100 + 2000 = 2100 ms) with sticky bit still set!
        assert(fh.observeFrame(2100ULL, true, false, true, 1U, true, 200U, 0U) ==
               gaokun::HxFreqHopController::None);
        assert(!fh.inFlight && fh.clearAttempts == 0U && fh.fhopErrors == 1U);
        assert(fh.cooldownUntilMs == 10100ULL);
    }
}

} // namespace

int main() {
    testWeakEdgeTapWakesImmediatelyAndReportsOnFrame3();
    testStrongTapStillRequiresTwoFrames();
    testSingleFrameNoiseRejected();
    testPalmDoesNotWakeStarting();
    testPaceWarmAndIdlePolicy();
    testOfflineRecoveryBackoff();
    testScanMailboxEnterIdleAndQuietChecks();
    testHxIdleControllerAndExtendedWait();
    testPostResetDrainAndFreqHopController();
    puts("PASS gaokun_touch_latency_host (debouncing wake, aged start, noise guard, 120/60Hz idle pace, offline backoff, HX83121A IDLE, 0x0b/0x0c/0x06 + drain + fhop)");
    return 0;
}
