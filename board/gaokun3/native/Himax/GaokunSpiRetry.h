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

} // namespace gaokun
