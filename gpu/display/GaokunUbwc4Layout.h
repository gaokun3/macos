// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunUbwc4Layout.h: Freestanding SC8280XP (Adreno 690 / DPU 8.0) UBWC 4.0
// 32-bit RGB (XBGR8888 / ABGR8888) layout, HBB 15/16 macrotile address swizzler,
// uncompressed flag-plane builder, and dual-VIG seam canary generator.
//
// Upstream references (verified bit-for-bit in tests/ubwc4_dpu8_rot_host.cpp):
//   - Mesa 85fda3b36405: src/freedreno/fdl/{fd6_layout.c, fd6_tiled_memcpy.cc}
//   - NativeMetal 24d1597: cpp/pm4-a740/include/pm4_a740/ubwc_a740.h (0x1F flag sentinel)
//   - gaokun3-linux 40e39f45: drivers/gpu/drm/msm/disp/dpu1/dpu_formats.c,
//     drivers/gpu/drm/msm/disp/mdp_format.c, drivers/soc/qcom/ubwc_config.c
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace gaokun::ubwc4 {

// UBWC 4.0 32-bit RGB (cpp = 4) hardware geometry constants.
constexpr uint32_t kCpp                 = 4U;
constexpr uint32_t kBlockWidth          = 16U;   // 16x4 pixels = 256 B UBWC block
constexpr uint32_t kBlockHeight         = 4U;
constexpr uint32_t kBlockBytes          = 256U;
constexpr uint32_t kMacrotileWidth      = 64U;   // 4x4 blocks = 64x16 pixels = 4096 B
constexpr uint32_t kMacrotileHeight     = 16U;
constexpr uint32_t kMacrotileBytes      = 4096U;
constexpr uint32_t kPixelPitchAlign     = 256U;  // 64 * cpp
constexpr uint32_t kPixelHeightAlign    = 16U;
constexpr uint32_t kFlagPitchAlign      = 64U;
constexpr uint32_t kFlagHeightAlign     = 16U;
constexpr uint32_t kPlaneAlign4K        = 4096U;
constexpr uint32_t kPageAlign16K        = 16384U;

// Verified on Adreno 6xx/7xx UBWC 4.0 silicon (NativeMetal ubwc_a740.h:30, layout.rs:39-45):
// bits[4:0] = 0x1F marks all four 64B sub-blocks uncompressed (256 B); bits[7:5] = 0 avoids
// undefined fast-clear / solid-fill modes that 0xFF triggers.
constexpr uint8_t  kUncompressedFlagByte = 0x1FU;
constexpr uint32_t kUncompressedFlagU32  = 0x1F1F1F1FU;

// Default swizzle = 6 (levels 2 & 3 enabled, level 1 disabled for UBWC 4.0), 8-channel mode.
constexpr uint8_t  kUbwc4DefaultSwizzle  = 0x6U;

struct Config {
    uint8_t highestBankBit; // 15 (UEFI 0x102e) or 16 (Linux/A690 0x103e)
    uint8_t swizzleLevels;  // bit1 = lvl2, bit2 = lvl3, bit0 = lvl1 (0x6 on UBWC 4.0)
    bool    macrotile8Ch;   // true on SC8280XP (8-channel DDR5)
    bool    bankSpread;     // true on SC8280XP

    constexpr bool valid() const {
        return highestBankBit >= 13U && highestBankBit <= 16U &&
               (swizzleLevels & ~0x7U) == 0U;
    }
};

constexpr Config kSc8280xpLinuxA690Config{16U, kUbwc4DefaultSwizzle, true, true};
constexpr Config kSc8280xpUefiBootConfig {15U, kUbwc4DefaultSwizzle, true, true};

struct SurfaceLayout {
    uint32_t width;
    uint32_t height;
    uint32_t flagOffset;          // Always 0 (meta plane precedes pixel plane)
    uint32_t flagPitch;           // Aligned to 64 B (SSPP_SRC_YSTRIDE1)
    uint32_t flagHeightAligned;   // Aligned to 16 rows
    uint32_t flagBytes;           // Aligned to 4096 B
    uint32_t pixelOffset;         // == flagBytes (SSPP_SRC0_ADDR - SSPP_SRC2_ADDR)
    uint32_t pixelPitch;          // Aligned to 256 B (SSPP_SRC_YSTRIDE0)
    uint32_t pixelHeightAligned;  // Aligned to 16 rows
    uint32_t pixelBytes;          // Aligned to 4096 B
    uint32_t totalBytes4K;        // flagBytes + pixelBytes
    uint32_t totalBytes16K;       // 16 KiB XNU page-aligned allocation size
    uint32_t macrotileStride;     // pixelPitch / 256 (macrotiles per row)
    bool     valid;
};

constexpr uint32_t alignUp(uint32_t v, uint32_t a) {
    return ((v + a - 1U) / a) * a;
}

constexpr uint32_t ceilDiv(uint32_t v, uint32_t d) {
    return (v + d - 1U) / d;
}

// Exact match to Mesa fd6_layout.c:230-397 & Linux dpu_formats.c:312-331 (single-mip RGB32 UBWC).
constexpr SurfaceLayout computeRgb32Layout(uint32_t width, uint32_t height) {
    if (width < kBlockWidth || height == 0U || width > 16384U || height > 16384U) {
        return {};
    }
    const uint32_t flagW = alignUp(ceilDiv(width, kBlockWidth), kFlagPitchAlign);
    const uint32_t flagH = alignUp(ceilDiv(height, kBlockHeight), kFlagHeightAlign);
    const uint32_t flagBytes = alignUp(flagW * flagH, kPlaneAlign4K);

    const uint32_t pixelPitch = alignUp(width * kCpp, kPixelPitchAlign);
    const uint32_t pixelH = alignUp(height, kPixelHeightAlign);
    const uint32_t pixelBytes = alignUp(pixelPitch * pixelH, kPlaneAlign4K);

    if (pixelPitch > 0xffffU || flagW > 0xffffU || flagBytes > UINT32_MAX - pixelBytes) {
        return {};
    }
    const uint32_t total4K = flagBytes + pixelBytes;
    const uint32_t total16K = alignUp(total4K, kPageAlign16K);
    return {
        width,
        height,
        0U,
        flagW,
        flagH,
        flagBytes,
        flagBytes,
        pixelPitch,
        pixelH,
        pixelBytes,
        total4K,
        total16K,
        pixelPitch / (kMacrotileWidth * kCpp),
        true,
    };
}

// Gaokun3 native landscape 2560x1600 32-bit UBWC4 surface constants.
constexpr SurfaceLayout kGaokunLandscapeLayout = computeRgb32Layout(2560U, 1600U);
static_assert(kGaokunLandscapeLayout.valid, "2560x1600 UBWC4 layout must be valid");
static_assert(kGaokunLandscapeLayout.flagPitch == 192U, "meta pitch must be 192 B");
static_assert(kGaokunLandscapeLayout.flagHeightAligned == 400U, "meta height must be 400");
static_assert(kGaokunLandscapeLayout.flagBytes == 0x13000U, "meta size must be 76 KiB");
static_assert(kGaokunLandscapeLayout.pixelOffset == 0x13000U, "pixel offset must be 0x13000");
static_assert(kGaokunLandscapeLayout.pixelPitch == 10240U, "pixel pitch must be 10240 B");
static_assert(kGaokunLandscapeLayout.pixelBytes == 0xfa0000U, "pixel size must be 16000 KiB");
static_assert(kGaokunLandscapeLayout.totalBytes4K == 0xfb3000U, "4K size must be 16076 KiB");
static_assert(kGaokunLandscapeLayout.totalBytes16K == 0xfb4000U, "16K size must be 16080 KiB");
static_assert(kGaokunLandscapeLayout.macrotileStride == 40U, "2560px = 40 macrotiles/row");

// PadDpuUbwc.h:16-21 bounds check ensuring far crop edges fit inside both 16-bit pitches & BO size.
constexpr bool ubwcCovers(uint32_t totalBytes, uint32_t pixelOffset,
                          uint32_t pixelPitch, uint32_t flagPitch,
                          uint64_t right, uint64_t bottom) {
    return totalBytes <= (64U << 20) &&
           pixelOffset >= kPlaneAlign4K && pixelOffset < totalBytes &&
           (pixelOffset & (kPlaneAlign4K - 1U)) == 0U &&
           pixelPitch != 0U && pixelPitch <= 0xffffU && (pixelPitch & 255U) == 0U &&
           flagPitch != 0U && flagPitch <= 0xffffU && (flagPitch & 63U) == 0U &&
           right != 0U && bottom != 0U &&
           right <= pixelPitch / kCpp &&
           bottom <= (totalBytes - pixelOffset) / pixelPitch &&
           (right + 15ULL) / 16ULL <= flagPitch &&
           (bottom + 3ULL) / 4ULL <= pixelOffset / flagPitch;
}
static_assert(ubwcCovers(kGaokunLandscapeLayout.totalBytes4K,
                         kGaokunLandscapeLayout.pixelOffset,
                         kGaokunLandscapeLayout.pixelPitch,
                         kGaokunLandscapeLayout.flagPitch,
                         2560U, 1600U),
              "2560x1600 UBWC4 layout must satisfy PadDpuUbwc bounds");

// Exact match to Mesa fd6_tiled_memcpy.cc:203-233 (`fdl6_get_bank_mask` / `fdl6_get_bank_shift`)
// for cpp == 4 RGB32 (`offset == 0`).
constexpr uint32_t macrotileBankMask(uint32_t macrotileStride, const Config &cfg) {
    uint32_t mask = 0U;
    if ((cfg.swizzleLevels & 0x2U) && cfg.highestBankBit >= 12U &&
        (macrotileStride & ((1U << (cfg.highestBankBit - 12U)) - 1U)) == 0U) {
        mask |= 0x1U;
    }
    if ((cfg.swizzleLevels & 0x4U) && cfg.highestBankBit >= 11U &&
        (macrotileStride & ((1U << (cfg.highestBankBit - 11U)) - 1U)) == 0U) {
        mask |= 0x2U;
    }
    if ((cfg.swizzleLevels & 0x1U) && cfg.highestBankBit >= 10U &&
        (macrotileStride & ((1U << (cfg.highestBankBit - 10U)) - 1U)) == 0U) {
        mask |= 0x4U;
    }
    return mask;
}

constexpr uint32_t macrotileBankShift(const Config &cfg) {
    return cfg.highestBankBit - 1U;
}

// Verify the critical pitch=10240 (40 macrotiles/row) HBB 15 vs HBB 16 divergence at compile time!
static_assert(macrotileBankMask(40U, kSc8280xpUefiBootConfig) == 1U &&
              macrotileBankShift(kSc8280xpUefiBootConfig) == 14U,
              "HBB 15 @ pitch 10240 must yield bank_mask=1, bank_shift=14");
static_assert(macrotileBankMask(40U, kSc8280xpLinuxA690Config) == 0U &&
              macrotileBankShift(kSc8280xpLinuxA690Config) == 15U,
              "HBB 16 @ pitch 10240 must yield bank_mask=0, bank_shift=15");

// Exact match to Mesa fd6_tiled_memcpy.cc:132-196, 240-275 (`get_pixel_offset` & `get_block_offset`).
// Returns pixel index [0..63] inside a 16x4 (256 B) cpp=4 UBWC block.
constexpr uint32_t pixelIndexInBlock16x4(uint32_t xInBlock, uint32_t yInBlock) {
    return (xInBlock & 1U) |
           ((yInBlock & 1U) << 1) |
           (((xInBlock & 2U) >> 1) << 2) |
           (((yInBlock & 2U) >> 1) << 3) |
           (((xInBlock & 0x1cU) >> 2) << 4);
}

// Returns byte offset of the 256 B UBWC block (xBlock, yBlock) from the start of the pixel plane.
constexpr uint32_t blockByteOffsetRgb32(uint32_t xBlock, uint32_t yBlock,
                                        uint32_t macrotileStride,
                                        uint32_t bankMaskBlock,
                                        uint32_t bankShiftBlock,
                                        bool macrotile8Ch) {
    const uint32_t xXor = (((xBlock & 1U) * 0x7U) ^
                           (macrotile8Ch ? (xBlock & 0x6U) : (xBlock & 0x2U)) ^
                           ((xBlock >> 1) << 3)) << 8;
    const uint32_t yXor = (((((yBlock & 1U) * 0x6U) ^
                             (((yBlock >> 1) & 1U) * 0x3U) ^
                             (macrotile8Ch ? (yBlock & 0x4U) : 0U)) << 8) |
                           ((yBlock & bankMaskBlock) << bankShiftBlock));
    const uint32_t mtRowBytes = (yBlock >> 2) * (macrotileStride * kMacrotileBytes);
    return mtRowBytes + (xXor ^ yXor);
}

constexpr uint32_t pixelByteOffsetRgb32(uint32_t x, uint32_t y,
                                        const SurfaceLayout &L,
                                        const Config &cfg) {
    const uint32_t bankMaskBlock  = macrotileBankMask(L.macrotileStride, cfg) << 2;
    const uint32_t bankShiftBlock = macrotileBankShift(cfg) - 2U;
    const uint32_t blkOff = blockByteOffsetRgb32(x / kBlockWidth, y / kBlockHeight,
                                                 L.macrotileStride, bankMaskBlock,
                                                 bankShiftBlock, cfg.macrotile8Ch);
    return blkOff + pixelIndexInBlock16x4(x % kBlockWidth, y % kBlockHeight) * kCpp;
}

// Convert little-endian BGRA8 (0xAARRGGBB, bytes [B,G,R,A]) <-> canonical UBWC ABGR8888/XBGR8888
// (0xAABBGGRR, bytes [R,G,B,A], unpacked by DPU8 SSPP_SRC_UNPACK_PATTERN = 0x03010002).
constexpr uint32_t bgraToUbwcAbgr(uint32_t bgra) {
    return (bgra & 0xff00ff00U) | ((bgra & 0x00ff0000U) >> 16) | ((bgra & 0x000000ffU) << 16);
}

constexpr uint32_t ubwcAbgrToBgra(uint32_t abgr) {
    return bgraToUbwcAbgr(abgr);
}

// Initialize the entire 4K-aligned flag plane (including aligned padding rows/cols, avoiding
// caihong v376 trailing-flag decode errors) to 0x1F (uncompressed 256 B blocks).
inline void initUncompressedFlagPlane(uint8_t *boBase, const SurfaceLayout &L) {
    if (!boBase || !L.valid) return;
    uint32_t *words = reinterpret_cast<uint32_t *>(boBase + L.flagOffset);
    const uint32_t count = L.flagBytes / 4U;
    for (uint32_t i = 0U; i < count; ++i) {
        words[i] = kUncompressedFlagU32;
    }
}

// Raw 32-bit word linear -> tiled encoder (0-byte identical to Mesa fdl6_memcpy_linear_to_tiled
// on the pixel plane; no R<->B channel swap).
inline bool encodeTiledWords(const uint32_t *linearSrc, uint32_t srcPitchBytes,
                             uint8_t *pixelPlaneDst, const SurfaceLayout &L,
                             const Config &cfg) {
    if (!linearSrc || !pixelPlaneDst || !L.valid || !cfg.valid() ||
        srcPitchBytes < L.width * kCpp || (srcPitchBytes & 3U) != 0U) {
        return false;
    }
    const uint32_t srcStrideWords = srcPitchBytes / 4U;
    const uint32_t bankMaskBlock  = macrotileBankMask(L.macrotileStride, cfg) << 2;
    const uint32_t bankShiftBlock = macrotileBankShift(cfg) - 2U;
    const uint32_t blocksX = ceilDiv(L.width, kBlockWidth);
    const uint32_t blocksY = ceilDiv(L.height, kBlockHeight);

    for (uint32_t by = 0U; by < blocksY; ++by) {
        const uint32_t y0 = by * kBlockHeight;
        const uint32_t yMax = (y0 + kBlockHeight <= L.height) ? kBlockHeight : (L.height - y0);
        for (uint32_t bx = 0U; bx < blocksX; ++bx) {
            const uint32_t x0 = bx * kBlockWidth;
            const uint32_t xMax = (x0 + kBlockWidth <= L.width) ? kBlockWidth : (L.width - x0);
            const uint32_t blkOff = blockByteOffsetRgb32(
                bx, by, L.macrotileStride, bankMaskBlock, bankShiftBlock, cfg.macrotile8Ch);
            uint32_t *blkDst = reinterpret_cast<uint32_t *>(pixelPlaneDst + blkOff);
            for (uint32_t ly = 0U; ly < yMax; ++ly) {
                const uint32_t *srcRow = linearSrc + size_t(y0 + ly) * srcStrideWords + x0;
                for (uint32_t lx = 0U; lx < xMax; ++lx) {
                    blkDst[pixelIndexInBlock16x4(lx, ly)] = srcRow[lx];
                }
            }
        }
    }
    return true;
}

// Raw 32-bit word tiled -> linear decoder (0-byte identical to Mesa fdl6_memcpy_tiled_to_linear).
inline bool decodeTiledWords(const uint8_t *pixelPlaneSrc, uint32_t *linearDst,
                             uint32_t dstPitchBytes, const SurfaceLayout &L,
                             const Config &cfg) {
    if (!pixelPlaneSrc || !linearDst || !L.valid || !cfg.valid() ||
        dstPitchBytes < L.width * kCpp || (dstPitchBytes & 3U) != 0U) {
        return false;
    }
    const uint32_t dstStrideWords = dstPitchBytes / 4U;
    const uint32_t bankMaskBlock  = macrotileBankMask(L.macrotileStride, cfg) << 2;
    const uint32_t bankShiftBlock = macrotileBankShift(cfg) - 2U;
    const uint32_t blocksX = ceilDiv(L.width, kBlockWidth);
    const uint32_t blocksY = ceilDiv(L.height, kBlockHeight);

    for (uint32_t by = 0U; by < blocksY; ++by) {
        const uint32_t y0 = by * kBlockHeight;
        const uint32_t yMax = (y0 + kBlockHeight <= L.height) ? kBlockHeight : (L.height - y0);
        for (uint32_t bx = 0U; bx < blocksX; ++bx) {
            const uint32_t x0 = bx * kBlockWidth;
            const uint32_t xMax = (x0 + kBlockWidth <= L.width) ? kBlockWidth : (L.width - x0);
            const uint32_t blkOff = blockByteOffsetRgb32(
                bx, by, L.macrotileStride, bankMaskBlock, bankShiftBlock, cfg.macrotile8Ch);
            const uint32_t *blkSrc = reinterpret_cast<const uint32_t *>(pixelPlaneSrc + blkOff);
            for (uint32_t ly = 0U; ly < yMax; ++ly) {
                uint32_t *dstRow = linearDst + size_t(y0 + ly) * dstStrideWords + x0;
                for (uint32_t lx = 0U; lx < xMax; ++lx) {
                    dstRow[lx] = blkSrc[pixelIndexInBlock16x4(lx, ly)];
                }
            }
        }
    }
    return true;
}

// Complete CPU producer for a DPU8-ready uncompressed UBWC 4.0 ABGR8888/XBGR8888 BO from a
// linear macOS BGRA8 (0xAARRGGBB) framebuffer: writes 0x1F flag plane + R<->B canonical tiled pixels.
inline bool packLinearBgraToUbwcBo(const uint32_t *linearBgra, uint32_t srcPitchBytes,
                                   uint8_t *boBase, uint32_t boCapacityBytes,
                                   const SurfaceLayout &L, const Config &cfg) {
    if (!linearBgra || !boBase || !L.valid || !cfg.valid() ||
        boCapacityBytes < L.totalBytes4K || srcPitchBytes < L.width * kCpp ||
        (srcPitchBytes & 3U) != 0U) {
        return false;
    }
    // Zero padding bytes first so every aligned macrotile byte is deterministic.
    for (uint32_t i = 0U; i < L.totalBytes4K; ++i) boBase[i] = 0U;
    initUncompressedFlagPlane(boBase, L);

    uint8_t *pixelPlane = boBase + L.pixelOffset;
    const uint32_t srcStrideWords = srcPitchBytes / 4U;
    const uint32_t bankMaskBlock  = macrotileBankMask(L.macrotileStride, cfg) << 2;
    const uint32_t bankShiftBlock = macrotileBankShift(cfg) - 2U;
    const uint32_t blocksX = ceilDiv(L.width, kBlockWidth);
    const uint32_t blocksY = ceilDiv(L.height, kBlockHeight);

    for (uint32_t by = 0U; by < blocksY; ++by) {
        const uint32_t y0 = by * kBlockHeight;
        const uint32_t yMax = (y0 + kBlockHeight <= L.height) ? kBlockHeight : (L.height - y0);
        for (uint32_t bx = 0U; bx < blocksX; ++bx) {
            const uint32_t x0 = bx * kBlockWidth;
            const uint32_t xMax = (x0 + kBlockWidth <= L.width) ? kBlockWidth : (L.width - x0);
            const uint32_t blkOff = blockByteOffsetRgb32(
                bx, by, L.macrotileStride, bankMaskBlock, bankShiftBlock, cfg.macrotile8Ch);
            uint32_t *blkDst = reinterpret_cast<uint32_t *>(pixelPlane + blkOff);
            for (uint32_t ly = 0U; ly < yMax; ++ly) {
                const uint32_t *srcRow = linearBgra + size_t(y0 + ly) * srcStrideWords + x0;
                for (uint32_t lx = 0U; lx < xMax; ++lx) {
                    blkDst[pixelIndexInBlock16x4(lx, ly)] = bgraToUbwcAbgr(srcRow[lx]);
                }
            }
        }
    }
    return true;
}

// Asymmetric 4-corner + Dual-VIG y=799/800 seam + coordinate-unique canary pixel (BGRA8 0xAARRGGBB).
// Catches any HBB bank swap, R/B swizzle error, CW vs CCW flip error, or VIG0/VIG1 half swap.
constexpr uint32_t canaryPixelBgra(uint32_t x, uint32_t y, uint32_t width = 2560U, uint32_t height = 1600U) {
    const uint32_t midY = height / 2U;
    if (x < 64U && y < 64U)                     return 0xffff2010U; // Landscape Top-Left:    Red-Orange
    if (x >= width - 64U && y < 64U)            return 0xff10e030U; // Landscape Top-Right:   Emerald Green
    if (x < 64U && y >= height - 64U)           return 0xff2060ffU; // Landscape Bottom-Left: Royal Blue
    if (x >= width - 64U && y >= height - 64U)  return 0xffffe010U; // Landscape Bot-Right:   Gold Yellow
    if (y + 1U == midY)                         return 0xffff00ffU; // Seam y=799 (VIG1 edge): Magenta
    if (y == midY)                              return 0xff00ffffU; // Seam y=800 (VIG0 edge): Cyan
    const uint32_t r = ((x * 255U) / (width ? width : 1U)) & 0xffU;
    const uint32_t g = ((y * 255U) / (height ? height : 1U)) & 0xffU;
    const uint32_t b = ((x ^ (y * 3U)) + 0x35U) & 0xffU;
    return 0xff000000U | (r << 16) | (g << 8) | b;
}

} // namespace gaokun::ubwc4
