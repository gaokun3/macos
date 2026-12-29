// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Host-testable clamshell debounce, touch lid gate, and backlight standby policy
// for HUAWEI MateBook E Go (gaokun3) on macOS 27.3.
namespace gaokun_standby {

constexpr uint32_t kLidDebounceSamples = 2u;
constexpr uint32_t kDsiBusyRetries = 3u;
constexpr uint32_t kDsiRetryDelayMs = 10u;

// Bounded exponential backoff (ms) when EC I2C reads fail consecutively.
// Keeps lid polling alive so reopening after a transient EC bus fault always recovers.
constexpr uint32_t ecBackoffMs(uint32_t consecutiveFailures) {
    if (consecutiveFailures < 3u) return 250u;
    if (consecutiveFailures == 3u) return 500u;
    if (consecutiveFailures == 4u) return 1000u;
    return 2000u;
}

enum class ClamshellAction : uint8_t {
    None = 0,
    Closed = 1,
    Opened = 2,
};

struct LidDebounce {
    bool initialized = false;
    bool stableClosed = false;
    bool pendingClosed = false;
    uint32_t pendingCount = 0u;
    int8_t toldState = -1; // -1 none, 0 open, 1 closed

    void resetPending() {
        pendingClosed = stableClosed;
        pendingCount = 0u;
    }

    ClamshellAction observe(bool rawClosed) {
        if (!initialized) {
            initialized = true;
            stableClosed = rawClosed;
            pendingClosed = rawClosed;
            pendingCount = 0u;
            toldState = rawClosed ? 1 : 0;
            // macOS IOPMrootDomain defaults to lid open at boot; only report if booted closed.
            return rawClosed ? ClamshellAction::Closed : ClamshellAction::None;
        }
        if (rawClosed == stableClosed) {
            pendingClosed = stableClosed;
            pendingCount = 0u;
            return ClamshellAction::None;
        }
        if (rawClosed == pendingClosed) {
            ++pendingCount;
        } else {
            pendingClosed = rawClosed;
            pendingCount = 1u;
        }
        if (pendingCount < kLidDebounceSamples) {
            return ClamshellAction::None;
        }
        stableClosed = rawClosed;
        pendingCount = 0u;
        const int8_t target = stableClosed ? 1 : 0;
        if (toldState == target) {
            return ClamshellAction::None;
        }
        toldState = target;
        return stableClosed ? ClamshellAction::Closed : ClamshellAction::Opened;
    }
};

enum class TouchAction : uint8_t {
    Pass = 0,
    Release = 1,
    Drop = 2,
};

// Suppresses phantom cover-on-glass contacts while the keyboard cover is closed.
// Emits a single Release transition so any active finger lifts cleanly, then drops
// subsequent frames until the cover reopens.
struct TouchLidGate {
    bool released = false;

    TouchAction step(bool lidClosed) {
        if (!lidClosed) {
            released = false;
            return TouchAction::Pass;
        }
        if (!released) {
            released = true;
            return TouchAction::Release;
        }
        return TouchAction::Drop;
    }
};

// Effective DSI backlight DBV written to HX83121A: forced to 0 while the lid is
// closed, while preserving the system's requested brightness for instant restore.
constexpr uint32_t effectiveBacklightLevel(uint32_t requestedLevel, bool lidClosed) {
    return lidClosed ? 0u : requestedLevel;
}

} // namespace gaokun_standby
