// SPDX-License-Identifier: GPL-2.0-only
#pragma once

namespace gaokun {

enum SpiRetryOutcome {
    kSpiOk = 0,
    kSpiIoError = 1,
    kSpiFwReset = 2,
    kSpiBadFrame = 3,
};

// Bounded retry loop for polled Himax SPI frame reads.
// readOnce() returns: >=0 contact count, -10 transport I/O error, -3 fw reset,
// -1/-2 torn or corrupt frame header/checksum.
template <typename ReadOnce, typename SleepMs>
inline int sampleSpiWithRetry(unsigned maxAttempts, unsigned sleepMs,
                              ReadOnce readOnce, SleepMs sleepFn,
                              SpiRetryOutcome &outcome) {
    if (!maxAttempts) {
        outcome = kSpiBadFrame;
        return -1;
    }
    int rc = -1;
    for (unsigned attempt = 0; attempt < maxAttempts; ++attempt) {
        rc = readOnce();
        if (rc >= 0) {
            outcome = kSpiOk;
            return rc;
        }
        if (rc == -10) {
            outcome = kSpiIoError;
            return -1;
        }
        if (rc == -3) {
            outcome = kSpiFwReset;
            return rc;
        }
        if (sleepMs && attempt + 1 < maxAttempts) sleepFn(sleepMs);
    }
    outcome = kSpiBadFrame;
    return rc;
}

enum SpiLoopAction {
    kSpiContinue = 0,
    kSpiResync = 1,
    kSpiFallbackI2c = 2,
};

// #62858: the first good frame after the latch can be the old 60 Hz
// record. Check a second scan after one full 120 Hz period, never consume
// a new DOWN or its first debounce sample in a validation loop.
template<class Sample, class Starting, class Sleep>
int checkScan120(Sample sample, Starting starting, Sleep sleep) {
    unsigned good = 0, bad = 0;
    for (;;) {
        const int rc = sample();
        if (rc > 0 || rc == -10 || rc == -3) return rc;
        if (rc == 0) {
            if (starting() || ++good == 2) return 0;
            bad = 0;
        } else if (++bad == 5) return rc;
        sleep(10U);
    }
}

// #76921: three successful cold probes did not restore the event stream.
// Retry a failed IC restart, not a successful restart with a silent stream.
// The vendor raw pointer may only be armed once, on five completely blank
// transfers with no intervening good packet or pending contact.
template<class Sample, class Starting, class Delay, class Restart, class Arm,
         class Blanks, class Stage>
int resumeScan120(Sample sample, Starting starting, Delay delay, Restart restart,
                  Arm arm, Blanks blanks, Stage stage) {
    stage(1);
    delay(300U);
    auto check=[&]{return checkScan120(sample,starting,delay);};
    int rc=check();
    if(rc>=0){stage(2);return rc;}
    if(rc==-10 || starting())return rc;
    for(unsigned i=0;i<3;++i) {
        stage(3);
        if(!restart()){
            if(i<2)delay(50U);
            continue;
        }
        stage(4);
        const unsigned baseline=blanks();
        unsigned reads=0;
        rc=checkScan120([&]{++reads;return sample();},starting,delay);
        if(rc>=0){stage(5);return rc;}
        if(rc!=-1 || reads!=5 || blanks()-baseline!=5 || starting())return rc;
        stage(6);
        if(!arm())return rc;
        stage(7);
        rc=check();
        if(rc>=0)stage(8);
        return rc;
    }
    return rc;
}

// #63426: two good idle reads at the latch, then five zero-prefix reads.
// Permit exactly one recovery of this signature per transition, *outside*
// the CTL lease. Any good post-latch frame, contact, mixed failure or
// pending return to 60 disarms it. Ordinary ESD policy stays unchanged.
struct ScanRecovery {
    bool armed = false;
    unsigned zero = 0;
    void arm(bool idle) { armed=idle; zero=0; }
    void observe(bool zeroPrefix) {
        if (!zeroPrefix) armed=false;
        if (armed) ++zero;
    }
    template<class Idle, class Sample, class Probe, class Delay>
    int recover(Idle idle, Sample sample, Probe probe, Delay delay, unsigned &stage) {
        stage=0;
        const bool eligible=armed && zero==5;
        arm(false);
        if (!eligible || !idle()) return -1;
        // Linux fc0dc32e1 himax_panel_enable: settle before touching the MCU.
        // This is a VFP change, so first check for spontaneous recovery.
        stage=1;
        delay(300U);
        if (!idle()) return -1;
        const int rc=sample();
        if (rc>=0) {stage=2;return rc;}
        if (rc!=-1 || !idle()) return rc;
        stage=3;
        if (!probe()) return -1;
        stage=4;
        const int after=sample();
        if (after>=0) stage=5;
        return after;
    }
};

// Linux gaokun3 fc0dc32e1 himax_hw_reinit_retry: three attempts, 50 ms
// between them. Require a checked event stack as well as an identified IC.
// A failed open has already unwound pin ownership; never close it twice.
template<class Open, class Sample, class Close, class Delay>
inline int startCheckedSpi(bool retry, Open open, Sample sample, Close close, Delay delay) {
    const unsigned limit = retry ? 3u : 1u;
    int rc = -1;
    for (unsigned i = 0; i < limit; ++i) {
        if (!open()) return -10;
        rc = sample();
        if (rc >= 0) break;
        close();
        if (i + 1 < limit) delay(50u);
    }
    return rc;
}

// Bounded resync & I2C fallback policy for GaokunTouch::runSpi().
// Matches the live contract:
//  - Any valid frame (>= 0) resets consecutiveFailures to 0.
//  - Firmware reset (-3) or reaching maxConsecutiveFailures (default 8) triggers
//    an SPI resync (close -> sleep -> reopen) up to maxResyncs (default 2).
//  - Exhausting resyncs or failing reopen immediately falls back to I2C without
//    registering a second HID device.
struct SpiResyncPolicy {
    unsigned maxConsecutiveFailures = 8U;
    unsigned maxResyncs = 2U;
    unsigned consecutiveFailures = 0U;
    unsigned resyncs = 0U;

