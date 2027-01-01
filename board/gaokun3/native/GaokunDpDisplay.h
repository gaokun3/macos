// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpDisplay.h: pure-C++ external-display broker for the second
// IOMobileFramebufferLegacy / WindowServer provider.
//
// This layer owns:
//   * EDID -> mode list (preferred first-class, deduplicated, 1080p60/720p60
//     test-pattern fallback when the sink exposes no DTD);
//   * hotplug state (disconnected -> ready -> streaming) and provider
//     publication notifications (hotPlug_notify / registerService glue lives
//     in the IOKit provider, not here);
//   * mode selection and swap/vsync bookkeeping for the external scanout;
//   * advertise/record mirror-vs-extended preference. Actual arrangement and
//     scaling are WindowServer/CoreDisplay policy once a second
//     IOMobileFramebuffer service is published; this class never pretends to
//     perform compositor layout.
//
// Pure freestanding C++17, fixed-size, no STL/libc/IOKit. Host tests exercise
// this file; the IOKit adapter (M2/M3 kernel glue) maps callbacks to
// IOMobileFramebufferLegacy properties / hotPlug_notify / completeCurrentSwap.
#pragma once
#include <stdint.h>
#include "GaokunDpAux.h"

namespace GaokunDp {

constexpr uint32_t kDpDisplayMaxModes = 8u;
constexpr uint32_t kDpPixelFormatBgra8888 = 0x42475241u; // 'BGRA' memory order

struct DpDisplayMode {
    uint16_t width = 0;
    uint16_t height = 0;
    uint16_t hFrontPorch = 0;
    uint16_t hSyncWidth = 0;
    uint16_t hBackPorch = 0;
    uint16_t hTotal = 0;
    uint16_t vFrontPorch = 0;
    uint16_t vSyncWidth = 0;
    uint16_t vBackPorch = 0;
    uint16_t vTotal = 0;
    uint32_t pixelClockKHz = 0;
    uint32_t refreshMilliHz = 0;
    uint32_t modeId = 0;
    bool hSyncPositive = false;
    bool vSyncPositive = false;
    bool interlaced = false;
    bool preferred = false;
};

struct DpModeList {
    DpDisplayMode modes[kDpDisplayMaxModes] = {};
    uint8_t count = 0;
    uint8_t preferredIndex = 0;
    bool usedFallback = false;
};

inline uint32_t dpModeId(uint16_t w, uint16_t h, uint32_t refreshMilliHz) {
    return ((uint32_t)w << 16) ^ ((uint32_t)h << 4) ^ refreshMilliHz;
}

// Convert parsed EDID modes (DpEdidReadResult from M1) into the provider mode
// list. If no usable DTD exists and allowFallback is true, insert standard
// 1080p60 + 720p60 so a test pattern can still be presented. Returns false
// only when no mode exists and fallback is disabled.
bool dpBuildModeList(const DpEdidReadResult &edid, bool allowFallback,
                     DpModeList &out);

// Accept any valid progressive 2560x1440 preferred EDID timing (no modeline synthesis).
inline bool dpQhdTrialMode(const DpEdidReadResult &edid,DpDisplayMode &out) {
    if (!edid.info.valid || !edid.info.hasPreferredMode ||
        edid.transport != DpAuxStatus::Ok || edid.parse != EdidError::Ok) return false;
    DpModeList list{};
    if (!dpBuildModeList(edid,false,list) || list.preferredIndex>=list.count) return false;
    const auto &m=list.modes[list.preferredIndex];
    if (!m.preferred || m.interlaced || m.width!=2560 || m.height!=1440 ||
        m.hTotal<=2560 || m.vTotal<=1440 || m.pixelClockKHz<150000 || m.pixelClockKHz>350000 ||
        !m.hSyncWidth || !m.vSyncWidth) return false;
    out=m;
    return true;
}

// Capacity filter for the pipe: default covers the live HKC 2560x1440@60
// panel (2-LM DPU path; split 1280 per LM), while a stricter maxWidth<=1080
// selects the 1-LM first-light path. Optional link budget, interlaced policy.
// Returns the remaining count; caller may fall back to 1024x768 if it is 0.
struct DpDisplayLimits {
    uint32_t maxWidth = 2560u;
    uint32_t maxHeight = 1440u;
    uint32_t linkRateKbps = 0u; // 0 = no link budget filter
    uint8_t lanes = 0u;
    uint8_t bitsPerPixel = 24u;
    bool allowInterlaced = false;
};
uint8_t dpApplyDisplayLimits(DpModeList &list, const DpDisplayLimits &limits);

// Standard CEA timing fallbacks (also used by the DPU INTF0 test pattern).
DpDisplayMode dpMode1080p60();
DpDisplayMode dpMode720p60();
// DMT 1024x768@60 (65.0 MHz pixel clock, negative syncs). First-light
// 1-LM DPU INTF0 mode because hdisplay <= 1080 avoids MERGE_3D/2-LM.
DpDisplayMode dpMode1024x768p60();

// 8b/10b link budget (integer only): pixelClockKHz*1000*bpp bits/s vs
// linkRateKbps*lanes*8/10. Conservative, no DSC, no 128b/132b, no FEC.
bool dpModeFitsLink(const DpDisplayMode &mode, uint32_t linkRateKbps,
                    uint8_t lanes, uint8_t bitsPerPixel = 24u);

// CTA-861 VIC -> full mode for common progressive VICs (1/2/3/4/16/17/18/19/
// 31/32/33/34/93/94/95/96/97). Interlaced VICs are deliberately not offered
// (DPU pipe rejects interlaced; DPU timing is progressive). The mode's
// refreshMilliHz is the nominal CTA rate (59.94/60, 50, ...).
bool dpCtaVicMode(uint8_t vic, DpDisplayMode &out);

enum class DpTopology : int32_t {
    Extended = 0,
    Mirror = 1,
};

inline const char *dpTopologyName(DpTopology t) {
    return (t == DpTopology::Mirror) ? "mirror" : "extend";
}

enum class DpDisplayState : int32_t {
    Disconnected = 0,
    Ready = 1,      // EDID parsed, provider may publish/hotplug true
    Streaming = 2,  // link+video active; swaps accepted
    Failed = 3,
};

inline const char *dpDisplayStateName(DpDisplayState s) {
    switch (s) {
        case DpDisplayState::Disconnected: return "disconnected";
        case DpDisplayState::Ready: return "ready";
        case DpDisplayState::Streaming: return "streaming";
        case DpDisplayState::Failed: return "failed";
    }
    return "unknown";
}

enum class DpDisplayError : int32_t {
    Ok = 0,
    NotConnected = 1,
    BadMode = 2,
    NotStreaming = 3,
    SwapRejectedGeometry = 4,
    SwapRejectedFormat = 5,
    SwapRejectedSequence = 6,
    SwapBusy = 7,
    AlreadyStreaming = 8,
};

inline const char *dpDisplayErrorName(DpDisplayError e) {
    switch (e) {
        case DpDisplayError::Ok: return "ok";
        case DpDisplayError::NotConnected: return "not_connected";
        case DpDisplayError::BadMode: return "bad_mode";
        case DpDisplayError::NotStreaming: return "not_streaming";
        case DpDisplayError::SwapRejectedGeometry: return "swap_rejected_geometry";
        case DpDisplayError::SwapRejectedFormat: return "swap_rejected_format";
        case DpDisplayError::SwapRejectedSequence: return "swap_rejected_sequence";
        case DpDisplayError::SwapBusy: return "swap_busy";
        case DpDisplayError::AlreadyStreaming: return "already_streaming";
    }
    return "unknown";
}

struct DpSwapRequest {
    uint32_t sequence = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t strideBytes = 0;
    uint32_t format = kDpPixelFormatBgra8888;
    uint64_t surfaceId = 0;
};

struct DpDisplayCallbacks {
    void *ctx = nullptr;
    // Called when the provider should publish/withdraw the display. `connected`
    // maps to IOMobileFramebufferLegacy::hotPlug_notify(state) (1/0).
    void (*onHotplug)(void *ctx, bool connected, uint32_t modeCount,
                      uint8_t preferredIndex) = nullptr;
    // Selected mode changed (including the first mode after connect).
    void (*onModeChanged)(void *ctx, const DpDisplayMode &mode) = nullptr;
    // A pending swap retired (success) or was discarded on disconnect (false).
    void (*onSwapComplete)(void *ctx, uint32_t sequence, bool success) = nullptr;
    // VSync tick to forward to the compositor (ns, monotonic).
    void (*onVsync)(void *ctx, uint64_t timestampNs) = nullptr;
    void (*onTopologyChanged)(void *ctx, DpTopology topology) = nullptr;
};

struct DpDisplayStatus {
    DpDisplayState state = DpDisplayState::Disconnected;
    bool published = false;
    bool linkUp = false;
    DpTopology topology = DpTopology::Extended;
    DpDisplayError lastError = DpDisplayError::Ok;
    uint8_t modeCount = 0;
    uint8_t preferredIndex = 0;
    uint8_t currentModeIndex = 0;
    uint32_t vsyncCount = 0;
    uint32_t swapsAccepted = 0;
    uint32_t swapsCompleted = 0;
    uint32_t swapsRejected = 0;
    uint32_t swapsBusy = 0;
    uint32_t pendingSequence = 0;
    uint32_t lastCompletedSequence = 0;
    uint32_t topologyChanges = 0;
};

class DpDisplayBroker {
public:
    DpDisplayBroker() = default;
    explicit DpDisplayBroker(const DpDisplayCallbacks &callbacks)
        : callbacks_(callbacks) {}

