// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// The panel's physical scanlines run up the left-to-right axis of the UI.
// Same mapping as the HUD: (x,y) -> (height-1-y,x). Consumer is a 32bpp GOP.
template<class Pixel, class Convert>
static bool gaokunLandscape(volatile void *dst, uint64_t dstLength, uint64_t dstStride,
                            const void *src, uint64_t srcLength, uint64_t srcStride,
                            uint32_t width, uint32_t height, unsigned scale, Convert pixel,
                            bool flatRuns=false) {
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
                // Optional RGhA shortcut: same source sample across this entire
                // portrait run. No cross-frame state; still write all GOP bytes.
                if constexpr (sizeof(Pixel)==8) {
                    if (flatRuns) {
                        const Pixel first=*reinterpret_cast<const Pixel *>(start);
                        if (first==*reinterpret_cast<const Pixel *>(start+15*step)) {
                            uint64_t diff=0;
                            #pragma clang loop unroll(full)
                            for (unsigned r=1;r<15;++r)
                                diff |= first ^ *reinterpret_cast<const Pixel *>(start+r*step);
                            if (!diff) {
                                const uint64_t c=pixel(first);
                                #pragma clang loop unroll(full)
                                for (unsigned r=0;r<8;++r) dest[r]=c | (c<<32);
                                continue;
                            }
                        }
                    }
                }
                #pragma clang loop unroll(full)
                for (unsigned i=0; i<8; ++i) {
                    uint32_t lo = pixel(*reinterpret_cast<const Pixel *>(start+(15-2*i)*step));
                    uint32_t hi = pixel(*reinterpret_cast<const Pixel *>(start+(14-2*i)*step));
                    dest[i] = uint64_t(lo) | (uint64_t(hi)<<32);
                }
            }
        };
        // Firmware scans this buffer live. Keep a single writer until a
        // board backend owns a separate back buffer and a vblank flip.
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