    // Linux himax-spi-core.c:1463,1808-1833. A damaged frame is not
    // an up event. Keep the last good contact until valid data or recovery.
    bool consecutiveRecoveries = false;
    void useLinuxFrameLimit() {
        maxConsecutiveFailures = 5U;
        maxResyncs = 3U;
        consecutiveRecoveries = true;
    }

    void reset() {
        consecutiveFailures = 0U;
        resyncs = 0U;
    }

    SpiLoopAction onSample(int rc) {
        if (rc >= 0) {
            // himax-spi-core.c:1831 clears check_recoveries on a valid
            // frame. A later, independent burst must not exhaust the bus.
            if (consecutiveRecoveries) resyncs = 0U;
            consecutiveFailures = 0U;
            return kSpiContinue;
        }
        if (rc == -3 || ++consecutiveFailures >= maxConsecutiveFailures) {
            if (resyncs < maxResyncs) {
                ++resyncs;
                consecutiveFailures = 0U;
                return kSpiResync;
            }
            return kSpiFallbackI2c;
        }
        return kSpiContinue;
    }

    SpiLoopAction onResyncOpenResult(bool reopened) {
        if (!reopened) return kSpiFallbackI2c;
        return kSpiContinue;
    }
};

// Linux hx-algo uses a two-frame start debounce and assumes ~120 Hz.
// Synchronize reads to GPIO175 (hardware falling-edge latch + level-low)
// with a guard timeout covering a full 60/120 Hz scan period so reads do
// not overtake an in-flight IC update or produce duplicate zero-velocity frames.
struct SpiReportPace {
    // Hold 120 Hz fine polling across interactive tap pauses (~1.5 s at 120 Hz /
    // ~3.0 s at 60 Hz) before dropping to idle power-saving cadence.
    static constexpr unsigned kWarmScans = 180U;
    unsigned warm = 0;

