// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunDpProvider.h"
#include "GaokunDpDpu.h"

namespace GaokunDp {

// Board integration owns and pins two distinct external-display mappings from
// before prepareLinear until hardware stop is confirmed. Never interpret a
// WindowServer surface identifier as an IOVA. All calls on one serial worker.
struct DpScanSlot {
    uint8_t *cpu;
    size_t capacity;
    uint32_t iova;
    uint32_t stride;
    bool rgb565 = false;
};

class DpScanout {
public:
    using Sync = bool (*)(void *, const DpScanSlot &, size_t);
    DpScanout(DpExtProvider &provider, DpDpuPipe &pipe)
        : provider_(provider), pipe_(pipe) {}

    // The board has already programmed and latched slot A. A valid cache
    // maintenance callback is mandatory, including for coherent allocations.
    bool bind(DpScanSlot a, DpScanSlot b, void *ctx, Sync sync, bool allowSingleSlot = false) {
        const auto &hw = pipe_.last();
        DpDisplayMode m{};
        if (bound_ || blocked_ || !sync || !pipe_.active() || hw.solid ||
            !provider_.broker().currentMode(m) || hw.width != m.width ||
            hw.height != m.height || hw.iova != a.iova || hw.strideBytes != a.stride ||
            !valid(a,m) || !valid(b,m) || a.stride != b.stride) return false;
        const size_t bytes = size_t(a.stride) * m.height;
        const bool identical = (a.iova == b.iova && a.cpu == b.cpu);
        if (!(allowSingleSlot && identical) &&
            (overlaps(a.iova,b.iova,bytes) ||
             overlaps(uintptr_t(a.cpu),uintptr_t(b.cpu),bytes))) return false;
        slots_[0]=a; slots_[1]=b; front_=0; ctx_=ctx; sync_=sync;
        bound_=true;
        if (++epoch_ == 0) ++epoch_;
        return true;
    }
    uint32_t epoch() const { return bound_ ? epoch_ : 0; }
    bool blocked() const { return blocked_; }