    void setCallbacks(const DpDisplayCallbacks &callbacks) {
        callbacks_ = callbacks;
    }

    // Hotplug-in with a previously read EDID (M1 result). Builds the mode
    // list, publishes the display and selects the preferred mode. Returns
    // true when at least one mode exists (EDID modes or fallback).
    bool onEdid(const DpEdidReadResult &edid, bool allowFallback = true,
                const DpDisplayLimits *limits = nullptr);

    // Hotplug-out. Pending swap is completed as failed, then hotplug(false).
    void onDisconnect();
    void cancelPendingSwap();

    // Mode selection by list index. In Ready the new mode is recorded and
    // onModeChanged fires; in Streaming the caller must reprogram video
    // before swapping (broker only records the requested mode and notifies).
    bool selectMode(uint32_t index);

    // Call after link training + video pipeline are live. Publishes hotplug
    // true if not yet done and moves Ready -> Streaming.
    DpDisplayError startVideo();
    void stopVideo();

    // Present a compositor swap. Geometry/format must match the current mode.
    // Accepted swaps stay pending until onVsync() retires them; only one
    // pending swap is tracked in this first cut (WindowServer's transport
    // adapts its request queue in the IOKit provider).
    bool submitSwap(const DpSwapRequest &request);

    // VSync tick: completes a pending swap then forwards the tick. Timestamp
    // is monotonic nanoseconds supplied by the provider's vsync source.
    void onVsync(uint64_t timestampNs);

    // Mirror/extended is WindowServer policy; record and advertise the
    // preference. Allowed in Ready/Streaming.
    bool setTopology(DpTopology topology);

    const DpModeList &modes() const { return modes_; }
    const DpDisplayStatus &status() const { return status_; }
    DpDisplayState state() const { return status_.state; }
    bool published() const { return status_.published; }
    bool currentMode(DpDisplayMode &out) const;

private:
    void emitHotplug(bool connected);
    void markError(DpDisplayError e) { status_.lastError = e; }

    DpDisplayCallbacks callbacks_{};
    DpModeList modes_{};
    DpDisplayStatus status_{};
    uint32_t pendingSeq_ = 0;
    bool swapPending_ = false;
};

} // namespace GaokunDp