    unsigned waitMs(bool contact, unsigned failures) {
        if (failures) {
            // Single glitch while touching: sync to the very next frame (<=10 ms)
            // instead of stalling 15-35 ms and breaking fast-drag tracking.
            // Repeated failures back off cleanly so resync limits are not burned.
            if (contact) return failures == 1U ? 10U : failures == 2U ? 12U : failures == 3U ? 20U : 40U;
            return failures >= 4U ? 80U : 10U << (failures - 1U);
        }
        if (contact) {
            warm = kWarmScans;
            return 18;
        }
        if (warm) {
            --warm;
            return 18;
        }
        return 12;
    }

    bool isIdle(bool contact, unsigned failures) const {
        return !contact && !failures && warm == 0U;
    }

    // At 120 Hz (8.33 ms period), sleeping 6 ms after a 4.3 ms SPI read lands at
    // ~10.3 ms: safely past edge #1 (8.33 ms) with ~6.3 ms headroom before edge #2
    // (16.67 ms), pacing idle at ~60 Hz. At 60 Hz (or before rate is known), skip
    // 0 ms and never clear a pending edge so jitter cannot drop idle scans to 30 Hz.
    unsigned idleSkipMs(unsigned panelHz) const {
        return panelHz == 120U ? 6U : 0U;
    }

    unsigned idleWaitMs(unsigned panelHz) const {
        return panelHz == 120U ? 12U : 18U;
    }
};

template<class Pending, class Sleep>
bool waitForReport(unsigned limit,Pending pending,Sleep sleep,bool fine=false) {
    if(pending())return true;
    while(limit) {
        const unsigned step=(!fine && limit>8U)?2U:1U;
        sleep(step);
        if(pending())return true;
        limit-=step;
    }
    return false;
}

// Extended guard wait used only while HX83121A has confirmed hardware IDLE
// (status word 0 == 1, ~0.33 Hz heartbeat). Wakes immediately on any predicate
// trigger (GPIO175 finger/pen wake, shutdown, rate switch, or pen activity).
template<class WakeFn, class Sleep>
bool waitForIdleReport(unsigned limitMs, unsigned stepMs, WakeFn shouldWake, Sleep sleep) {
    if (shouldWake()) return true;
    if (stepMs == 0U) stepMs = 1U;
    while (limitMs > 0U) {
        const unsigned step = limitMs < stepMs ? limitMs : stepMs;
        sleep(step);
        if (shouldWake()) return true;
        limitMs -= step;
    }
    return false;
}

// Port of gaokun3-linux himax-spi-core.c:himax_idle_update().
// After kIdleDelayMs (3000 ms) of quiet frames (no zone, no track, no fw_finger,
// and no pen activity within kPenHoldMs = 3000 ms), asks HX83121A to enter its
// hardware IDLE scan (mailbox cmd 0x0a). In IDLE the IC emits one frame every
// ~3 s (~0.33 Hz instead of 120 Hz) and wakes immediately on finger or pen touch.
struct HxIdleController {
    enum State : uint8_t { Busy = 0U, Wait = 1U, Asked = 2U, On = 3U };
    enum SendStatus : uint8_t { SendOk = 0U, SendRetry = 1U, SendLocked = 2U };

    static constexpr uint64_t kIdleDelayMs   = 3000ULL; // algo->idle_ms
    static constexpr uint64_t kPenHoldMs     = 3000ULL; // HIMAX_PEN_IDLE_HOLD_MS
    static constexpr uint64_t kRetryMs       = 100ULL;  // HIMAX_IDLE_RETRY_MS
    static constexpr uint64_t kGiveUpMs      = 1000ULL; // HIMAX_IDLE_GIVE_UP_MS
    static constexpr uint8_t  kMaxRequests   = 8U;      // HIMAX_IDLE_MAX_REQUESTS
    static constexpr unsigned kIcIdleGuardMs = 7500U;   // >6 s IDLE-entry gap, <10 s pen IDLE_FRAME_GAP
    static constexpr unsigned kIcIdleStepMs  = 4U;      // <=4 ms wake latency

