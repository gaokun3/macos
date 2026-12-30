// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpHotplug.h: pure HPD/EC debounce + retry state machine for the DP0
// external display. Caller supplies the EC 0xD3 snapshot and wires the
// read-EDID/start/stop callbacks to DpGlue + DpSession (or mocks in tests).
//
// Rules encoded from link-training.md §5 / EC dp-observe:
//   * only C0 mux==2 (DP_ONLY) + hpd==1 is driven; mux==3 (USB+DP) is rejected
//     by this first cut (never touch the PHY while USB3 shares it);
//   * plug needs plugDebounceMs of stable EC samples; unplug needs
//     unplugDebounceMs (cable bounce is shorter); EC read failure is treated as
//     not-present (fail-safe -> debounced disconnect);
//   * read-EDID or start failure enters RetryWait with exponential backoff
//     (initial, 2x, 4x, ... capped); a new unplug resets the backoff;
//   * while streaming, connect is never called twice; a stable mux==3/unplug
//     calls stop() once.
#pragma once
#include "GaokunDpProbe.h" // GkDpEcState

namespace GaokunDp {

enum class DpHotplugAction : uint8_t {
    None = 0,
    Connected = 1,
    ConnectFailed = 2,
    Disconnected = 3,
    Rejected = 4,
    RetryWait = 5,
};

inline const char *dpHotplugActionName(DpHotplugAction a) {
    switch (a) {
        case DpHotplugAction::None: return "none";
        case DpHotplugAction::Connected: return "connected";
        case DpHotplugAction::ConnectFailed: return "connect_failed";
        case DpHotplugAction::Disconnected: return "disconnected";
        case DpHotplugAction::Rejected: return "rejected";
        case DpHotplugAction::RetryWait: return "retry_wait";
    }
    return "unknown";
}

enum class DpHotplugState : uint8_t {
    Idle = 0,
    Connecting = 1,
    Streaming = 2,
    RetryWait = 3,
    Rejected = 4,
};

inline const char *dpHotplugStateName(DpHotplugState s) {
    switch (s) {
        case DpHotplugState::Idle: return "idle";
        case DpHotplugState::Connecting: return "connecting";
        case DpHotplugState::Streaming: return "streaming";
        case DpHotplugState::RetryWait: return "retry_wait";
        case DpHotplugState::Rejected: return "rejected";
    }
    return "unknown";
}

struct DpHotplugConfig {
    uint32_t plugDebounceMs = 200u;
    uint32_t unplugDebounceMs = 20u;
    uint32_t retryInitialMs = 500u;
    uint32_t retryMaxMs = 8000u;
};

struct DpHotplugOps {
    void *ctx = nullptr;
    // Read EC 0xD3 snapshot (cc/mux/pin/hpd/irq) for C0. Return false on a
    // failed read; the manager then treats the connector as not present.
    bool (*readEc)(void *ctx, GkDpEcState &out) = nullptr;
    // Read DPCD caps + EDID (DpGlue::readEdidAndCaps). Called on plug and on
    // every retry, never while streaming.
    bool (*readEdid)(void *ctx, DpEdidReadResult &out) = nullptr;
    // session.onEdid(edid) + session.connect(color); true only when streaming.
    bool (*start)(void *ctx, const DpEdidReadResult &edid) = nullptr;
    // session.disconnect() (PUSH_IDLE -> DPU stop -> link/SBU/owner ->
    // hotplug(0), service retained). Called once on a stable removal.
    void (*stop)(void *ctx) = nullptr;
};

class DpHotplugManager {
public:
    DpHotplugManager() = default;
    DpHotplugManager(const DpHotplugOps &ops,
                     const DpHotplugConfig &cfg = DpHotplugConfig{});
    // Re-bind callbacks/config and clear debounce/backoff state. Does not call
    // stop(); use only at initialization or after external teardown.
    void configure(const DpHotplugOps &ops,
                   const DpHotplugConfig &cfg = DpHotplugConfig{});

    // Call periodically (e.g. 10 ms timer). nowMs is a monotonic millisecond
    // clock (wrap-safe unsigned subtraction). Non-blocking; start/stop/read
    // callbacks may take their own bounded time.
    DpHotplugAction tick(uint32_t nowMs);

    // Clear debounce/backoff without calling stop(); e.g. after external
    // teardown or when the UI asks for a fresh probe.
    void reset();

    DpHotplugState state() const { return state_; }
    bool streaming() const { return state_ == DpHotplugState::Streaming; }
    // Stable classified input: 0 = none, 1 = DP_ONLY, 2 = unsupported (mux3)
    uint8_t stableInput() const { return stableInput_; }
    uint32_t retryAttempts() const { return retryAttempts_; }
    uint32_t connectCount() const { return connectCount_; }
    uint32_t disconnectCount() const { return disconnectCount_; }
    uint32_t failureCount() const { return failureCount_; }
    uint32_t rejectCount() const { return rejectCount_; }
    DpHotplugAction lastAction() const { return lastAction_; }

private:
    static uint8_t classify(uint8_t mux, uint8_t hpd) {
        if (mux == 2u && hpd != 0u) return 1u; // DP_ONLY
        if (mux == 3u) return 2u;              // USB+DP: unsupported
        return 0u;
    }
    uint32_t retryDelay() const;
    DpHotplugAction beginAttempt(uint32_t nowMs);
    void handleStableChange(uint32_t nowMs, uint8_t input);

    DpHotplugOps ops_{};
    DpHotplugConfig cfg_{};
    DpHotplugState state_ = DpHotplugState::Idle;
    uint8_t stableInput_ = 0;
    uint8_t candidateInput_ = 0;
    uint32_t candidateSince_ = 0;
    uint32_t retryAt_ = 0;
    uint32_t retryAttempts_ = 0;
    uint32_t connectCount_ = 0;
    uint32_t disconnectCount_ = 0;
    uint32_t failureCount_ = 0;
    uint32_t rejectCount_ = 0;
    DpHotplugAction lastAction_ = DpHotplugAction::None;
};

} // namespace GaokunDp
