// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpSession.cpp: bring-up/teardown ordering, rollback and provider glue.

#include "GaokunDpSession.h"

namespace GaokunDp {

DpSession::DpSession(const DpSessionOps &ops, const DpExtProviderCallbacks &cb,
                     const DpDisplayLimits &limits, bool reverse)
    : ops_(ops), provider_(cb, limits), reverse_(reverse) {}

void DpSession::enable() { provider_.enable(); }

bool DpSession::onEdid(const DpEdidReadResult &edid, bool allowFallback) {
    if (state_ == DpSessionState::Streaming) {
        lastError_ = "streaming";
        return false;
    }
    if (!provider_.onEdid(edid, allowFallback)) {
        lastError_ = "bad_edid";
        state_ = DpSessionState::Error;
        return false;
    }
    lastError_ = "ok";
    state_ = DpSessionState::ModesReady;
    return true;
}

bool DpSession::currentMode(DpDisplayMode &mode) const {
    return provider_.broker().currentMode(mode);
}

bool DpSession::fail(const char *why) {
    lastError_ = why;
    rollback();
    state_ = DpSessionState::Error;
    return false;
}

void DpSession::rollback() {
    // Reverse of bring-up. PUSH_IDLE before DPU timing off, then link/SBU/
    // owner release; never touch node/service because the provider has not
    // been published before startVideo().
    if (streamProgrammed_) {
        if (ops_.streamStop) ops_.streamStop(ops_.ctx);
        streamProgrammed_ = false;
    }
    if (dpuPrepared_ || dpuActive_) {
        if (ops_.dpuStop) ops_.dpuStop(ops_.ctx);
    }
    dpuPrepared_ = false;
    dpuActive_ = false;
    if (linkTrained_ || linkPrepared_) {
        if (ops_.linkReset) ops_.linkReset(ops_.ctx);
    }
    linkTrained_ = false;
    linkPrepared_ = false;
    if (sbu_) {
        if (ops_.sbuRestore) ops_.sbuRestore(ops_.ctx);
        sbu_ = false;
    }
    if (leased_) {
        if (ops_.release) ops_.release(ops_.ctx);
        leased_ = false;
    }
}

bool DpSession::connect(uint32_t solidColor) {
    if (state_ == DpSessionState::Streaming) return true;
    if (provider_.broker().modes().count == 0u) return fail("no_modes");
    DpDisplayMode mode;
    if (!currentMode(mode)) return fail("no_mode");

    if (!ops_.acquire || !ops_.release || !ops_.sbuConfigure ||
        !ops_.sbuRestore || !ops_.linkPrepare || !ops_.linkTrain ||
        !ops_.linkReset || !ops_.streamProgram || !ops_.streamStop ||
        !ops_.dpuPrepareSolid || !ops_.dpuKickoff || !ops_.dpuStop)
        return fail("ops_missing");

    // 1. Exclusive DP owner=4 (blocks Cover/Store USB3 starts), then SBU.
    if (!ops_.acquire(ops_.ctx)) return fail("acquire");
    leased_ = true;
    sbu_ = true;
    if (!ops_.sbuConfigure(ops_.ctx, reverse_)) return fail("sbu");

    // 2. QMP COM/AUX + DP host reset, then CR/EQ training.
    linkPrepared_ = true;
    if (!ops_.linkPrepare(ops_.ctx)) return fail("link_prepare");
    uint32_t rate = 0;
    uint8_t lanes = 0;
    if (!ops_.linkTrain(ops_.ctx, rate, lanes)) return fail("link_train");
    linkTrained_ = true;

    // 3. DPU prepare (INTF timing/VIG/LM/CTL layers; timing engine still off).
    dpuPrepared_ = true;
    if (!ops_.dpuPrepareSolid(ops_.ctx, mode, solidColor))
        return fail("dpu_prepare");

    // 4. DP controller stream: MSA/MVID/NVID/TU + SEND_VIDEO.
    streamProgrammed_ = true;
    if (!ops_.streamProgram(ops_.ctx, mode, rate, lanes))
        return fail("stream_program");

    // 5. Commit tail: CTL flush/start, then INTF timing engine + first frame.
    if (!ops_.dpuKickoff(ops_.ctx)) return fail("dpu_kickoff");
    dpuActive_ = true;

    // 6. Only now expose /arm-io/dispext0 + service and hotplug(1).
    if (provider_.startVideo() != DpExtRegError::Ok)
        return fail("provider_start");

    lastError_ = "ok";
    state_ = DpSessionState::Streaming;
    return true;
}

void DpSession::disconnect() {
    if (state_ != DpSessionState::Streaming && !leased_ && !streamProgrammed_ &&
        !dpuPrepared_ && !dpuActive_ && !linkPrepared_ && !linkTrained_ &&
        !sbu_) {
        if (state_ == DpSessionState::ModesReady)
            state_ = DpSessionState::Off;
        return;
    }
    // Fail/drain pending swaps while hotplug is still logically up; do not
    // send hotplug(0) until the DPU/stream/link are stopped.
    provider_.beginDisconnect();
    if (streamProgrammed_) {
        if (ops_.streamStop) ops_.streamStop(ops_.ctx);
        streamProgrammed_ = false;
    }
    if (dpuActive_ || dpuPrepared_) {
        if (ops_.dpuStop) ops_.dpuStop(ops_.ctx);
    }
    dpuActive_ = false;
    dpuPrepared_ = false;
    if (linkTrained_ || linkPrepared_) {
        if (ops_.linkReset) ops_.linkReset(ops_.ctx);
    }
    linkTrained_ = false;
    linkPrepared_ = false;
    if (sbu_) {
        if (ops_.sbuRestore) ops_.sbuRestore(ops_.ctx);
        sbu_ = false;
    }
    if (leased_) {
        if (ops_.release) ops_.release(ops_.ctx);
        leased_ = false;
    }
    provider_.finishDisconnect();
    state_ = DpSessionState::Off;
    lastError_ = "disconnected";
}

void DpSession::shutdown() {
    disconnect();
    provider_.shutdown();
    state_ = DpSessionState::Off;
    lastError_ = "shutdown";
}

} // namespace GaokunDp