    State    state           = Busy;
    uint8_t  requests        = 0U;
    bool     icIdle          = false;
    bool     transportLocked = false;
    unsigned missingIdle = 0;
    uint32_t idleMisses = 0, idleFallbacks = 0;

    // Linux only feeds the decoder after a new IRQ. A stale edge or the
    // watchdog expiring in the slow cadence can instead yield an empty
    // stack on the polling transport. Don't turn one empty read into a
    // burst of active-rate reads/resets. Never swallow an active contact,
    // a firmware reset, a transport error, or an unbounded silent period.
    enum Gap { Normal, WaitForEdge, FallBack };
    Gap onGap(int rc, bool enabled, bool active, bool switching) {
        if (rc!=-1 || !enabled || active || switching || !cascadeIdle()) {
            missingIdle=0;
            return Normal;
        }
        ++idleMisses;
        if (++missingIdle < 3U) return WaitForEdge;
        ++idleFallbacks;
        missingIdle=0;
        return FallBack;
    }
    uint64_t deadlineMs      = 0ULL;
    uint32_t idleCmds        = 0U;
    uint32_t idleFrames      = 0U;
    uint32_t idleCmdErrors   = 0U;

    void reset(bool clearTransportLock = false) {
        state = Busy;
        requests = 0U;
        missingIdle = 0;
        icIdle = false;
        deadlineMs = 0ULL;
        if (clearTransportLock) transportLocked = false;
    }

    void startWait(uint64_t nowMs) {
        requests = 0U;
        deadlineMs = nowMs + kIdleDelayMs;
        state = Wait;
    }

    // Observe one checksum-valid frame. Returns true when caller should issue
    // mailbox command HIMAX_CMD_ENTER_IDLE (0x0a, 0) and report result via onSendResult().
    bool observeFrame(uint64_t nowMs, bool enabled, bool frameIcIdle,
                      bool quiet, bool penRecent) {
        missingIdle = 0;
        icIdle = frameIcIdle;
        if (frameIcIdle) ++idleFrames;
        if (!enabled || transportLocked || !quiet || penRecent) {
            state = Busy;
            requests = 0U;
            return false;
        }
        if (frameIcIdle) {
            state = On;
            requests = 0U;
            return false;
        }
        if (state == Busy || state == On) {
            startWait(nowMs);
            return false;
        }
        if (nowMs < deadlineMs) return false;
        if (requests >= kMaxRequests) {
            startWait(nowMs);
            return false;
        }
        ++requests;
        const uint64_t next = (requests < kMaxRequests) ? kRetryMs : kGiveUpMs;
        deadlineMs = nowMs + next;
        return true;
    }

    void onSendResult(SendStatus status) {
        if (status == SendOk) {
            ++idleCmds;
            state = Asked;
        } else if (status == SendLocked) {
            ++idleCmdErrors;
            transportLocked = true;
            state = Busy;
            requests = 0U;
        } else {
            ++idleCmdErrors;
        }
    }

    // Use extended GPIO175-gated wait in BOTH Asked and On: if the IC still scans
    // after 0x0a, GPIO175 wakes in 8-16 ms so retries proceed at 100 ms; if the IC
    // immediately drops into its silent 3-6 s IDLE cadence, we sleep with zero
    // spurious SPI reads or false kSpiResync resets until heartbeat or touch wake.
    bool useExtendedWait(bool enabled, bool busy, unsigned failures) const {
        return enabled && (state == Asked || state == On) && !busy && failures == 0U;
    }

