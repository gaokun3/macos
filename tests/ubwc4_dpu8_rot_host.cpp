// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan differential test for GaokunUbwc4Layout.h & GaokunDpuUbwcRot.h
// compiled directly against pinned upstream Mesa 85fda3b36405 (`libfreedreno_layout.a`:
// `fdl6_layout_image`, `fdl6_get_bank_mask`, `fdl6_get_bank_shift`,
// `fdl6_memcpy_linear_to_tiled`, `fdl6_memcpy_tiled_to_linear`).
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

#define HAVE_FUNC_ATTRIBUTE_PACKED 1
#define HAVE_PTHREAD 1
#define MESA_DEBUG 0
#include "fdl/freedreno_layout.h"
#include "util/format/u_format.h"
#include "freedreno/common/freedreno_dev_info.h"
#define FD_NO_DEPRECATED_PACK 1
#include "adreno_common.xml.h"
#include "a6xx_enums.xml.h"

#include "../gpu/display/GaokunUbwc4Layout.h"
#include "../board/gaokun3/display/GaokunDpuUbwcRot.h"
#include "../gpu/native/GaokunUbwcTrial.h"
#include "../gpu/native/GaokunA690Pm4.h"
#include "../gpu/native/GaokunPanelBlit.h"
#include "../board/gaokun3/display/GaokunPanelMode.h"

namespace {

using namespace gaokun;

constexpr uint32_t kChipIdA690 = 0x06090000U;

struct MockMdssBus {
    uint32_t regs[0x400]{};
    uint32_t forceReadback144Mask = 0xffffffffU;

    MockMdssBus() {
        // Exact #78079 MateBook E Go live UEFI boot MDSS values (HBB = 15 -> 0x102e).
        regs[GaokunDpuProbe::kMdssHwVersion / 4U]          = 0x80000000U;
        regs[GaokunDsiProbe::kMdssUbwcDecVerOff / 4U]      = 0x40000000U;
        regs[GaokunDsiProbe::kMdssUbwcStaticOff / 4U]      = 0x0000102eU;
        regs[GaokunDsiProbe::kMdssUbwcCtrl2Off / 4U]       = 0x00000002U;
        regs[GaokunDsiProbe::kMdssUbwcPredOff / 4U]        = 0x00000001U;
    }

    bool map(uint32_t, uint32_t) { return true; }
    uint32_t read(uint32_t off) const { return (off < sizeof(regs)) ? regs[off / 4U] : UINT32_MAX; }
    void write(uint32_t off, uint32_t val) {
        if (off < sizeof(regs)) {
            if (off == GaokunDsiProbe::kMdssUbwcStaticOff) val &= forceReadback144Mask;
            regs[off / 4U] = val;
        }
    }
};

struct MockDpuBus {
    std::vector<uint32_t> regs;
    uint64_t clockUs = 1000ULL;
    bool advanceFramesOnPause = true;
    uint32_t injectVig1UbwcErrOnFlush = 0U;

    MockDpuBus() : regs(GaokunDpuProbe::kDpu0Len / 4U, 0U) {
        initLinearDualVig(false);
    }

    void initLinearDualVig(bool packedRgb565) {
        using namespace GaokunDpuProbe;
        std::fill(regs.begin(), regs.end(), 0U);
        // Active CTL_0 dual-DSI + dual-DSC + VIG0/VIG1 fetch topology (#36496 / #78079).
        wRaw(kCtlBase + kCtlFetchPipeOff,  0x30000U);
        wRaw(kCtlBase + kCtlIntfActiveOff, 0x6U);
        wRaw(kCtlBase + kCtlDscActiveOff,  0x3U);
        wRaw(kCtlBase + kCtlFlushRegOff,   0x20000000U); // Resident bit 29 (#36924)

        // Active dual INTF_1 + INTF_2 @ 120 Hz.
        wRaw(kIntf1Base + kIntfTimingEnOff, 1U);
        wRaw(kIntf2Base + kIntfTimingEnOff, 0U); // Slave EN=0 but STATUS=1 (#36924)
        wRaw(kIntf1Base + kIntfStatusOff,   1U);
        wRaw(kIntf2Base + kIntfStatusOff,   1U);
        wRaw(kIntf1Base + kIntfFrameCntOff, 1000U);
        wRaw(kIntf2Base + kIntfFrameCntOff, 1000U);

        for (unsigned i = 0U; i < 2U; ++i) {
            const uint32_t b = kVigBase + i * kSsppStride;
            wRaw(b + kSsppSrcSizeOff,  (2560U << 16) | 800U);
            wRaw(b + kSsppSrcXyOff,    i * 800U);
            wRaw(b + kSsppOutSizeOff,  (2560U << 16) | 800U);
            wRaw(b + kSsppOutXyOff,    0U); // Dual-LM LM_0/LM_1 local origin
            wRaw(b + kSsppSrc0AddrOff, 0xc6200000U);
            wRaw(b + kSsppYStride0Off, packedRgb565 ? 3200U : 6400U);
            wRaw(b + kSsppSrcFmtOff,   packedRgb565 ? gaokun::packed::format : 0x237ffU);
            wRaw(b + kSsppUnpackOff,   packedRgb565 ? 0x00020001U : 0x03020001U);
            wRaw(b + kSsppOpModeOff,   0x80000000U);
            wRaw(b + GaokunDsiProbe::kSsppFetchCfgOff, 0x00000087U);
            wRaw(b + GaokunDsiProbe::kVigQseed3BaseOff + GaokunDsiProbe::kQseed3HwVerOff, 0x3000U);
        }
    }

