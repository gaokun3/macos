// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The panel's physical scanlines run up the left-to-right axis of the UI.
// Same mapping as the HUD: (x,y) -> (height-1-y,x). Consumer is a 32bpp GOP.
template<class Pixel, class Convert>
static bool gaokunLandscape(volatile void *dst, uint64_t dstLength, uint64_t dstStride,
                            const void *src, uint64_t srcLength, uint64_t srcStride,
                            uint32_t width, uint32_t height, unsigned scale, Convert pixel) {
    if (!dst || !src || !width || !height || width > 16384 || height > 16384 ||
        (scale != 1 && scale != 2) || (reinterpret_cast<uintptr_t>(dst) & 3) ||
        (reinterpret_cast<uintptr_t>(src) & (sizeof(Pixel)-1)) ||
        dstStride < uint64_t(height)*4 || (dstStride & 3) || dstStride > dstLength/width ||
        srcStride < uint64_t(width)*scale*sizeof(Pixel) || (srcStride & (sizeof(Pixel)-1)) ||
        srcStride > srcLength/(uint64_t(height)*scale)) return false;
    // Each complete strip contributes one aligned 64-byte run to
    // every portrait scanline. Use paired little-endian BGRA stores on
    // arm64. Retain the original narrow path for other pitches/sizes.
    if (!(height & 15) && !(dstStride & 7) && !(reinterpret_cast<uintptr_t>(dst)&7)) {
        using Pair = uint64_t __attribute__((__may_alias__));
        const uint64_t step = scale * srcStride;
        auto band=[&](unsigned index) {
            const uint32_t y=index*16;
            const auto *rows = static_cast<const uint8_t *>(src) + y*step;
            for (uint32_t x=0; x<width; ++x) {
                auto *dest = reinterpret_cast<volatile Pair *>(
                    static_cast<volatile uint8_t *>(dst) + x*dstStride + (height-y-16)*4);
                const auto *start = rows + x*scale*sizeof(Pixel);
                #pragma clang loop unroll(full)
                for (unsigned i=0; i<8; ++i) {
                    uint32_t lo = pixel(*reinterpret_cast<const Pixel *>(start+(15-2*i)*step));
                    uint32_t hi = pixel(*reinterpret_cast<const Pixel *>(start+(14-2*i)*step));
                    dest[i] = uint64_t(lo) | (uint64_t(hi)<<32);
                }
            }
        };
#if defined(GK3_PARALLEL_GOP)
        // A strip owns exactly one 64-byte span on each output scanline.
        // All references (including the LUT) stay valid until the join.
        if(!(dstStride&63) && !(reinterpret_cast<uintptr_t>(dst)&63) &&
           gaokunParallel(GkRotate,height/16,band))return true;
#endif
        for(unsigned i=0;i<height/16;++i)band(i);
        return true;
    }
    // Write adjacent pixels to the device. Restrict source reads to 16 rows at a time.
    for (uint32_t y=0; y<height; y+=16) {
        const unsigned n=height-y < 16 ? height-y : 16;
        for (uint32_t x=0; x<width; ++x) {
            volatile auto *line=reinterpret_cast<volatile uint32_t *>(
                static_cast<volatile uint8_t *>(dst)+x*dstStride);
            for (unsigned j=0; j<n; ++j) {
                const auto *row=reinterpret_cast<const Pixel *>(
                    static_cast<const uint8_t *>(src)+(y+n-1-j)*scale*srcStride);
                line[height-y-n+j]=pixel(row[x*scale]);
            }
        }
    }
    return true;
}