    // Mirrors Linux himax-spi-core.c:1679 himax_cascade_idle: the slave IC
    // slows down immediately once enter-IDLE is sent (Asked) or active (On).
    bool cascadeIdle() const {
        return icIdle || state >= Asked;
    }

    // Latch transport failure observed by a sibling mailbox command (0x0b/0x0c/0x06)
    // sharing the same 5-slot ScanMailbox ring.
    void onTransportLocked() {
        transportLocked = true;
        state = Busy;
        requests = 0U;
    }
};

// Post-reset stale-frame drain (matches stock thp_afe_start / EGoTouchRev
// HimaxChipLifecycle.cpp:501-516). Discards up to maxFrames (3) buffered or
// transient frames after HX83121A hard/warm reset without feeding hx-algo or HID.
// Bounded wait ensures a silent or dead IC exits promptly (<= waitMs on silence).
template <class Pending, class ReadRaw, class Sleep>
inline unsigned drainPostResetFrames(unsigned maxFrames, unsigned waitMs,
                                     Pending pending, ReadRaw readRaw,
                                     Sleep sleep) {
    unsigned drained = 0U;
    for (unsigned i = 0U; i < maxFrames; ++i) {
        if (i > 0U && !waitForReport(waitMs, pending, sleep, true)) break;
        if (!readRaw()) break;
        ++drained;
    }
    return drained;
}

// Charger-noise telemetry & hysteresis-gated mutual-cap frequency hop controller
// for HX83121A (slots 0=75, 1=113 via mailbox 0x0c + sticky ack clear 0x06/0x04).
// Always records read-only telemetry (scanFreq, chargerNoiseFrames, noisePeak)
// even when active hopping is disabled (gk-touch-fhop=0) or mailbox is locked.
// Never hops mid-contact (!quiet) or while IC is in IDLE (icIdle); enforces
// 10 s single-hop cooldown and 30 s dual-noisy anti-oscillation backoff.
struct HxFreqHopController {
    enum Action : uint8_t {
        None           = 0U,
        HopToSlot0     = 1U, // mailbox 0x0c, param=0 (75)
        HopToSlot1     = 2U, // mailbox 0x0c, param=1 (113)
        ClearShiftDone = 3U, // mailbox 0x06, param=0x04
    };
    enum SendStatus : uint8_t { SendOk = 0U, SendRetry = 1U, SendLocked = 2U };

    static constexpr uint16_t kChargerNoiseThreshold = 1499U; // 0x5db (suffix[14]/[16])
    static constexpr unsigned kNoiseTriggerFrames    = 60U;   // ~500 ms @120 Hz / 1 s @60 Hz
    static constexpr unsigned kSettledConfirmFrames  = 3U;    // finish cleanly if sticky bit already clear
    static constexpr unsigned kMaxClearAttempts      = 3U;    // bounded ClearStatus(0x06) retries
    static constexpr uint64_t kClearRetryMs          = 100ULL;
    static constexpr uint64_t kHopCooldownMs         = 10000ULL;
    static constexpr uint64_t kDualNoisyCooldownMs   = 30000ULL;
    static constexpr uint64_t kDualNoisyWindowMs     = 60000ULL;
    static constexpr uint64_t kRetryBackoffMs        = 1000ULL;
    static constexpr uint64_t kShiftTimeoutMs        = 2000ULL;

    bool     inFlight           = false;
    bool     transportLocked    = false;
    uint8_t  targetSlot         = 0U;
    uint8_t  settledFrames      = 0U;
    uint8_t  clearAttempts      = 0U;
    uint16_t scanFreq           = 0U;
    uint16_t noisePeak          = 0U;
    uint32_t noisyStreak        = 0U;
    uint32_t chargerNoiseFrames = 0U;
    uint32_t fhopCmds           = 0U;
    uint32_t fhopAcks           = 0U;
    uint32_t fhopErrors         = 0U;
    uint64_t shiftDeadlineMs    = 0ULL;
    uint64_t clearRetryAtMs     = 0ULL;
    uint64_t cooldownUntilMs    = 0ULL;
    uint64_t pendingCooldownMs  = kHopCooldownMs;
    uint64_t slotLastNoisyMs[2] = {0ULL, 0ULL};
    bool     slotSeenNoisy[2]   = {false, false};

