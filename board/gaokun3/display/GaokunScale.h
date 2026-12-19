// SPDX-License-Identifier: BSD-2-Clause-Patent
// The channel interpolation follows GopScale.h in onepluspad-2pro-macos
// a7d97d915a5b6a8b1b5a2fd35abec824da023beb, specialized for weight 128.
// Copyright (c) 2026 yzddMr6 and contributors. See LICENSE-oneplus.
#pragma once
#include "NativeLegacyRequest.h"

namespace gkpanel {
inline unsigned ratio(const uint32_t *src,const uint32_t *dst,uint32_t w,uint32_t h) {
    if (!w || !h || w>16384 || h>16384 || src[0] || src[1] || dst[0] || dst[1] ||
        dst[2]!=w || dst[3]!=h) return 0;
    if (src[2]==w && src[3]==h) return 1;
    return w<=8192 && h<=8192 && src[2]==2*w && src[3]==2*h ? 2 : 0;
}

struct Rect { uint32_t x, y, w, h; };

inline bool swapRects(const uint32_t *src,const uint32_t *dst,uint32_t w,uint32_t h,
                      Rect &s,Rect &d,unsigned &scale) {
    s={}; d={}; scale=0;
    if (!w || !h || w>16384 || h>16384 ||
        !src[2] || !src[3] || src[0]>8192 || src[1]>8192 ||
        src[2]>8192 || src[3]>8192 ||
        uint64_t(src[0])+src[2]>8192 || uint64_t(src[1])+src[3]>8192 ||
        !dst[2] || !dst[3] ||
        uint64_t(dst[0])+dst[2]>w || uint64_t(dst[1])+dst[3]>h)
        return false;
    s={src[0],src[1],src[2],src[3]};
    d={dst[0],dst[1],dst[2],dst[3]};
    if (!s.x && !s.y && !d.x && !d.y && d.w==w && d.h==h) {
        if (s.w==w && s.h==h) scale=1;
        else if (w<=8192 && h<=8192 && s.w==2*w && s.h==2*h) scale=2;
    }
    return true;
}

inline uint32_t mean(uint32_t a,uint32_t b) {
    uint32_t rb=((a&0xff00ffu)+(b&0xff00ffu)+0x10001u)>>1;
    uint32_t g=((a&0xff00u)+(b&0xff00u)+0x100u)>>1;
    return 0xff000000u | (rb&0xff00ffu) | (g&0xff00u);
}

template <typename Pixel>
inline uint32_t bgra(Pixel p,const uint8_t *lut) {
    if constexpr (sizeof(Pixel)==4) return static_cast<uint32_t>(p);
    else {
        // RGhA, using the display driver's existing transfer function.
        uint32_t r=p&65535u,g=(p>>16)&65535u,b=(p>>32)&65535u;
        return 0xff000000u | ((r>=32768?0u:uint32_t(lut[r]))<<16) |
            ((g>=32768?0u:uint32_t(lut[g]))<<8) | (b>=32768?0u:uint32_t(lut[b]));
    }
}

template <typename Pixel>
inline bool reduce(volatile void *dst,uint64_t dstBytes,uint64_t dstPitch,
                   const void *src,uint64_t srcBytes,uint64_t srcPitch,
                   uint32_t w,uint32_t h,const uint8_t *lut,uint64_t &lit) {
    static_assert(sizeof(Pixel)==4 || sizeof(Pixel)==8);
    lit=0;
    if(w>8192 || h>8192 || (sizeof(Pixel)==8 && !lut) ||
       (reinterpret_cast<uintptr_t>(src) & (sizeof(Pixel)-1)) ||
       (srcPitch&(sizeof(Pixel)-1)) || srcPitch<uint64_t(w)*2*sizeof(Pixel) ||
       !native_legacy_copy_layout(dst,dstBytes,dstPitch,src,srcBytes,srcPitch,w,h) ||
       !native_legacy_surface_bounds(2*w,2*h,srcPitch,srcBytes,srcBytes))return false;
    const uintptr_t start=reinterpret_cast<uintptr_t>(src), target=reinterpret_cast<uintptr_t>(dst);
    if(start<target+dstBytes && target<start+srcBytes)return false;
    for (unsigned y=0;y<h;++y) {
        const auto *top=reinterpret_cast<const Pixel *>(start+2*y*srcPitch);
        const auto *bottom=reinterpret_cast<const Pixel *>(start+(2*y+1)*srcPitch);
        auto *out=reinterpret_cast<volatile uint32_t *>(target+y*dstPitch);
        for(unsigned x=0;x<w;++x) {
            const auto p=mean(mean(bgra(top[2*x],lut),bgra(top[2*x+1],lut)),
                              mean(bgra(bottom[2*x],lut),bgra(bottom[2*x+1],lut)));
            out[x]=p;
            lit+=((p&0xffffffu)!=0);
        }
    }
    return true;
}
}