    // Source is a read-only CPU mapping of a linear BGRA IOSurface. A failed
    // flip can leave either slot in use: prohibit reuse until DPU teardown.
    bool present(uint32_t token, const DpSwapRequest &r,
                 const uint8_t *src, size_t length) {
        if (!bound_ || token != epoch_ || !src || !r.surfaceId || !pipe_.active() ||
            r.width != pipe_.last().width || r.height != pipe_.last().height ||
            r.format != kDpPixelFormatBgra8888 || !r.height ||
            r.strideBytes < r.width*4u || (r.strideBytes & 3u) ||
            uint64_t(r.height-1u)*r.strideBytes + r.width*4u > length ||
            length > UINTPTR_MAX-uintptr_t(src)) return false;
        const auto &back=slots_[front_^1u];
        const size_t bytes=size_t(back.stride)*r.height;
        if (uintptr_t(src)<uintptr_t(back.cpu)+bytes &&
            uintptr_t(back.cpu)<uintptr_t(src)+length) return false;
        if (!provider_.submitSwap(r)) return false;
        if (back.rgb565) {
            for (uint32_t y=0;y<r.height;++y) {
                const uint32_t *in=reinterpret_cast<const uint32_t *>(src+size_t(y)*r.strideBytes);
                uint16_t *out=reinterpret_cast<uint16_t *>(back.cpu+size_t(y)*back.stride);
                for (uint32_t x=0;x<r.width;++x) {
                    const uint32_t p=in[x];
                    out[x]=uint16_t(((p>>8)&0xf800u)|((p>>5)&0x07e0u)|((p>>3)&0x1fu));
                }
            }
        } else {
            for (uint32_t y=0;y<r.height;++y)
                __builtin_memcpy(back.cpu+size_t(y)*back.stride,
                                 src+size_t(y)*r.strideBytes,size_t(r.width)*4u);
        }
        if (!sync_(ctx_,back,bytes) ||
            pipe_.flipLinear(back.iova,back.stride)!=DpDpuError::Ok) {
            bound_=false; blocked_=true;
            provider_.beginDisconnect();
            return false;
        }
        front_^=1u;
        latched_=r.sequence;
        return true;
    }
    // Same as present(), converting 64-bit RGBA half-float ('RGhA') rows to
    // linear BGRA8888 directly into the back scanout buffer via a 32768-entry LUT.
    bool presentHalf(uint32_t token, const DpSwapRequest &r,
                     const uint8_t *src, size_t length, const uint8_t *halfLut) {
        if (!bound_ || token != epoch_ || !src || !halfLut || !r.surfaceId || !pipe_.active() ||
            r.width != pipe_.last().width || r.height != pipe_.last().height ||
            !r.height || r.strideBytes < r.width*8u || (r.strideBytes & 7u) ||
            uint64_t(r.height-1u)*r.strideBytes + r.width*8u > length ||
            length > UINTPTR_MAX-uintptr_t(src)) return false;
        const auto &back=slots_[front_^1u];
        const size_t bytes=size_t(back.stride)*r.height;
        if (uintptr_t(src)<uintptr_t(back.cpu)+bytes &&
            uintptr_t(back.cpu)<uintptr_t(src)+length) return false;
        DpSwapRequest norm=r;
        norm.format=kDpPixelFormatBgra8888;
        norm.strideBytes=r.width*4u;
        if (!provider_.submitSwap(norm)) return false;
        if (back.rgb565) {
            auto cvt = [halfLut](uint64_t p) -> uint64_t {
                const uint32_t rv=(p&0x8000u)?0u:halfLut[p&0x7fffu];
                const uint32_t gv=((p>>16)&0x8000u)?0u:halfLut[(p>>16)&0x7fffu];
                const uint32_t bv=((p>>32)&0x8000u)?0u:halfLut[(p>>32)&0x7fffu];
                return uint64_t(((rv&0xf8u)<<8)|((gv&0xfcu)<<3)|(bv>>3));
            };
            for (uint32_t y=0;y<r.height;++y) {
                const uint64_t *in=reinterpret_cast<const uint64_t *>(src+size_t(y)*r.strideBytes);
                uint16_t *out=reinterpret_cast<uint16_t *>(back.cpu+size_t(y)*back.stride);
                uint32_t x=0;
                if ((uintptr_t(out) & 7u) == 0u) {
                    auto *out64 = reinterpret_cast<uint64_t *>(out);
                    for (; x + 4u <= r.width; x += 4u) {
                        out64[x >> 2] = cvt(in[x]) |
                                        (cvt(in[x + 1u]) << 16) |
                                        (cvt(in[x + 2u]) << 32) |
                                        (cvt(in[x + 3u]) << 48);
                    }
                }
                for (; x < r.width; ++x) out[x] = uint16_t(cvt(in[x]));
            }
        } else {
            for (uint32_t y=0;y<r.height;++y) {
                const uint64_t *in=reinterpret_cast<const uint64_t *>(src+size_t(y)*r.strideBytes);
                uint32_t *out=reinterpret_cast<uint32_t *>(back.cpu+size_t(y)*back.stride);
                for (uint32_t x=0;x<r.width;++x) {
                    const uint64_t p=in[x];
                    const uint32_t rv=(p&0x8000u)?0u:halfLut[p&0x7fffu];
                    const uint32_t gv=((p>>16)&0x8000u)?0u:halfLut[(p>>16)&0x7fffu];
                    const uint32_t bv=((p>>32)&0x8000u)?0u:halfLut[(p>>32)&0x7fffu];
                    out[x]=0xff000000u|(rv<<16)|(gv<<8)|bv;
                }
            }
        }
        if (!sync_(ctx_,back,bytes) ||
            pipe_.flipLinear(back.iova,back.stride)!=DpDpuError::Ok) {
            bound_=false; blocked_=true;
            provider_.beginDisconnect();
            return false;
        }
        front_^=1u;
        latched_=r.sequence;
        return true;
    }
    // Invoke from the serialized frame interrupt consumer, never a timer.
    bool vsync(uint32_t token,uint64_t timestamp) {
        if (!bound_ || epoch_!=token || !pipe_.active() || timestamp<=lastStamp_ ||
            provider_.broker().status().pendingSequence!=latched_) return false;
        lastStamp_=timestamp;
        latched_=0;
        provider_.onVsync(timestamp);
        return true;
    }
    // Keep mappings pinned on failure. A separate link owner stops the DP
    // stream and calls finishDisconnect after the DPU has drained.
    bool detach() {
        if (!bound_ && !blocked_) return true;
        bound_=false;
        provider_.beginDisconnect();
        blocked_=pipe_.stop()!=DpDpuError::Ok;
        latched_=0; lastStamp_=0;
        return !blocked_;
    }
private:
    static bool valid(const DpScanSlot &s,const DpDisplayMode &m) {
        const uint64_t n=uint64_t(s.stride)*m.height;
        const uint32_t bpp=s.rgb565?2u:4u;
        return s.cpu && s.iova && !(s.iova&3u) && !(s.stride&3u) &&
            s.stride>=uint32_t(m.width)*bpp && s.stride<=65535u &&
            n && n<=s.capacity && n<=UINTPTR_MAX-uintptr_t(s.cpu) &&
            uint64_t(s.iova)+n <= (1ull<<32);
    }
    static bool overlaps(uint64_t a,uint64_t b,size_t n) {
        return a<b+n && b<a+n;
    }
    DpExtProvider &provider_;
    DpDpuPipe &pipe_;
    DpScanSlot slots_[2]{};
    void *ctx_=nullptr;
    Sync sync_=nullptr;
    uint32_t front_=0,epoch_=0,latched_=0;
    uint64_t lastStamp_=0;
    bool bound_=false,blocked_=false;
};
} // namespace GaokunDp
