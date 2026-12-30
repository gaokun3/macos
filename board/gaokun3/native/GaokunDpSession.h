// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpSession.h: pure bring-up/teardown/rollback state machine that glues
// the hardware layer (ownership -> SBU -> QMP/link -> DPU -> DP stream) to the
// multi-display provider bridge. Hardware calls are supplied through
// DpSessionOps so this file stays host-testable; the kernel glue implements
// those ops with GaokunDpOwnership/DpSbuMux/DpLinkTrainer/DpDpuPipe/DpStream.
//
// Ordering (Linux msm_atomic + DPU fork, see link-training.md):
//   connect: acquire owner -> SBU -> link prepare -> CR/EQ -> dpu.prepare ->
//            stream.program (MSA/MVID/SEND_VIDEO) -> dpu.kickoff (CTL flush/
//            start, then INTF_TIMING_ENGINE_EN) -> provider.startVideo (publish
//            node+service, hotPlug_notify(1)).
//   disconnect: provider.beginDisconnect (fail pending swaps, hotplug still
//            up) -> stream.stop (PUSH_IDLE) -> dpu.stop (timing off) ->
//            link reset -> SBU restore -> release owner -> hotPlug_notify(0).
//   Any failure before provider.startVideo rolls the hardware path back in
//   reverse order and never creates /arm-io/dispext0 or sends hotplug(1).
#pragma once
#include "GaokunDpProvider.h"

namespace GaokunDp {

enum class DpSessionState : uint8_t {
    Off = 0,
    ModesReady = 1,
    Streaming = 2,
    Error = 3,
};

inline const char *dpSessionStateName(DpSessionState s) {
    switch (s) {
        case DpSessionState::Off: return "off";
        case DpSessionState::ModesReady: return "modes_ready";
        case DpSessionState::Streaming: return "streaming";
        case DpSessionState::Error: return "error";
    }
    return "unknown";
}

struct DpSessionOps {
    void *ctx = nullptr;
    bool (*acquire)(void *ctx) = nullptr; // ownership owner=4; false => busy
    void (*release)(void *ctx) = nullptr;
    bool (*sbuConfigure)(void *ctx, bool reverse) = nullptr;
    void (*sbuRestore)(void *ctx) = nullptr;
    bool (*linkPrepare)(void *ctx) = nullptr; // AHB reset + QMP COM/AUX init
    bool (*linkTrain)(void *ctx, uint32_t &rateKbps, uint8_t &lanes) = nullptr;
    void (*linkReset)(void *ctx) = nullptr; // mainlink off + QMP power down
    bool (*streamProgram)(void *ctx, const DpDisplayMode &mode,
                          uint32_t rateKbps, uint8_t lanes) = nullptr;
    void (*streamStop)(void *ctx) = nullptr; // DP PUSH_IDLE
    bool (*dpuPrepareSolid)(void *ctx, const DpDisplayMode &mode,
                            uint32_t argb) = nullptr;
    bool (*dpuKickoff)(void *ctx) = nullptr;
    void (*dpuStop)(void *ctx) = nullptr;
};

class DpSession {
public:
    DpSession(const DpSessionOps &ops, const DpExtProviderCallbacks &cb,
              const DpDisplayLimits &limits, bool reverse = false);

    void enable();
    bool onEdid(const DpEdidReadResult &edid, bool allowFallback = true);
    // Stream the first-light solid colour. Requires onEdid() success. On
    // failure the hardware path is fully rolled back and state becomes Error.
    bool connect(uint32_t solidColor = 0xff00ff00u);
    void disconnect();
    void shutdown();

    DpSessionState state() const { return state_; }
    bool streaming() const { return state_ == DpSessionState::Streaming; }
    DpExtProvider &provider() { return provider_; }
    const DpExtProvider &provider() const { return provider_; }
    bool currentMode(DpDisplayMode &mode) const;
    const char *lastError() const { return lastError_; }

private:
    bool fail(const char *why);
    void rollback();

    DpSessionOps ops_{};
    DpExtProvider provider_;
    bool reverse_ = false;
    DpSessionState state_ = DpSessionState::Off;
    const char *lastError_ = "ok";
    bool leased_ = false;
    bool sbu_ = false;
    bool linkPrepared_ = false;
    bool linkTrained_ = false;
    bool streamProgrammed_ = false;
    bool dpuPrepared_ = false;
    bool dpuActive_ = false;
};

} // namespace GaokunDp