    void clearInFlight() {
        inFlight = false;
        settledFrames = 0U;
        clearAttempts = 0U;
        clearRetryAtMs = 0ULL;
        noisyStreak = 0U;
        shiftDeadlineMs = 0ULL;
    }

    void reset(bool clearTransportLock = false) {
        clearInFlight();
        if (clearTransportLock) {
            transportLocked = false;
            cooldownUntilMs = 0ULL;
            slotSeenNoisy[0] = slotSeenNoisy[1] = false;
            slotLastNoisyMs[0] = slotLastNoisyMs[1] = 0ULL;
        }
    }

    void onTransportLocked() {
        transportLocked = true;
        clearInFlight();
    }

    Action observeFrame(uint64_t nowMs, bool enabled, bool icIdle, bool quiet,
                        uint16_t freqSlotRaw, bool freqShiftDone,
                        uint16_t noiseF0, uint16_t noiseF1) {
        const uint8_t curSlot = (freqSlotRaw != 0U) ? 1U : 0U;
        scanFreq = (curSlot == 0U) ? 75U : 113U;
        const uint16_t peak = noiseF0 > noiseF1 ? noiseF0 : noiseF1;
        if (peak > noisePeak) noisePeak = peak;
        const bool noisy = (peak > kChargerNoiseThreshold);
        if (noisy) ++chargerNoiseFrames;

        if (!enabled || transportLocked) {
            clearInFlight();
            return None;
        }

        if (inFlight) {
            if (icIdle || nowMs >= shiftDeadlineMs) {
                clearInFlight();
                return None;
            }
            if (curSlot == targetSlot) {
                if (freqShiftDone) {
                    if (quiet) {
                        if (clearAttempts >= kMaxClearAttempts) {
                            clearInFlight();
                            return None;
                        }
                        if (nowMs < clearRetryAtMs) return None;
                        return ClearShiftDone;
                    }
                } else if (++settledFrames >= kSettledConfirmFrames) {
                    clearInFlight();
                    return None;
                }
            } else {
                settledFrames = 0U;
            }
            return None;
        }

        if (icIdle || !quiet || !noisy) {
            noisyStreak = 0U;
            return None;
        }
        if (noisyStreak < kNoiseTriggerFrames) ++noisyStreak;
        if (noisyStreak < kNoiseTriggerFrames) return None;
        if (nowMs < cooldownUntilMs) return None;

        const uint8_t altSlot = static_cast<uint8_t>(curSlot ^ 1U);
        const bool bothNoisy = slotSeenNoisy[altSlot] &&
            nowMs >= slotLastNoisyMs[altSlot] &&
            (nowMs - slotLastNoisyMs[altSlot] <= kDualNoisyWindowMs);
        slotSeenNoisy[curSlot] = true;
        slotLastNoisyMs[curSlot] = nowMs;
        targetSlot = altSlot;
        pendingCooldownMs = bothNoisy ? kDualNoisyCooldownMs : kHopCooldownMs;
        return altSlot == 0U ? HopToSlot0 : HopToSlot1;
    }

    void onHopResult(SendStatus status, uint64_t nowMs) {
        if (status == SendOk) {
            ++fhopCmds;
            inFlight = true;
            settledFrames = 0U;
            clearAttempts = 0U;
            clearRetryAtMs = 0ULL;
            noisyStreak = 0U;
            shiftDeadlineMs = nowMs + kShiftTimeoutMs;
            cooldownUntilMs = nowMs + pendingCooldownMs;
        } else if (status == SendLocked) {
            ++fhopErrors;
            onTransportLocked();
        } else {
            ++fhopErrors;
            noisyStreak = 0U;
            cooldownUntilMs = nowMs + kRetryBackoffMs;
        }
    }

