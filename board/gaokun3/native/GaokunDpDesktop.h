// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunDpScanout.h"
#include "GaokunDpModeSwitch.h"

namespace GaokunDp {
// Persistent board object. First connect on a board worker, subsequent calls
// serialized by the external framebuffer work loop. Never call from an ISR.
struct DesktopHooks {
    void *ctx = nullptr;
    bool (*stage)(void *,const DpModeList &,const DpTimingElement *,uint8_t,
                  const char *,const DpEdidReadResult *) = nullptr;
    bool (*publish)(void *,bool) = nullptr;
    void (*notify)(void *,bool) = nullptr;
    // Return true only for an uncompressed, CPU-readable, producer-complete
    // IOSurface. Missing fence support must never be interpreted as ready.
    bool (*ready)(void *,void *) = nullptr;
};

class DpDesktop {
    DesktopHooks hooks_;
    DpExtProvider provider_;
    DpScanout scan_;
    uint32_t token_=0;
    uint32_t seq_=0;
    bool closing_=false;
    uint64_t lastSubmit_=0;
    DesktopControl control_{};
    static DpExtProviderCallbacks callbacks(const DesktopHooks &h) {
        DpExtProviderCallbacks c{};
        c.ctx=h.ctx;
        c.publishProperties=h.stage;
        c.publishNodeAndService=h.publish;
        c.hotplugNotify=h.notify;
        return c;
    }
public:
    DpDesktop(DpDpuPipe &pipe,const DesktopHooks &hooks,const DpDisplayLimits &limits)
        :hooks_(hooks),provider_(callbacks(hooks),limits),scan_(provider_,pipe) {}
    DpDesktop(const DpDesktop &)=delete;
    DpDesktop &operator=(const DpDesktop &)=delete;