    void wRaw(uint32_t off, uint32_t val) { regs[off / 4U] = val; }
    bool map(uint32_t, uint32_t) { return true; }
    uint32_t read(uint32_t off) const {
        return (off / 4U < regs.size()) ? regs[off / 4U] : UINT32_MAX;
    }
    void write(uint32_t off, uint32_t val) {
        using namespace GaokunDpuProbe;
        if (off / 4U >= regs.size()) return;
        if ((off == kVigBase + GaokunDsiProbe::kSsppUbwcErrOff ||
             off == kVigBase + kSsppStride + GaokunDsiProbe::kSsppUbwcErrOff) &&
            (val & dpu_ubwc_rot::kUbwcErrClearBit)) {
            regs[off / 4U] = 0U;
            return;
        }
        if (off == kCtlBase + kCtlFlushRegOff) {
            regs[off / 4U] |= val;
            return;
        }
        regs[off / 4U] = val;
    }
    void barrier() {}
    uint64_t us() const { return clockUs; }
    void pause() {
        using namespace GaokunDpuProbe;
        clockUs += 500ULL;
        if (!advanceFramesOnPause) return;
        // Hardware latches VIG0/1 at VBlank, clears VIG flush bits 0..1 (leaving bit 29),
        // and increments both master & slave INTF frame counters in lockstep.
        regs[(kCtlBase + kCtlFlushRegOff) / 4U] &= ~3U;
        regs[(kIntf1Base + kIntfFrameCntOff) / 4U] += 1U;
        regs[(kIntf2Base + kIntfFrameCntOff) / 4U] += 1U;
        if (injectVig1UbwcErrOnFlush != 0U) {
            regs[(kVigBase + kSsppStride + GaokunDsiProbe::kSsppUbwcErrOff) / 4U] =
                injectVig1UbwcErrOnFlush;
        }
    }
};

// Unpack canonical DPU8 32-bit pixel word using SSPP_SRC_UNPACK_PATTERN:
//   element[0] = bits[7:0], element[1] = bits[15:8], element[2] = bits[23:16], element[3] = bits[31:24]
//   where C0_G = 0, C1_B = 1, C2_R = 2, C3_A = 3 -> returns macOS BGRA8 (0xAARRGGBB).
uint32_t dpuUnpackToBgra(uint32_t rawWord, uint32_t unpackReg, bool alphaEnable) {
    uint8_t comp[4]{};
    for (unsigned slot = 0U; slot < 4U; ++slot) {
        const uint8_t byteVal = static_cast<uint8_t>((rawWord >> (slot * 8U)) & 0xffU);
        const uint8_t cIdx = static_cast<uint8_t>((unpackReg >> (slot * 8U)) & 0xffU);
        assert(cIdx < 4U);
        comp[cIdx] = byteVal;
    }
    const uint8_t g = comp[0];
    const uint8_t b = comp[1];
    const uint8_t r = comp[2];
    const uint8_t a = alphaEnable ? comp[3] : 0xffU;
    return (uint32_t(a) << 24) | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
}

// Simulate DPU 8.0 Dual-VIG (VIG0 -> LM_0 left 800x2560, VIG1 -> LM_1 right 800x2560)
// UBWC 4.0 decode (decoded via real upstream Mesa fdl6_memcpy_tiled_to_linear!), inline ROT90
// + FLIP_LR/UD, and QSEED4 (preload 5/3) 1:1 pass-through onto the 1600x2560 portrait panel.
void simulateDpu8DualVigScanout(const MockMdssBus &mdss, const MockDpuBus &dpu,
                                const struct fd_dev_info &a690Info,
                                uint32_t expectedBoIova, const uint8_t *boMemory,
                                uint32_t *portraitPanelOut) {
    using namespace GaokunDpuProbe;
    using namespace dpu_ubwc_rot;

    const uint32_t mdss144 = mdss.read(GaokunDsiProbe::kMdssUbwcStaticOff);
    const uint8_t mdssHbb = static_cast<uint8_t>(((mdss144 >> 4) & 7U) + 13U);
    const uint8_t mdssSwiz = static_cast<uint8_t>(mdss144 & 7U);
    const bool mdssMt8 = ((mdss144 >> 12) & 1U) != 0U;
    assert(mdssSwiz == 6U && mdssMt8);

    struct fdl_ubwc_config mesaCfg{};
    mesaCfg.highest_bank_bit = mdssHbb;
    mesaCfg.bank_swizzle_levels = mdssSwiz;
    mesaCfg.macrotile_mode = FDL_MACROTILE_8_CHANNEL;

    struct fdl_layout mesaLayout{};
    struct fdl_image_params params{};
    params.format = PIPE_FORMAT_R8G8B8A8_UNORM;
    params.nr_samples = 1U;
    params.width0 = 2560U;
    params.height0 = 1600U;
    params.depth0 = 1U;
    params.mip_levels = 1U;
    params.array_size = 1U;
    params.tile_mode = TILE6_3;
    params.ubwc = true;
    assert(fdl6_layout_image(&mesaLayout, &a690Info, &params, nullptr));

    // Untile the BO pixel plane using REAL upstream Mesa fdl6_memcpy_tiled_to_linear
    // configured with MDSS's live HBB! If Producer HBB != MDSS HBB, Mesa untiling will scramble banks!
    std::vector<uint32_t> untiledRaw(2560U * 1600U, 0U);
    fdl6_memcpy_tiled_to_linear(
        0U, 0U, 2560U, 1600U,
        reinterpret_cast<char *>(untiledRaw.data()),
        reinterpret_cast<const char *>(boMemory + mesaLayout.slices[0].offset),
        &mesaLayout, 0U, 2560U * 4U, &mesaCfg);

    for (unsigned pipe = 0U; pipe < 2U; ++pipe) {
        const uint32_t b = kVigBase + pipe * kSsppStride;
        const uint32_t q = b + kQseedBaseOff;

        // Verify SSPP + UBWC4 + QSEED4 hardware invariants on each VIG pipe.
        const uint32_t srcSize = dpu.read(b + kSsppSrcSizeOff);
        const uint32_t srcXy   = dpu.read(b + kSsppSrcXyOff);
        const uint32_t outSize = dpu.read(b + kSsppOutSizeOff);
        const uint32_t src0    = dpu.read(b + kSsppSrc0AddrOff);
        const uint32_t src2    = dpu.read(b + kSsppSrc2AddrOff);
        const uint32_t ystr0   = dpu.read(b + kSsppYStride0Off) & 0xffffU;
        const uint32_t ystr1   = dpu.read(b + kSsppYStride1Off) & 0xffffU;
        const uint32_t fmt     = dpu.read(b + kSsppSrcFmtOff);
        const uint32_t unpack  = dpu.read(b + kSsppUnpackOff);
        const uint32_t op      = dpu.read(b + kSsppOpModeOff);
        const uint32_t fetch   = dpu.read(b + GaokunDsiProbe::kSsppFetchCfgOff);
        const uint32_t ubStatic = dpu.read(b + GaokunDsiProbe::kSsppUbwcStaticOff);

        const uint32_t srcW = srcSize & 0xffffU, srcH = srcSize >> 16;
        const uint32_t srcX = srcXy & 0xffffU,   srcY = srcXy >> 16;
        const uint32_t outW = outSize & 0xffffU, outH = outSize >> 16;

        assert(srcW == 2560U && srcH == 800U);
        assert(outW == 800U && outH == 2560U);
        assert(srcH <= 1088U); // SC8280XP rot_maxheight hardware limit (patch 0051/0056)
        assert(dpu.read(b + kSsppMultirectOpOff) == 0U); // Solo mode (patch 0053)
        assert(src2 == expectedBoIova && src0 == expectedBoIova + 0x13000U);
        assert(ystr0 == 10240U && ystr1 == 192U);
        assert(((fmt >> 30) & 3U) == 2U); // MDP_FETCH_UBWC
        assert((fmt & (1U << 11)) != 0U); // ROT90
        assert((op & (kOpBwcEn | kOpPeOverride)) == (kOpBwcEn | kOpPeOverride));
        assert(ubStatic == kUbwc4RgbStaticCtrl);
        assert((((fetch >> 18) & 7U) + 13U) == mdssHbb);
        assert(dpu.read(b + kSsppPixExtC0ReqOff) == ((srcH << 16) | srcW));

        // Verify QSEED4 is enabled with post-rotation 800x2560 size & preload (5, 3) (patch 0050).
        const uint32_t qOp = dpu.read(q + kQseedOpModeOff);
        const uint32_t qPre = dpu.read(q + kQseedPreloadOff);
        assert((qOp & 1U) == 1U); // Scaler MUST NOT be bypassed for rotated RGB!
        assert(((qOp >> 16) & 3U) == 3U); // DPU_SCALE_BIL for RGB, even at 1:1.
        assert((qPre & 0x7fU) == 5U && ((qPre >> 8) & 0x7fU) == 3U);
        assert(dpu.read(q + kQseedSrcSizeYOff) == ((outH << 16) | outW));
        assert(dpu.read(q + kQseedDstSizeOff)  == ((outH << 16) | outW));
        assert(dpu.read(q + kQseedPhaseStepYH) == (1U << 21));
        assert(dpu.read(q + kQseedPhaseStepYV) == (1U << 21));

        // Verify every UBWC flag byte in this pipe's 2560x800 crop equals 0x1F (uncompressed).
        for (uint32_t by = srcY / 4U; by < (srcY + srcH) / 4U; ++by) {
            for (uint32_t bx = srcX / 16U; bx < (srcX + srcW) / 16U; ++bx) {
                const uint8_t flag = boMemory[by * ystr1 + bx];
                assert(flag == ubwc4::kUncompressedFlagByte);
            }
        }

        const bool alphaEn = (fmt & (1U << 8)) != 0U;
        const bool flipLr  = (op & kOpFlipLr) != 0U;
        const bool flipUd  = (op & kOpFlipUd) != 0U;
        const uint32_t lmXOffset = pipe * 800U; // LM_0 = left [0..799], LM_1 = right [800..1599]

        // Apply exact hardware SSPP flip + clockwise ROT90 (patch 0049 measured LM CRC):
        //   ROT90 alone (flipLr=0, flipUd=0): clockwise (lx, ly) -> (srcH - 1 - ly, lx)
        //   ROT90 + FLIP_LR + FLIP_UD:        CCW       (lx, ly) -> (ly, srcW - 1 - lx)
        for (uint32_t ly = 0U; ly < srcH; ++ly) {
            for (uint32_t lx = 0U; lx < srcW; ++lx) {
                const uint32_t fx = flipLr ? (srcW - 1U - lx) : lx;
                const uint32_t fy = flipUd ? (srcH - 1U - ly) : ly;
                const uint32_t outX = (srcH - 1U - fy);
                const uint32_t outY = fx;
                const uint32_t raw = untiledRaw[size_t(srcY + ly) * 2560U + (srcX + lx)];
                const uint32_t bgra = dpuUnpackToBgra(raw, unpack, alphaEn);
                portraitPanelOut[size_t(outY) * 1600U + (lmXOffset + outX)] = bgra;
            }
        }
    }
}

void verifyMesaLayoutAndBankMasks(const struct fd_dev_info &a690Info) {
    // 1. Compare computeRgb32Layout() against real fdl6_layout_image across 4 geometries.
    const uint32_t dims[][2] = {{2560, 1600}, {1600, 2560}, {1024, 724}, {3048, 2032}};
    for (const auto &d : dims) {
        const auto gk = ubwc4::computeRgb32Layout(d[0], d[1]);
        assert(gk.valid);

        struct fdl_layout ml{};
        struct fdl_image_params p{};
        p.format = PIPE_FORMAT_B8G8R8A8_UNORM;
        p.nr_samples = 1U;
        p.width0 = d[0];
        p.height0 = d[1];
        p.depth0 = 1U;
        p.mip_levels = 1U;
        p.array_size = 1U;
        p.tile_mode = TILE6_3;
        p.ubwc = true;
        assert(fdl6_layout_image(&ml, &a690Info, &p, nullptr));

        assert(gk.flagOffset   == fdl_ubwc_offset(&ml, 0, 0));
        assert(gk.flagPitch    == fdl_ubwc_pitch(&ml, 0));
        assert(gk.flagBytes    == ml.ubwc_slices[0].size0);
        assert(gk.pixelOffset  == fdl_surface_offset(&ml, 0, 0));
        assert(gk.pixelPitch   == fdl_pitch(&ml, 0));
        assert(gk.pixelBytes   == ml.slices[0].size0);
        assert(gk.totalBytes4K == ml.size);
    }

    // 2. Compare macrotileBankMask & macrotileBankShift against real fdl6_get_bank_mask/shift
    //    across all 6 diagnostic pitches from UBWC_TABLETS.md for both HBB 15 and HBB 16.
    struct PitchCase { uint32_t width, pitch, mask15, mask16; };
    const PitchCase cases[] = {
        {1024,  4096, 3, 1},
        {1600,  6400, 0, 0},
        {2560, 10240, 1, 0}, // Gaokun3 landscape target: HBB 15 != HBB 16!
        {3008, 12032, 0, 0},
        {3072, 12288, 3, 1},
        {4096, 16384, 3, 3},
    };
    for (const auto &c : cases) {
        struct fdl_layout ml{};
        struct fdl_image_params p{};
        p.format = PIPE_FORMAT_B8G8R8A8_UNORM;
        p.nr_samples = 1U;
        p.width0 = c.width;
        p.height0 = 64U;
        p.depth0 = 1U;
        p.mip_levels = 1U;
        p.array_size = 1U;
        p.tile_mode = TILE6_3;
        p.ubwc = true;
        assert(fdl6_layout_image(&ml, &a690Info, &p, nullptr));
        assert(fdl_pitch(&ml, 0) == c.pitch);

        for (uint8_t hbb : {uint8_t(15), uint8_t(16)}) {
            struct fdl_ubwc_config mc{};
            mc.highest_bank_bit = hbb;
            mc.bank_swizzle_levels = 0x6U;
            mc.macrotile_mode = FDL_MACROTILE_8_CHANNEL;

            const ubwc4::Config gc{hbb, 0x6U, true, true};
            const auto gl = ubwc4::computeRgb32Layout(c.width, 64U);
            const uint32_t mMask  = fdl6_get_bank_mask(&ml, 0, &mc);
            const uint32_t mShift = fdl6_get_bank_shift(&mc);
            const uint32_t gMask  = ubwc4::macrotileBankMask(gl.macrotileStride, gc);
            const uint32_t gShift = ubwc4::macrotileBankShift(gc);
            assert(mMask == gMask && mShift == gShift);
            assert(gMask == (hbb == 15U ? c.mask15 : c.mask16));
            assert(gShift == uint32_t(hbb - 1U));
        }
    }
}

void verifyFullFrameMesaTilingDifferential(const struct fd_dev_info &a690Info) {
    constexpr uint32_t W = 2560U, H = 1600U;
    const auto gl = ubwc4::kGaokunLandscapeLayout;

    struct fdl_layout ml{};
    struct fdl_image_params p{};
    p.format = PIPE_FORMAT_B8G8R8A8_UNORM;
    p.nr_samples = 1U;
    p.width0 = W;
    p.height0 = H;
    p.depth0 = 1U;
    p.mip_levels = 1U;
    p.array_size = 1U;
    p.tile_mode = TILE6_3;
    p.ubwc = true;
    assert(fdl6_layout_image(&ml, &a690Info, &p, nullptr));

    std::vector<uint32_t> linear(size_t(W) * H);
    for (uint32_t y = 0U; y < H; ++y) {
        for (uint32_t x = 0U; x < W; ++x) {
            linear[size_t(y) * W + x] = ubwc4::canaryPixelBgra(x, y, W, H);
        }
    }

    std::vector<uint8_t> tiledHbb15(gl.pixelBytes, 0U);
    std::vector<uint8_t> tiledHbb16(gl.pixelBytes, 0U);
    std::vector<uint8_t> mesaTiled(gl.pixelBytes, 0U);
    std::vector<uint32_t> roundtrip(size_t(W) * H, 0U);

    for (uint8_t hbb : {uint8_t(15), uint8_t(16)}) {
        struct fdl_ubwc_config mc{};
        mc.highest_bank_bit = hbb;
        mc.bank_swizzle_levels = 0x6U;
        mc.macrotile_mode = FDL_MACROTILE_8_CHANNEL;
        const ubwc4::Config gc{hbb, 0x6U, true, true};

        auto &gkOut = (hbb == 15U) ? tiledHbb15 : tiledHbb16;
        std::fill(mesaTiled.begin(), mesaTiled.end(), 0U);
        fdl6_memcpy_linear_to_tiled(
            0U, 0U, W, H,
            reinterpret_cast<char *>(mesaTiled.data()),
            reinterpret_cast<const char *>(linear.data()),
            &ml, 0U, W * 4U, &mc);
        assert(ubwc4::encodeTiledWords(linear.data(), W * 4U, gkOut.data(), gl, gc));

        // 0-byte difference across all 16,384,000 bytes against real Mesa fd6_tiled_memcpy!
        assert(std::memcmp(mesaTiled.data(), gkOut.data(), gl.pixelBytes) == 0);

        std::fill(roundtrip.begin(), roundtrip.end(), 0U);
        assert(ubwc4::decodeTiledWords(gkOut.data(), roundtrip.data(), W * 4U, gl, gc));
        assert(std::memcmp(roundtrip.data(), linear.data(), linear.size() * 4U) == 0);
    }

    // Confirm HBB 15 and HBB 16 produce distinct bank layouts at 2560x1600 (pitch 10240).
    assert(std::memcmp(tiledHbb15.data(), tiledHbb16.data(), gl.pixelBytes) != 0);
}

void verifyDpu8DualVigEndToEndAndFaults(const struct fd_dev_info &a690Info) {
    using namespace dpu_ubwc_rot;
    static_assert(GaokunPanelMode::liveWithCover(1,true,9,5,true,false));
    static_assert(!GaokunPanelMode::liveWithCover(1,false,9,5,true,false));
    static_assert(!GaokunPanelMode::liveWithCover(2,true,9,5,true,false));
    static_assert(!GaokunPanelMode::liveWithCover(1,true,9,5,true,true));
    static_assert(!GaokunPanelMode::liveWithCover(1,true,6,5,true,false));
    static_assert(!GaokunPanelMode::liveWithCover(1,true,9,4,true,false));
    static_assert(!GaokunPanelMode::liveWithCover(1,true,9,5,false,false));
    static_assert(GaokunPanelMode::liveReady(0,false,false));
    static_assert(!GaokunPanelMode::liveReady(1,false,true));
    static_assert(!GaokunPanelMode::liveReady(1,true,false));
    static_assert(GaokunPanelMode::liveReady(1,true,true));
    static_assert(GaokunPanelMode::liveFlex(true,0,false,5));
    static_assert(GaokunPanelMode::liveFlex(true,1,true,5));
    static_assert(!GaokunPanelMode::liveFlex(true,1,false,5));
    static_assert(!GaokunPanelMode::liveFlex(false,1,true,5));
    static_assert(!GaokunPanelMode::liveFlex(true,1,true,1));
    static_assert(!GaokunPanelMode::liveFlex(true,1,true,6));
    // Match A2D's destination to the actual two-plane layout consumed by VIG.
    for (bool rotate : {false, true}) for (unsigned slot : {0U, 1U}) {
        uint32_t words[256]{};
        const auto surface = fullUbwcSurface(slot, rotate);
        const auto base = fullUbwcGpuVa(slot);
        const auto stamp = nm::blit::marker(slot);
        const auto n = nm::blit::encodeUbwc4(words, 256, gkproof::frameBase, base, stamp, 1, slot, rotate);
        assert(n && n <= 256);
        auto reg = [&](uint32_t offset, unsigned count = 1U) {
            const auto *header = std::find(words, words+n, a690::pm4Type4Header(offset, count));
            assert(size_t(words+n-header) > count);
            if (count == 2) assert(header[2] == 0);
            return header[1];
        };
        const auto corner = ((surface.height-1U) << 16) | (surface.width-1U);
        assert(reg(0x8c00) == (rotate ? 0x00f03000U : 0x00f03001U));
        assert(reg(0x8400) == reg(0x8c00));
        assert(reg(0x8406) == corner && reg(0x840b) == corner);
        assert(reg(0x8c20, 2) == base);
        assert(reg(0x8c18, 2) == base + (surface.pixelIova - surface.flagIova));
        assert((reg(0x8c1a) << 6) == surface.pixelPitch);
        assert((reg(0x8c22) << 6) == surface.flagPitch);
        assert(!nm::blit::encodeUbwc4(words, n-1, gkproof::frameBase, base, stamp, 1, slot, rotate));
    }
    // Both orientations use address-only flips. A pair of different
    // orientations would retain the wrong pitch after the first flip.
    {
        MockMdssBus mdss;
        MockDpuBus dpu;
        dpu.initLinearDualVig(false);
        Scanout<MockMdssBus,MockDpuBus> scan(mdss,dpu);
        const SurfaceDesc mixed[]={fullUbwcSurface(1),fullUbwcSurface(0,true)};
        assert(scan.preflight<true>(16U,true));
        assert(!scan.enter(mixed,2) && scan.lastError()==Error::InvalidArg);
        assert(!scan.held() && !scan.active());
        assert(scan.restore(true));
    }
    for (bool rotate : {false, true}) for (bool fault : {false, true}) {
        using namespace GaokunDpuProbe;
        MockMdssBus mdss;
        MockDpuBus dpu;
        dpu.initLinearDualVig(false);
        Scanout<MockMdssBus,MockDpuBus> scan(mdss,dpu);
        const SurfaceDesc slots[]={fullUbwcSurface(1,rotate),fullUbwcSurface(0,rotate)};
        assert(scan.preflight<true>(16U,true));
        assert(scan.enter(slots,2,Orientation::ClockwiseMac));
        assert(scan.readyForTiming() && scan.acquireFlagIova(1)==slots[1].flagIova);
        for(unsigned i=0;i<2;++i) {
            const auto b=kVigBase+i*kSsppStride;
            assert(dpu.read(b+kSsppSrcFmtOff)==(rotate?kSrcFmtXbgr8888UbwcRot:kSrcFmtXbgr8888UbwcNoRot));
            assert(dpu.read(b+kSsppYStride0Off)==(rotate?10240U:6400U));
            assert(dpu.read(b+kSsppYStride1Off)==(rotate?192U:128U));
            assert(dpu.read(b+kSsppCdpCntlOff)==kCdpUbwcEnable);
            assert(dpu.read(b+kSsppQosCtrlOff)==kQosCtrlDangerSafeEn);
            assert(fullUbwcWriteAllowed(b+kSsppSrc0AddrOff,slots[i].pixelIova,rotate));
            assert(!fullUbwcWriteAllowed(b+kSsppSrc0AddrOff,fullUbwcSurface(1-i,!rotate).pixelIova,rotate));
            assert(dpu.read(b+kSsppSrc0AddrOff)==slots[0].pixelIova);
        }
        assert(scan.present(1,true,true));
        if(fault)dpu.injectVig1UbwcErrOnFlush=1;
        dpu.pause();
        if(fault) {
            assert(!scan.readyForTiming() && scan.lastError()==Error::UbwcDecodeErr);
            dpu.injectVig1UbwcErrOnFlush=0;
        } else {
            assert(scan.readyForTiming() && scan.acquireFlagIova(0)==slots[0].flagIova);
            assert(scan.present(0,true) && scan.readyForTiming());
        }
        assert(scan.restore(true) && !scan.active() && !scan.held());
        assert(mdss.read(GaokunDsiProbe::kMdssUbwcStaticOff)==0x102eU);
    }
    {
        using namespace GaokunDpuProbe;
        struct LockedMdss {
            MockMdssBus bus{};
            unsigned read(unsigned off) const {return bus.read(off);}
        } mdss;
        struct Trial:MockDpuBus {
            unsigned flushes=0;
            unsigned dropFirst=0,dropSecond=0,opXor=0;
            bool freezeRestore=false,lateError=false;
            bool stuckFlush=false,stuckCounter=false,split=false,wrongMode=false,wrongAddr=false;
            void write(unsigned o,unsigned v) {
                assert(trialWriteAllowed(o,v));
                if(o==kCtlBase+kCtlFlushRegOff) {
                    ++flushes;
                    if(flushes==2 && freezeRestore)advanceFramesOnPause=false;
                    if(flushes==1)for(unsigned i=0;i<2;i++) {
                        const unsigned b=kVigBase+i*kSsppStride,q=b+kQseedBaseOff;
                        assert(read(b+kSsppSrcSizeOff)==((386U<<16)|2560));
                        assert(read(b+kSsppSrcXyOff)==(i ? 0u : 382U<<16));
                        assert(read(q+kQseedPreloadOff)==(i ? 0x03070307U : 0x03050305U));
                        assert(read(q+kQseedPhaseStepYH)==(384U<<21)/800);
                        assert(read(q+kQseedSrcSizeYOff)==((2560U<<16)|386));
                        assert(read(q+kQseedOpModeOff)==0x80034001U);
                    }
                }
                MockDpuBus::write(o,v);
            }
            void pause() {
                if(lateError && clockUs>=1500 && flushes==1)injectVig1UbwcErrOnFlush=0x10;
                if(flushes==1 && stuckCounter)advanceFramesOnPause=false;
                if(flushes==2 && stuckCounter)advanceFramesOnPause=true;
                MockDpuBus::pause();
                if(split)wRaw(kIntf2Base+kIntfFrameCntOff,read(kIntf1Base+kIntfFrameCntOff)+(flushes==1));
                if(flushes!=1)return;
                const unsigned drop=clockUs==1500 ? dropFirst : dropSecond;
                for(unsigned i=0;i<2;++i)
                    wRaw(kVigBase+i*kSsppStride+kQseedBaseOff+kQseedOpModeOff,
                         0x80034001U ^ (((drop>>i)&1U)<<31) ^ opXor);
                if(stuckFlush)wRaw(kCtlBase+kCtlFlushRegOff,3);
                if(wrongMode) {
                    wRaw(kVigBase+kQseedBaseOff+kQseedOpModeOff,0x80014001);
                    wRaw(kVigBase+kSsppStride+GaokunDsiProbe::kSsppFetchCfgOff,0x87);
                }
                if(wrongAddr)wRaw(kVigBase+kSsppSrc2AddrOff,0);
            }
        };
        assert(!trialWriteAllowed(kCtlBase+kCtlFlushRegOff,7) &&
               !trialWriteAllowed(kVigBase+kSsppSrc0AddrOff,packed::plane(2)) &&
               !trialWriteAllowed(kIntf1Base,0) && !trialWriteAllowed(kVigBase+2*kSsppStride,0));
        for(unsigned slot=0;slot<2;slot++) {
            Trial bus;
            bus.initLinearDualVig(true);
            for(unsigned i=0;i<2;i++)
                bus.wRaw(kVigBase+i*kSsppStride+kSsppSrc0AddrOff,packed::plane(slot^1U));
            auto before=bus.regs;
            assert(ubwc_trial::show(mdss,bus,slot^1U).rc && bus.regs==before && !bus.flushes);
            auto r=ubwc_trial::show(mdss,bus,slot);
            assert(!r.rc && r.entered && r.left==1 && r.right==1 && r.restored && !r.unsafe && bus.flushes==2);
            for(auto off:{kIntf1Base,kIntf2Base})before[(off+kIntfFrameCntOff)/4]+=3;
            assert(bus.regs==before);
        }
        // Both pipes must read back the very same word for both scans.
        for(unsigned a=0;a<4;++a)for(unsigned b=0;b<4;++b) {
            Trial t;
            t.initLinearDualVig(true);
            t.dropFirst=a;
            t.dropSecond=b;
            auto r=ubwc_trial::show(mdss,t,1);
            const bool entered=a==0 || a==3;
            const bool ok=entered && a==b;
            assert(r.entered==entered && r.rc==(ok ? 0U : 15U));
            assert(r.restored==1 && !r.unsafe && t.flushes==2);
            assert(r.blend[0]==(3U^a) && r.blend[1]==(entered ? (3U^b) : 4U));
            if(!ok)assert(r.trace.firstXor==0x80000000U);
        }
        for(unsigned bit=0;bit<31;++bit) {
            Trial t;
            t.initLinearDualVig(true);
            t.opXor=1U<<bit;
            auto r=ubwc_trial::show(mdss,t,1);
            assert(r.rc==15 && !r.entered && r.restored && !r.unsafe);
            assert(r.trace.firstXor==t.opXor && r.trace.mask[0]==0x8000 && r.trace.mask[1]==0x8000);
        }
        for(unsigned i=0;i<2;++i) {
            Trial t;
            t.initLinearDualVig(true);
            t.wRaw(kVigBase+i*kSsppStride+kQseedBaseOff+kQseedHwVerOff,0x3001U);
            t.dropFirst=t.dropSecond=3;
            auto r=ubwc_trial::show(mdss,t,1);
            assert(r.rc==15 && !r.entered && r.restored && !r.unsafe);
        }
        std::puts("PASS compact QSEED4 dual VIG agreement, two scans, exact revision and all 31 other bits");
        Trial late;
        late.initLinearDualVig(true);
        late.lateError=true;
        auto r=ubwc_trial::show(mdss,late,1);
        assert(r.rc==12 && r.entered && r.e1==0x10 && r.restored && !r.unsafe);
        for(unsigned k=0;k<6;k++) {
            Trial t;
            t.initLinearDualVig(true);
            t.stuckFlush=k==0;
            t.stuckCounter=k==1;
            t.split=k==2;
            t.wrongMode=k==3 || k==5;
            t.wrongAddr=k==4;
            if(k==5)t.injectVig1UbwcErrOnFlush=0x10;
            auto err=ubwc_trial::show(mdss,t,1);
            assert(!err.entered && !err.unsafe && err.restored==1 && t.flushes==2);
            const auto &f=err.trace;
            if(k<3) {
                assert(err.rc==11 && !f.mask[0] && !f.mask[1] && !f.firstXor);
                assert(!(f.wait&64) && bool(f.wait&32)==(k==0));
            } else {
                assert(err.rc==(k==5 ? 12u : 15u) && (f.wait&64));
                assert(err.e1==(k==5 ? 0x10u : 0u));
                if(k==4)assert(f.mask[0]==16u*2 && f.mask[1]==0 && !f.firstXor);
                else assert(f.mask[0]==(1u<<15) && f.mask[1]==(1u<<12) && f.firstXor==0x20000u);
            }
        }
        ubwc_trial::Result maxRow{15,1,1,4,4,UINT32_MAX,UINT32_MAX,false,
                                  {255,{0x1ffffff,0x1ffffff},UINT32_MAX}};
        char row[96];
        maxRow.format(row);
        assert(std::strlen(row)==95 && std::strstr(row," q=44 w=ff l=1ffffff r=1ffffff x=ffffffff"));
        std::puts("PASS DUBT flush, counter, desync, per-pipe masks, address redaction and late errors");
        Trial stuck;
        stuck.initLinearDualVig(true);
        stuck.freezeRestore=true;
        r=ubwc_trial::show(mdss,stuck,1);
        assert(r.rc && r.entered && !r.restored && r.unsafe);
        std::puts("PASS DUBT two VIGs, seam, protected front, late error + exact restore, timeout pin");
    }
    constexpr uint32_t W = 2560U, H = 1600U;
    const auto gl = ubwc4::kGaokunLandscapeLayout;

    // Build landscape macOS BGRA8 canary frame (slot 0) & inverted canary frame (slot 1).
    std::vector<uint32_t> landscape0(size_t(W) * H), landscape1(size_t(W) * H);
    for (uint32_t y = 0U; y < H; ++y) {
        for (uint32_t x = 0U; x < W; ++x) {
            const uint32_t p = ubwc4::canaryPixelBgra(x, y, W, H);
            landscape0[size_t(y) * W + x] = p;
            landscape1[size_t(y) * W + x] = p ^ 0x0055aa33U;
        }
    }
    std::vector<uint8_t> bo0(gl.totalBytes16K, 0xa5U), bo1(gl.totalBytes16K, 0xa5U);
    assert(ubwc4::packLinearBgraToUbwcBo(
        landscape0.data(), W * 4U, bo0.data(), uint32_t(bo0.size()), gl,
        ubwc4::kSc8280xpLinuxA690Config));
    assert(ubwc4::packLinearBgraToUbwcBo(
        landscape1.data(), W * 4U, bo1.data(), uint32_t(bo1.size()), gl,
        ubwc4::kSc8280xpLinuxA690Config));

    // Verify all 77,824 flag plane bytes (including aligned padding) are 0x1F, NEVER 0xFF or 0xA5.
    for (uint32_t i = 0U; i < gl.flagBytes; ++i) {
        assert(bo0[i] == ubwc4::kUncompressedFlagByte);
        assert(bo1[i] == ubwc4::kUncompressedFlagByte);
    }

    // The production preflight compiles with a read-only bus and cannot
    // reprogram HBB, even if a caller were to supply the wrong flag.
    {
        MockMdssBus mdss;
        MockDpuBus dpu;
        dpu.initLinearDualVig(true);
        Scanout<MockMdssBus, MockDpuBus> ro(mdss,dpu);
        const auto old=mdss.regs;
        assert(ro.preflight<false>(15U,false) && !ro.active());
        assert(!ro.preflight<false>(16U,true) && mdss.regs==old);
        dpu.wRaw(GaokunDpuProbe::kVigBase+GaokunDsiProbe::kSsppUbwcErrOff,1U);
        Scanout<MockMdssBus, MockDpuBus> sticky(mdss,dpu);
        assert(!sticky.preflight<false>(15U,false) && sticky.lastError()==Error::UbwcDecodeErr);
        assert(!sticky.active() && !sticky.held());
        const SurfaceDesc gop{packed::boot,packed::boot+gl.pixelOffset,2*packed::bytes,
                              2560U,1600U,uint16_t(gl.pixelPitch),uint16_t(gl.flagPitch),15U,false};
        assert(!gop.validForPanel());
    }

    // 1. HBB mismatch refusal when MDSS is still at UEFI HBB=15 (0x102e) and reprogram is disallowed.
    {
        MockMdssBus mdss;
        MockDpuBus  dpu;
        Scanout<MockMdssBus, MockDpuBus> rot(mdss, dpu);
        assert(!rot.preflight(16U, false));
        assert(rot.lastError() == Error::HbbMismatch);
    }

    // 2. MDSS_UBWC_STATIC readback failure rolls back cleanly to 0x102e.
    {
        MockMdssBus mdss;
        MockDpuBus  dpu;
        mdss.forceReadback144Mask = ~0x10U; // Corrupt bit 4 on write
        Scanout<MockMdssBus, MockDpuBus> rot(mdss, dpu);
        assert(!rot.preflight(16U, true));
        assert(rot.lastError() == Error::MdssReadback);
        assert((mdss.read(GaokunDsiProbe::kMdssUbwcStaticOff) & mdss.forceReadback144Mask) ==
               (0x102eU & mdss.forceReadback144Mask));
    }

    // 3. Full ClockwiseMac (macOS GaokunLivePresent parity) lifecycle:
    //    preflight(16, true) -> enter(2 slots) -> 4,096,000-pixel scanout check ->
    //    sync + async fast flip -> exact restore to saved 16-bit RGB565 linear scanout + MDSS 0x102e.
    {
        MockMdssBus mdss;
        MockDpuBus  dpu;
        dpu.initLinearDualVig(true /* start from live GaokunDpuPacked RGB565! */);
        for(unsigned i=0;i<2;i++) for(unsigned k=0;k<8;k++)
            dpu.wRaw(GaokunDpuProbe::kVigBase+i*GaokunDpuProbe::kSsppStride+kQseedBaseOff+kPhaseRegs[k],1+8*i+k);
        const auto dpuBefore = dpu.regs;

        Scanout<MockMdssBus, MockDpuBus> rot(mdss, dpu);
        assert(rot.preflight(16U, true));
        assert(rot.mdssHbb() == 16U && rot.liveMdss144 == 0x103eU);

        const SurfaceDesc descs[2] = {
            {0xc6200000U, 0xc6200000U + gl.pixelOffset, gl.totalBytes16K,
             2560U, 1600U, uint16_t(gl.pixelPitch), uint16_t(gl.flagPitch), 16U, true},
            {0xc71b4000U, 0xc71b4000U + gl.pixelOffset, gl.totalBytes16K,
             2560U, 1600U, uint16_t(gl.pixelPitch), uint16_t(gl.flagPitch), 16U, true},
        };
        assert(descs[0].validForPanel() && descs[1].validForPanel());
        assert(uint64_t(descs[1].flagIova) + descs[1].totalBytes <= 0xc8600000ULL); // Fits in 36 MiB!

        assert(rot.enter(descs, 2U, Orientation::ClockwiseMac));
        assert(rot.active() && !rot.held() && rot.activeSlot() == 0U && rot.flips == 1U);

        std::vector<uint32_t> panel(1600U * 2560U, 0U);
        simulateDpu8DualVigScanout(mdss, dpu, a690Info, descs[0].flagIova, bo0.data(), panel.data());

        // Compare ALL 4,096,000 portrait pixels against macOS GaokunLivePresent.inc:266:
        //   k = x * height + height - 1 - y  (portrait[x * 1600 + (1599 - y)] == landscape[y * 2560 + x])
        for (uint32_t y = 0U; y < H; ++y) {
            for (uint32_t x = 0U; x < W; ++x) {
                const uint32_t k = x * H + (H - 1U - y);
                assert(panel[k] == landscape0[size_t(y) * W + x]);
            }
        }
        // Explicit 4-corner + center dual-VIG seam assertions in portrait panel coordinates:
        assert(panel[0U * 1600U + 1599U]    == 0xffff2010U); // Landscape TL -> Portrait TR
        assert(panel[2559U * 1600U + 1599U] == 0xff10e030U); // Landscape TR -> Portrait BR
        assert(panel[0U * 1600U + 0U]       == 0xff2060ffU); // Landscape BL -> Portrait TL
        assert(panel[2559U * 1600U + 0U]    == 0xffffe010U); // Landscape BR -> Portrait BL
        for (uint32_t py = 0U; py < 2560U; ++py) {
            assert(panel[py * 1600U + 799U] == 0xff00ffffU); // VIG0 right edge (src y=800): Cyan
            assert(panel[py * 1600U + 800U] == 0xffff00ffU); // VIG1 left  edge (src y=799): Magenta
        }

        // Synchronous fast flip to slot 1:
        assert(rot.acquireFlagIova(0U) == 0U); // Refuse acquiring active front slot!
        rot.clearError();
        assert(rot.acquireFlagIova(1U) == descs[1].flagIova);
        assert(rot.present(1U, true, false));
        assert(rot.activeSlot() == 1U && rot.flips == 2U);

        std::fill(panel.begin(), panel.end(), 0U);
        simulateDpu8DualVigScanout(mdss, dpu, a690Info, descs[1].flagIova, bo1.data(), panel.data());
        for (uint32_t y = 0U; y < H; ++y) {
            for (uint32_t x = 0U; x < W; ++x) {
                assert(panel[x * H + (H - 1U - y)] == landscape1[size_t(y) * W + x]);
            }
        }

        // Deferred (async) fast flip back to slot 0 + drain():
        assert(rot.acquireFlagIova(0U) == descs[0].flagIova);
        assert(rot.present(0U, true, true));
        assert(rot.held() && rot.posts == 1U);
        assert(rot.drain());
        assert(!rot.held() && rot.activeSlot() == 0U && rot.flips == 3U);

        char diag[96]{};
        rot.formatDiagRow(diag, sizeof(diag));
        assert(std::strlen(diag) > 0U && std::strlen(diag) < 96U);

        // Atomic restore back to pre-UBWC RGB565 linear Dual-VIG + UEFI MDSS 0x102e:
        assert(rot.restore(true));
        assert(!rot.active() && rot.activeSlot() == 2U && rot.restores == 1U);
        assert(mdss.read(GaokunDsiProbe::kMdssUbwcStaticOff) == 0x102eU);

        // Every VIG0/VIG1 SSPP & QSEED4 register (ignoring advancing INTF frame counters & cleared CTL flush)
        // matches pre-UBWC RGB565 state bit-for-bit!
        for (unsigned i = 0U; i < 2U; ++i) {
            const uint32_t b = GaokunDpuProbe::kVigBase + i * GaokunDpuProbe::kSsppStride;
            for (uint32_t off = 0U; off < 0x180U; off += 4U) {
                assert(dpu.read(b + off) == dpuBefore[(b + off) / 4U]);
            }
            for (uint32_t off=0;off<=kQseedPhaseInitUvV;off+=4) {
                const auto q=b+kQseedBaseOff+off;
                assert(dpu.read(q)==dpuBefore[q/4]);
            }
        }
    }

    // 4. CounterClockwiseDrm (Linux patch 0049 DRM_MODE_ROTATE_90 = ROT90 | FLIP_LR | FLIP_UD) parity.
    {
        MockMdssBus mdss;
        MockDpuBus  dpu;
        Scanout<MockMdssBus, MockDpuBus> rot(mdss, dpu);
        assert(rot.preflight(16U, true));
        const SurfaceDesc desc{
            0xc71a0000U, 0xc71a0000U + gl.pixelOffset, gl.totalBytes16K,
            2560U, 1600U, uint16_t(gl.pixelPitch), uint16_t(gl.flagPitch), 16U, false /* XBGR8888 */
        };
        assert(rot.enter(&desc, 1U, Orientation::CounterClockwiseDrm));
        std::vector<uint32_t> panel(1600U * 2560U, 0U);
        simulateDpu8DualVigScanout(mdss, dpu, a690Info, desc.flagIova, bo0.data(), panel.data());
        for (uint32_t py = 0U; py < 2560U; ++py) {
            for (uint32_t px = 0U; px < 1600U; ++px) {
                // CCW: dst(px, py) = src(2559 - py, px) with XBGR8888 alpha forced to 0xFF.
                assert(panel[py * 1600U + px] == (landscape0[size_t(px) * W + (2559U - py)] | 0xff000000U));
            }
        }
        assert(rot.restore(true));
    }

    // 5. Sticky SSPP_UBWC_ERROR_STATUS injection on VIG1 during enter() triggers instant rollback
    //    to the intact boot 32-bit GOP framebuffer!
    {
        MockMdssBus mdss;
        MockDpuBus  dpu;
        dpu.injectVig1UbwcErrOnFlush = 0x00000001U;
        Scanout<MockMdssBus, MockDpuBus> rot(mdss, dpu);
        assert(rot.preflight(16U, true));
        const SurfaceDesc desc{
            0xc71a0000U, 0xc71a0000U + gl.pixelOffset, gl.totalBytes16K,
            2560U, 1600U, uint16_t(gl.pixelPitch), uint16_t(gl.flagPitch), 16U, false
        };
        dpu.injectVig1UbwcErrOnFlush = 0x00000001U;
        assert(!rot.enter(&desc, 1U, Orientation::ClockwiseMac));
        assert(rot.lastError() == Error::UbwcDecodeErr && rot.ubwcErrors == 1U && !rot.active());
        assert(rot.restores == 1U && !rot.held());
        // Confirm linear boot GOP (0xc6200000, 0x237ff, QSEED off) was automatically restored!
        assert(dpu.read(GaokunDpuProbe::kVigBase + GaokunDpuProbe::kSsppSrc0AddrOff) == 0xc6200000U);
        assert(dpu.read(GaokunDpuProbe::kVigBase + GaokunDpuProbe::kSsppSrcFmtOff) == 0x237ffU);
        assert(dpu.read(GaokunDpuProbe::kVigBase + kQseedBaseOff + kQseedOpModeOff) == 0U);
    }
}

} // namespace

int main() {
    struct fd_dev_id devId{};
    devId.chip_id = kChipIdA690;
    const struct fd_dev_info *rawInfo = fd_dev_info_raw(&devId);
    assert(rawInfo != nullptr && rawInfo->chip == 6);

    verifyMesaLayoutAndBankMasks(*rawInfo);
    verifyFullFrameMesaTilingDifferential(*rawInfo);
    verifyDpu8DualVigEndToEndAndFaults(*rawInfo);

    std::puts("PASS ubwc4_dpu8_rot_host: 0-byte Mesa fd6 differential (HBB 15 & 16, 16.38 MB), "
              "4,096,000-px DPU8 Dual-VIG+QSEED4 CW/CCW seam parity, HBB/UBWC-err atomic restore");
    return 0;
}
