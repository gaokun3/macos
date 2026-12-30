// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunDpScanout.h"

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

    // Advertise only the exact DTD already programmed by the board.
    bool connect(const DpEdidReadResult &edid, unsigned index,
                 const DpScanSlot &front,const DpScanSlot &back,void *ctx,DpScanout::Sync sync,
                 bool allowSingleSlot = false) {
        if (token_ || closing_ || !hooks_.stage || !hooks_.publish || !hooks_.notify ||
            !hooks_.ready || !edidReadOk(edid) || !edid.info.valid ||
            index>=edid.info.modeCount || index>=sizeof(edid.info.modes)/sizeof(edid.info.modes[0]))
            return false;
        auto single=edid;
        single.info.modes[0]=edid.info.modes[index];
        single.info.preferredMode=single.info.modes[0];
        single.info.modeCount=1;
        single.info.hasPreferredMode=true;
        single.info.preferredModeIndex=0;
        provider_.enable();
        if (!provider_.onEdid(single,false) || !scan_.bind(front,back,ctx,sync,allowSingleSlot)) return false;
        token_=scan_.epoch();
        seq_=0;lastSubmit_=0;
        if (provider_.startVideo()==DpExtRegError::Ok) return true;
        token_=0;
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
        closing_=true;
        return scan_.detach();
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
};
DesktopHooks nativeDesktopHooks(void *ctx,bool (*ready)(void *,void *));
bool nativeDesktopConnect(DpDesktop &,const NativeDesktopInput &);
bool nativeDesktopFrame(uint32_t token,uint64_t absolute,uint64_t continuous);
bool nativeDesktopStopFetch();
bool nativeDesktopFinishDisconnect();
}