    // Start with the programmed timing. A live native controller may also
    // publish the validated 1080p60 timing from this sink.
    bool dynamic() const { return control_.change!=nullptr; }
    bool mode(unsigned index,DpDisplayMode &m) const {
        const auto &modes=provider_.broker().modes();
        if (index>=modes.count) return false;
        m=modes.modes[index];
        return true;
    }
    bool canRetime(unsigned index) const {
        DpDisplayMode m{};
        return token_ && !closing_ && dynamic() && mode(index,m) && scan_.canRetime(m);
    }
    void cancelPendingSwap() { scan_.cancelPendingSwap(); }
    RetimeResult retime(unsigned index) {
        DpDisplayMode before{},next{};
        if (pending()) return RetimeResult::Busy;
        if (!canRetime(index) || !mode(index,next) ||
            !provider_.broker().currentMode(before)) return RetimeResult::Invalid;
        if (provider_.broker().status().currentModeIndex==index) return RetimeResult::Ok;
        const auto rc=control_.change(control_.ctx,before,next);
        if (rc!=RetimeResult::Ok) return rc;
        if (!provider_.selectMode(index)) {
            const auto undo=control_.change(control_.ctx,next,before);
            return undo==RetimeResult::Ok ? RetimeResult::Restored : RetimeResult::Lost;
        }
        return RetimeResult::Ok;
    }
    bool connect(const DpEdidReadResult &edid, unsigned index,
                 const DpScanSlot &front,const DpScanSlot &back,void *ctx,DpScanout::Sync sync,
                 bool allowSingleSlot = false, DesktopControl control = {}) {
        if (token_ || closing_ || !hooks_.stage || !hooks_.publish || !hooks_.notify ||
            !hooks_.ready || !edidReadOk(edid) || !edid.info.valid ||
            index>=edid.info.modeCount || edid.info.modeCount>kEdidMaxModes)
            return false;
        auto single=edid;
        // Keep alternate DTDs as well as CTA modes when the board can
        // actually change timing. A static/preview pipe offers only its mode.
        if (!control.change) {
            single.info.modes[0]=edid.info.modes[index];
            single.info.modeCount=1;
            index=0;
        }
        single.info.preferredMode=single.info.modes[index];
        single.info.hasPreferredMode=true;
        single.info.preferredModeIndex=uint8_t(index);
        control_=control;
        provider_.enable();
        if (!provider_.onEdid(single,false) || !scan_.bind(front,back,ctx,sync,allowSingleSlot)) {
            control_={};
            return false;
        }
        token_=scan_.epoch();
        seq_=0;lastSubmit_=0;
        if (provider_.startVideo()==DpExtRegError::Ok) return true;
        token_=0;
        control_={};
        closing_=!scan_.detach();
        return false;
    }
    uint32_t token() const {return token_;}
    bool blocked() const {return scan_.blocked();}
    bool ready(void *surface) const {
        return token_ && surface && !pending() && hooks_.ready(hooks_.ctx,surface);
    }
    bool pending() const {return provider_.broker().status().pendingSequence!=0;}
    bool present(uint32_t token,void *surface,uint32_t stride,const uint8_t *data,
                 size_t size,uint64_t stamp) {
        DpDisplayMode m{};
        if (!token || token!=token_ || !stamp || !ready(surface) ||
            !provider_.broker().currentMode(m) || seq_==UINT32_MAX) return false;
        DpSwapRequest r{};
        r.width=m.width;r.height=m.height;r.strideBytes=stride;
        r.sequence=++seq_;r.surfaceId=seq_; // opaque identifier only
        if (!scan_.present(token,r,data,size)) return false;
        lastSubmit_=stamp;
        return true;
    }
    bool presentHalf(uint32_t token,void *surface,uint32_t stride,const uint8_t *data,
                     size_t size,uint64_t stamp,const uint8_t *halfLut) {
        DpDisplayMode m{};
        if (!token || token!=token_ || !stamp || !halfLut || !ready(surface) ||
            !provider_.broker().currentMode(m) || seq_==UINT32_MAX) return false;
        DpSwapRequest r{};
        r.width=m.width;r.height=m.height;r.strideBytes=stride;
        r.sequence=++seq_;r.surfaceId=seq_;
        if (!scan_.presentHalf(token,r,data,size,halfLut)) return false;
        lastSubmit_=stamp;
        return true;
    }
    bool frame(uint32_t token,uint64_t stamp) {
        return token && token==token_ && stamp>lastSubmit_ && scan_.vsync(token,stamp);
    }
    // Board must stop stream/link between these two calls. If false, retain
    // both DMA mappings and retry shutdown before another connect.
    bool stopFetch() {
        token_=0;
        control_={};
        closing_=true;
        const bool stopped=scan_.detach();
        // A stuck fetch still owns its memory, but never a visible desktop.
        // beginDisconnect has already revoked the epoch. Notify exactly once.
        if (!stopped) provider_.finishDisconnect();
        return stopped;
    }
    bool finishDisconnect() {
        if (!closing_ || blocked()) return false;
        provider_.finishDisconnect();
        closing_=false;
        return true;
    }
};
} // namespace GaokunDp

namespace GaokunDp {
// Single persistent DpDesktop instance and board-owned DpDpuPipe. Invoke
// these on the serialized DP worker, not from EC callbacks or the VBlank ISR.
struct NativeDesktopInput {
    const DpEdidReadResult *edid;
    unsigned index;
    DpScanSlot front,back;
    void *ctx;
    DpScanout::Sync sync;
    bool allowSingleSlot = false;
    DesktopControl control{};
};
DesktopHooks nativeDesktopHooks(void *ctx,bool (*ready)(void *,void *));
bool nativeDesktopConnect(DpDesktop &,const NativeDesktopInput &);
// Work-loop owned, reset on each real attach. Count swaps separately from VBlank.
struct DesktopActivity {
    uint32_t ticks=0,submitted=0,completed=0,notifications=0;
    uint32_t width=0,height=0,timing=0,switches=0,failures=0,cancelled=0;
    bool retry(bool pending) {
        if (submitted || completed) return false;
        if (ticks<120u) ++ticks;
        else return false;
        return !pending && (ticks==30u || ticks==120u);
    }
};
bool nativeDesktopFrame(uint32_t token,uint64_t absolute,uint64_t continuous,DesktopActivity *stats=nullptr);
bool nativeDesktopStopFetch();
bool nativeDesktopFinishDisconnect();
}
