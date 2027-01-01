// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpHotplug.cpp: HPD/EC debounce and connect-retry state machine.

#include "GaokunDpHotplug.h"

namespace GaokunDp {

DpHotplugManager::DpHotplugManager(const DpHotplugOps &ops,
                                   const DpHotplugConfig &cfg)
    : ops_(ops), cfg_(cfg) {}

void DpHotplugManager::configure(const DpHotplugOps &ops,
                                 const DpHotplugConfig &cfg) {
    ops_ = ops;
    cfg_ = cfg;
    reset();
}

uint32_t DpHotplugManager::retryDelay() const {
    uint32_t d = cfg_.retryInitialMs;
    for (uint32_t i = 1u; i < retryAttempts_ && d < cfg_.retryMaxMs; ++i) {
        if (d > cfg_.retryMaxMs / 2u) {
            d = cfg_.retryMaxMs;
            break;
        }
        d *= 2u;
    }
    if (d > cfg_.retryMaxMs) d = cfg_.retryMaxMs;
    return d;
}

DpHotplugAction DpHotplugManager::beginAttempt(uint32_t nowMs) {
    state_ = DpHotplugState::Connecting;
    DpEdidReadResult edid{};
    if (ops_.readEdid == nullptr || !ops_.readEdid(ops_.ctx, edid)) {
        ++failureCount_;
        retryAttempts_ = (retryAttempts_ == 0u) ? 1u : retryAttempts_ + 1u;
        state_ = DpHotplugState::RetryWait;
        retryAt_ = nowMs + retryDelay();
        lastAction_ = DpHotplugAction::ConnectFailed;
        return lastAction_;
    }
    if (ops_.start != nullptr && ops_.start(ops_.ctx, edid)) {
        state_ = DpHotplugState::Streaming;
        retryAttempts_ = 0u;
        ++connectCount_;
        lastAction_ = DpHotplugAction::Connected;
        return lastAction_;
    }
    ++failureCount_;
    retryAttempts_ = (retryAttempts_ == 0u) ? 1u : retryAttempts_ + 1u;
    state_ = DpHotplugState::RetryWait;
    retryAt_ = nowMs + retryDelay();
    lastAction_ = DpHotplugAction::ConnectFailed;
    return lastAction_;
}

DpHotplugAction DpHotplugManager::tick(uint32_t nowMs) {
    if (ops_.readEc == nullptr || ops_.readEdid == nullptr ||
        ops_.start == nullptr || ops_.stop == nullptr) {
        lastAction_ = DpHotplugAction::None;
        return lastAction_;
    }
    GkDpEcState ec{};
    uint8_t raw = 0u;
    if (ops_.readEc(ops_.ctx, ec) && ec.valid) raw = classify(ec.mux, ec.hpd);

    if (raw != candidateInput_) {
        candidateInput_ = raw;
        candidateSince_ = nowMs;
    }
    // Plug uses plugDebounceMs; any removal/unsupported transition uses the
    // shorter unplug debounce. EC read failure maps to raw=0 (fail-safe).
    const uint32_t need = (stableInput_ == 1u) ? cfg_.unplugDebounceMs
                                               : cfg_.plugDebounceMs;
    if (candidateInput_ != stableInput_ &&
        (uint32_t)(nowMs - candidateSince_) >= need) {
        const uint8_t next = candidateInput_;
        stableInput_ = next;
        if (next == 1u) {
            retryAttempts_ = 0u;
            return beginAttempt(nowMs);
        }
        const bool wasActive = (state_ == DpHotplugState::Streaming ||
                                state_ == DpHotplugState::Connecting ||
                                state_ == DpHotplugState::RetryWait);
        if (wasActive) {
            if (ops_.stop) ops_.stop(ops_.ctx);
            ++disconnectCount_;
        }
        retryAttempts_ = 0u;
        if (next == 2u) {
            state_ = DpHotplugState::Rejected;
            ++rejectCount_;
            lastAction_ = DpHotplugAction::Rejected;
        } else {
            state_ = DpHotplugState::Idle;
            lastAction_ = wasActive ? DpHotplugAction::Disconnected
                                    : DpHotplugAction::None;
        }
        return lastAction_;
    }
    if (state_ == DpHotplugState::RetryWait && stableInput_ == 1u &&
        (int32_t)(nowMs - retryAt_) >= 0) {
        return beginAttempt(nowMs);
    }
    lastAction_ = DpHotplugAction::None;
    return lastAction_;
}

void DpHotplugManager::reset() {
    state_ = DpHotplugState::Idle;
    stableInput_ = 0u;
    candidateInput_ = 0u;
    candidateSince_ = 0u;
    retryAt_ = 0u;
    retryAttempts_ = 0u;
    lastAction_ = DpHotplugAction::None;
}

} // namespace GaokunDp