    void onClearResult(SendStatus status, uint64_t nowMs) {
        if (status == SendOk) {
            ++fhopAcks;
            clearInFlight();
        } else if (status == SendLocked) {
            ++fhopErrors;
            onTransportLocked();
        } else {
            ++fhopErrors;
            if (clearAttempts < 255U) ++clearAttempts;
            clearRetryAtMs = nowMs + kClearRetryMs;
            if (clearAttempts >= kMaxClearAttempts) clearInFlight();
        }
    }
};

// Bounded exponential backoff for automatic SPI re-probe after transient
// resync exhaustion when I2C fallback is unavailable (e.g. rc=-8 on gaokun3).
// Never terminates the touch worker thread while gTouch.ready != 0.
struct SpiOfflineRecovery {
    static constexpr unsigned kInitialBackoffMs = 500U;
    static constexpr unsigned kMaxBackoffMs     = 5000U;
    static constexpr unsigned kSleepSliceMs     = 100U;
    unsigned attempts = 0U;

    void reset() { attempts = 0U; }

    // 500 -> 1000 -> 2000 -> 4000 -> 5000 -> 5000 ... ms
    unsigned nextBackoffMs() {
        const unsigned shift = attempts < 4U ? attempts : 4U;
        unsigned delay = kInitialBackoffMs << shift;
        if (delay > kMaxBackoffMs) delay = kMaxBackoffMs;
        if (attempts < 0x7fffffffU) ++attempts;
        return delay;
    }

    // Rate-limit offline failure logs: attempts 1..3 and every 12th thereafter (~1/min at 5 s).
    static bool shouldLog(unsigned attempt) {
        return attempt <= 3U || (attempt % 12U) == 0U;
    }
};

template <class IsReady, class SleepMs>
inline bool sleepWhileReady(unsigned totalMs, IsReady isReady, SleepMs sleepMs) {
    while (totalMs > 0U) {
        if (!isReady()) return false;
        const unsigned slice = totalMs < SpiOfflineRecovery::kSleepSliceMs
                                   ? totalMs
                                   : SpiOfflineRecovery::kSleepSliceMs;
        sleepMs(slice);
        totalMs -= slice;
    }
    return isReady();
}

// Re-probe SPI with bounded backoff while isReady() holds. Caller must have closed
// SPI beforehand; openSpi() owns cleanup on false, while this helper closes SPI
// whenever openSpi() succeeded but sampleFirst() failed. Returns >= 0 on recovery
// or -1 if isReady() turned false.
template <class IsReady, class LidClosed, class OpenSpi, class SampleFirst,
          class CloseSpi, class OnAttempt, class SleepMs>
inline int recoverSpiOffline(SpiOfflineRecovery &state,
                             IsReady isReady,
                             LidClosed lidClosed,
                             OpenSpi openSpi,
                             SampleFirst sampleFirst,
                             CloseSpi closeSpi,
                             OnAttempt onAttempt,
                             SleepMs sleepMs) {
    while (isReady()) {
        const unsigned delayMs = state.nextBackoffMs();
        if (!sleepWhileReady(delayMs, isReady, sleepMs)) return -1;
        while (isReady() && lidClosed()) {
            if (!sleepWhileReady(SpiOfflineRecovery::kSleepSliceMs, isReady, sleepMs))
                return -1;
        }
        if (!isReady()) return -1;
        const unsigned attempt = state.attempts;
        if (!openSpi()) {
            onAttempt(attempt, false, -10);
            continue;
        }
        const int rc = sampleFirst();
        if (rc >= 0) return rc;
        closeSpi();
        onAttempt(attempt, true, rc);
    }
    return -1;
}

} // namespace gaokun