// Arbitrary scaled/viewport rotation path (e.g. macOS HiDPI scaled modes and
// underscanned/letterboxed dst rects -> 2560x1600 portrait GOP).
template<class Pixel, class Convert>
static bool gaokunLandscapeScaled(volatile void *dst, uint64_t dstLength, uint64_t dstStride,
                                  const void *src, uint64_t srcLength, uint64_t srcStride,
                                  uint32_t srcX, uint32_t srcY, uint32_t srcW, uint32_t srcH,
                                  uint32_t dstX, uint32_t dstY, uint32_t dstW, uint32_t dstH,
                                  uint32_t width, uint32_t height, Convert pixel) {
    if (!dst || !src || !width || !height || !srcW || !srcH || !dstW || !dstH ||
        width > 16384 || height > 16384 ||
        uint64_t(srcX) + srcW > 8192 || uint64_t(srcY) + srcH > 8192 ||
        uint64_t(dstX) + dstW > width || uint64_t(dstY) + dstH > height ||
        (reinterpret_cast<uintptr_t>(dst) & 3) ||
        (reinterpret_cast<uintptr_t>(src) & (sizeof(Pixel)-1)) ||
        dstStride < uint64_t(height)*4 || (dstStride & 3) || dstStride > dstLength/width ||
        srcStride < (uint64_t(srcX)+srcW)*sizeof(Pixel) || (srcStride & (sizeof(Pixel)-1)) ||
        srcStride > srcLength/(uint64_t(srcY)+srcH)) return false;
    const uint32_t dstXEnd = dstX + dstW, dstYEnd = dstY + dstH;
    constexpr uint32_t kBlack = 0xff000000u;
    constexpr uint64_t kBlackPair = 0xff000000ff000000ull;
    if (!(height & 15) && !(dstStride & 7) && !(reinterpret_cast<uintptr_t>(dst)&7)) {
        using Pair = uint64_t __attribute__((__may_alias__));
        if (srcW == dstW && srcH == dstH) {
            // Fast 1:1 sub-rect viewport path (e.g. centered/underscanned desktop):
            // zero fixed-point scaling, zero per-pixel null checks on interior bands.
            for (uint32_t y=0; y<height; y+=16) {
                if (y >= dstY && y + 16 <= dstYEnd) {
                    const uint8_t *rows = static_cast<const uint8_t *>(src) +
                                          uint64_t(srcY + (y - dstY)) * srcStride;
                    for (uint32_t x=0; x<width; ++x) {
                        auto *dest = reinterpret_cast<volatile Pair *>(
                            static_cast<volatile uint8_t *>(dst) + x*dstStride + (height-y-16)*4);
                        if (x < dstX || x >= dstXEnd) {
                            #pragma clang loop unroll(full)
                            for (unsigned i=0; i<8; ++i) dest[i] = kBlackPair;
                            continue;
                        }
                        const uint8_t *start = rows + uint64_t(srcX + (x - dstX)) * sizeof(Pixel);
                        #pragma clang loop unroll(full)
                        for (unsigned i=0; i<8; ++i) {
                            uint32_t lo = pixel(*reinterpret_cast<const Pixel *>(start + (15-2*i)*srcStride));
                            uint32_t hi = pixel(*reinterpret_cast<const Pixel *>(start + (14-2*i)*srcStride));
                            dest[i] = uint64_t(lo) | (uint64_t(hi)<<32);
                        }
                    }
                    continue;
                }
                const uint8_t *rowPtr[16];
                for (unsigned r=0; r<16; ++r) {
                    const uint32_t py = y + r;
                    rowPtr[r] = (py < dstY || py >= dstYEnd)
                        ? nullptr
                        : static_cast<const uint8_t *>(src) + uint64_t(srcY + (py - dstY)) * srcStride;
                }
                for (uint32_t x=0; x<width; ++x) {
                    auto *dest = reinterpret_cast<volatile Pair *>(
                        static_cast<volatile uint8_t *>(dst) + x*dstStride + (height-y-16)*4);
                    if (x < dstX || x >= dstXEnd) {
                        #pragma clang loop unroll(full)
                        for (unsigned i=0; i<8; ++i) dest[i] = kBlackPair;
                        continue;
                    }
                    const uint64_t xOff = uint64_t(srcX + (x - dstX)) * sizeof(Pixel);
                    #pragma clang loop unroll(full)
                    for (unsigned i=0; i<8; ++i) {
                        const uint8_t *pLo = rowPtr[15-2*i];
                        const uint8_t *pHi = rowPtr[14-2*i];
                        uint32_t lo = pLo ? pixel(*reinterpret_cast<const Pixel *>(pLo + xOff)) : kBlack;
                        uint32_t hi = pHi ? pixel(*reinterpret_cast<const Pixel *>(pHi + xOff)) : kBlack;
                        dest[i] = uint64_t(lo) | (uint64_t(hi)<<32);
                    }
                }
            }
            return true;
        }
        const uint64_t xStep = (uint64_t(srcW) << 32) / dstW;
        for (uint32_t y=0; y<height; y+=16) {
            const uint8_t *rowPtr[16];
            for (unsigned r=0; r<16; ++r) {
                const uint32_t py = y + r;
                if (py < dstY || py >= dstYEnd) {
                    rowPtr[r] = nullptr;
                } else {
                    uint32_t sy = uint32_t((uint64_t(py - dstY) * srcH) / dstH);
                    if (sy >= srcH) sy = srcH - 1;
                    rowPtr[r] = static_cast<const uint8_t *>(src) + uint64_t(srcY + sy) * srcStride;
                }
            }
            uint64_t xPos = 0;
            for (uint32_t x=0; x<width; ++x) {
                auto *dest = reinterpret_cast<volatile Pair *>(
                    static_cast<volatile uint8_t *>(dst) + x*dstStride + (height-y-16)*4);
                if (x < dstX || x >= dstXEnd) {
                    #pragma clang loop unroll(full)
                    for (unsigned i=0; i<8; ++i) dest[i] = kBlackPair;
                    continue;
                }
                uint32_t sx = uint32_t(xPos >> 32);
                if (sx >= srcW) sx = srcW - 1;
                xPos += xStep;
                const uint64_t xOff = uint64_t(srcX + sx) * sizeof(Pixel);
                #pragma clang loop unroll(full)
                for (unsigned i=0; i<8; ++i) {
                    const uint8_t *pLo = rowPtr[15-2*i];
                    const uint8_t *pHi = rowPtr[14-2*i];
                    uint32_t lo = pLo ? pixel(*reinterpret_cast<const Pixel *>(pLo + xOff)) : kBlack;
                    uint32_t hi = pHi ? pixel(*reinterpret_cast<const Pixel *>(pHi + xOff)) : kBlack;
                    dest[i] = uint64_t(lo) | (uint64_t(hi)<<32);
                }
            }
        }
        return true;
    }
    const uint64_t xStep = (uint64_t(srcW) << 32) / dstW;
    for (uint32_t y=0; y<height; y+=16) {
        const unsigned n = height-y < 16 ? height-y : 16;
        const uint8_t *rowPtr[16];
        for (unsigned j=0; j<n; ++j) {
            const uint32_t py = y + n - 1 - j;
            if (py < dstY || py >= dstYEnd) {
                rowPtr[j] = nullptr;
            } else {
                uint32_t sy = uint32_t((uint64_t(py - dstY) * srcH) / dstH);
                if (sy >= srcH) sy = srcH - 1;
                rowPtr[j] = static_cast<const uint8_t *>(src) + uint64_t(srcY + sy) * srcStride;
            }
        }
        uint64_t xPos = 0;
        for (uint32_t x=0; x<width; ++x) {
            volatile auto *line = reinterpret_cast<volatile uint32_t *>(
                static_cast<volatile uint8_t *>(dst) + x*dstStride);
            if (x < dstX || x >= dstXEnd) {
                for (unsigned j=0; j<n; ++j) line[height-y-n+j] = kBlack;
                continue;
            }
            uint32_t sx = uint32_t(xPos >> 32);
            if (sx >= srcW) sx = srcW - 1;
            xPos += xStep;
            const uint64_t xOff = uint64_t(srcX + sx) * sizeof(Pixel);
            for (unsigned j=0; j<n; ++j) {
                line[height-y-n+j] = rowPtr[j] ? pixel(*reinterpret_cast<const Pixel *>(rowPtr[j] + xOff)) : kBlack;
            }
        }
    }
    return true;
}
