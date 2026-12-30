// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpuUbwcRot.h: SC8280XP DPU 8.0 Dual-VIG (VIG0 + VIG1) UBWC 4.0 32-bit RGB
// (XBGR8888 / ABGR8888) Inline 90-Degree Hardware Rotation & Atomic Restore Engine.
//
// Grounded verbatim in:
//   - gaokun3-linux 40e39f45:
//       drivers/gpu/drm/msm/msm_mdss.c (msm_mdss_6x_setup_ubwc)
//       drivers/gpu/drm/msm/disp/mdp_format.c (mdp_formats_ubwc: unpack 0x03010002)
//       drivers/gpu/drm/msm/disp/dpu1/dpu_formats.c (meta @ SRC2_ADDR, pixels @ SRC0_ADDR)
//       drivers/gpu/drm/msm/disp/dpu1/dpu_hw_sspp.c (ROT90, BWC_EN, PE_OVERRIDE, FETCH_CONFIG)
//       drivers/gpu/drm/msm/disp/dpu1/dpu_hw_util.c (QSEED3/4 PRELOAD bits[6:0]/bits[14:8])
//   - gaokun3-dev/linux-patches PR #36 & #40 (patches 0049, 0050, 0051, 0053, 0056, 0057):
//       * 0049: SSPP ROT90 alone turns 90 deg CLOCKWISE (`dst(x,y) = src(y, H-1-x)`), matching
//               macOS `GaokunLivePresent.inc:266` (`k = x * height + height - 1 - y`) directly!
//               Counter-clockwise adds `FLIP_LR | FLIP_UD`.
//       * 0050: QSEED4 (`version >= 0x3000`, `VIG + 0xa00`) MUST stay enabled even for 1:1
//               unscaled rotated RGB, with bilinear preload `(H=5, V=3)` (`0x03050305`) and
//               post-rotation dimensions `(800 x 2560)` (`(2560 << 16) | 800`), while Pixel
//               Extension (`REQ_PIXELS`) takes pre-rotation dimensions `(2560 x 800)`.
//       * 0051/0053/0056: Pre-rotation height 1600 > rot_maxheight (1088) splits into two
//               solo (`SSPP_MULTIRECT_OPMODE = 0`) 2560x800 VIG pipes across `LM_0` (left
//               portrait half `x in [0..799]`, `VIG0`) and `LM_1` (right half `x in [800..1599]`,
//               `VIG1`), preserving `CTL_0` Layer Mixer stage routing & `SSPP_OUT_XY`.
//   - UniXNU-caihong (`PadDpuUbwc.h`, `PadDpuScanout.inc`) & UniXNU-sheng (`ShengDpu9Backend.cpp`):
//       HBB 15/16 verification & readback rollback, dual-INTF bracketed VBlank retirement,
//       sticky `SSPP_UBWC_ERROR_STATUS` guard, and exact pre-UBWC linear register restore.
#pragma once
#include "GaokunDpuProbe.h"
#include "GaokunDpuPacked.h"
#include "GaokunDsiProbe.h"
#include "../../../gpu/display/GaokunUbwc4Layout.h"

namespace gaokun::dpu_ubwc_rot {

using namespace GaokunDpuProbe;

// MDSS 8.0 & UBWC 4.0 hardware identifiers.
constexpr uint32_t kMdssHwVerDpu80     = 0x80000000U;
constexpr uint32_t kUbwcDecHwVer40     = 0x40000000U;
constexpr uint32_t kQseed4MinHwVer     = 0x00003000U;

// SSPP register offsets relative to VIG base (dpu_hw_sspp.c:21-77).
constexpr uint32_t kSsppSrc1AddrOff    = 0x018U;
constexpr uint32_t kSsppSrc2AddrOff    = 0x01cU; // UBWC meta/flag plane address
constexpr uint32_t kSsppSrc3AddrOff    = 0x020U;
constexpr uint32_t kSsppYStride1Off    = 0x028U; // UBWC meta/flag pitch (low 16 bits)
constexpr uint32_t kSsppPixExtC0LrOff  = 0x100U;
constexpr uint32_t kSsppPixExtC0TbOff  = 0x104U;
constexpr uint32_t kSsppPixExtC0ReqOff = 0x108U;
constexpr uint32_t kSsppPixExtC1LrOff  = 0x110U;
constexpr uint32_t kSsppPixExtC1TbOff  = 0x114U;
constexpr uint32_t kSsppPixExtC1ReqOff = 0x118U;
constexpr uint32_t kSsppPixExtC3LrOff  = 0x120U;
constexpr uint32_t kSsppPixExtC3TbOff  = 0x124U;
constexpr uint32_t kSsppPixExtC3ReqOff = 0x128U;
constexpr uint32_t kSsppMultirectOpOff = 0x170U;

// QSEED3/4 register offsets relative to (VIG base + 0x0a00) (dpu_hw_util.c:17-50).
constexpr uint32_t kQseedBaseOff       = GaokunDsiProbe::kVigQseed3BaseOff; // 0x0a00
constexpr uint32_t kQseedHwVerOff      = 0x000U;
constexpr uint32_t kQseedOpModeOff     = 0x004U;
constexpr uint32_t kQseedPhaseStepYH   = 0x010U;
constexpr uint32_t kQseedPhaseStepYV   = 0x014U;
constexpr uint32_t kQseedPhaseStepUvH  = 0x018U;
constexpr uint32_t kQseedPhaseStepUvV  = 0x01cU;
constexpr uint32_t kQseedPreloadOff    = 0x020U;
constexpr uint32_t kQseedSrcSizeYOff   = 0x040U;
constexpr uint32_t kQseedSrcSizeUvOff  = 0x044U;
constexpr uint32_t kQseedDstSizeOff    = 0x048U;
constexpr uint32_t kQseedPhaseInitYH   = 0x090U;
constexpr uint32_t kQseedPhaseInitYV   = 0x094U;
constexpr uint32_t kQseedPhaseInitUvH  = 0x098U;
constexpr uint32_t kQseedPhaseInitUvV  = 0x09cU;

// Format, unpack, opmode & UBWC control constants (dpu_hw_sspp.c:18,79-89,250-371; mdp_format.c:566-585).
constexpr uint32_t kFetchConfigReset       = 0x00000087U;
constexpr uint32_t kUbwc4RgbStaticCtrl     = 0x40000000U; // BIT(30) for UBWC 4.0 RGB
constexpr uint32_t kUbwcErrClearBit        = 0x80000000U; // BIT(31) clears sticky UBWC error
constexpr uint32_t kUbwcCanonicalUnpack    = 0x03010002U; // {C2_R(2), C0_G(0), C1_B(1), C3_A(3)}
constexpr uint32_t kSsppDangerLutOff       = 0x060U;
constexpr uint32_t kSsppSafeLutOff         = 0x064U;
constexpr uint32_t kSsppQosCtrlOff         = 0x06cU;
constexpr uint32_t kSsppCreqLut0Off        = 0x074U;
constexpr uint32_t kSsppCreqLut1Off        = 0x078U;
constexpr uint32_t kQosDangerMacrotile     = 0x0000ffffU; // Linux dpu_8_0_sc8280xp.h macrotile danger LUT
constexpr uint32_t kQosSafeMacrotile       = 0x0000fe00U; // Linux dpu_8_0_sc8280xp.h macrotile safe LUT
constexpr uint32_t kQosCreq0Macrotile      = 0x44556677U; // Linux sc8180x_qos_macrotile lo
constexpr uint32_t kQosCreq1Macrotile      = 0x00000003U; // Linux sc8180x_qos_macrotile hi
constexpr uint32_t kQosCtrlDangerSafeEn    = 0x00000001U;
constexpr uint32_t kSsppCdpCntlOff         = 0x134U;
constexpr uint32_t kCdpUbwcEnable          = 0x0fU;       // ENABLE | UBWC_META | TILE_AMORTIZE | PRELOAD_64
constexpr uint32_t kSrcFmtXbgr8888UbwcNoRot= 0x800236ffU; // UBWC | TIGHT | 4-comp | 4bpp | 8bpc (no ROT90)
constexpr uint32_t kSrcFmtXbgr8888UbwcRot  = 0x80023effU; // UBWC | TIGHT | 4-comp | ROT90 | 4bpp | 8bpc
constexpr uint32_t kSrcFmtAbgr8888UbwcRot  = 0x80023fffU; // kSrcFmtXbgr8888UbwcRot | SRCC3_EN(BIT(8))

constexpr uint32_t kOpBwcEn                = (1U << 0);
constexpr uint32_t kOpFlipLr               = (1U << 13);
constexpr uint32_t kOpFlipUd               = (1U << 14);
constexpr uint32_t kOpPeOverride           = (1U << 31);
constexpr uint32_t kOpClearMask            = kOpBwcEn | kOpFlipLr | kOpFlipUd | kOpPeOverride;

// QSEED4 1:1 rotated RGB pass-through constants (0050 + dpu_hw_util.c:300-388).
constexpr uint32_t kQseedPhaseStep1To1     = (1U << 21);  // 0x00200000 (PHASE_STEP_SHIFT = 21)
constexpr uint32_t kQseed4RotRgbPreloadH   = 5U;          // 5 pixels (bits[6:0] & bits[22:16])
constexpr uint32_t kQseed4RotRgbPreloadV   = 3U;          // 3 lines  (bits[14:8] & bits[30:24])
constexpr uint32_t kQseed4RotRgbPreloadReg =
    (kQseed4RotRgbPreloadH << 0)  | (kQseed4RotRgbPreloadV << 8) |
    (kQseed4RotRgbPreloadH << 16) | (kQseed4RotRgbPreloadV << 24); // 0x03050305U

// Linux dpu_hw_filter_yuv encodes DPU_SCALE_BIL as 3 in Y/RGB[17:16].
// Value 1 selects the circular filter, which needs a coefficient table.
// QSEED3_OP_MODE: EN(BIT(0)) | NON_DX(BIT(14)) | Y_RGB_BIL(3<<16) | BLEND_CFG(BIT(31))
// [+ ALPHA_EN(BIT(10)) | ALPHA_BIL_V3(1<<29) when alphaEnable is true].
constexpr uint32_t qseed4RotRgbOpMode(bool alphaEnable) {
    return (1U << 0) | (1U << 14) | (3U << 16) | (1U << 31) |
           (alphaEnable ? ((1U << 10) | (1U << 29)) : 0U);
}
static_assert(qseed4RotRgbOpMode(false) == 0x80034001U, "XBGR8888 QSEED4 OP_MODE");
static_assert(qseed4RotRgbOpMode(true)  == 0xa0034401U, "ABGR8888 QSEED4 OP_MODE");
// #90948, VIG0. The value written remains the Linux setting, including BLEND_CFG.
constexpr uint32_t kTrialQseedReadback = 0x00034001U;
static_assert((qseed4RotRgbOpMode(false) ^ kTrialQseedReadback) == (1U << 31));

// Encode MDSS_UBWC_STATIC (0x144) per msm_mdss_6x_setup_ubwc (msm_mdss.c:214-239, mdss.xml:24-33):
//   bits[2:0] = swizzle (6), bit[3] = bank_spread (1), bits[6:4] = hbb - 13,
//   bit[12] = macrotile_mode (1 for 8-channel).
constexpr uint32_t encodeMdssUbwcStatic(const ubwc4::Config &cfg) {
    return (uint32_t(cfg.swizzleLevels) & 0x7U) |
           (cfg.bankSpread ? (1U << 3) : 0U) |
           ((uint32_t(cfg.highestBankBit - 13U) & 0x7U) << 4) |
           (cfg.macrotile8Ch ? (1U << 12) : 0U);
}
static_assert(encodeMdssUbwcStatic(ubwc4::kSc8280xpUefiBootConfig)  == 0x102eU, "UEFI HBB15 = 0x102e");
static_assert(encodeMdssUbwcStatic(ubwc4::kSc8280xpLinuxA690Config) == 0x103eU, "Linux HBB16 = 0x103e");

constexpr uint32_t encodeSsppFetchConfig(uint8_t hbb) {
    return kFetchConfigReset | ((uint32_t(hbb - 13U) & 0x7U) << 18);
}
static_assert(encodeSsppFetchConfig(15U) == 0x00080087U, "HBB15 FETCH_CONFIG");
static_assert(encodeSsppFetchConfig(16U) == 0x000c0087U, "HBB16 FETCH_CONFIG");

enum class Orientation : uint8_t {
    // SSPP ROT90 alone (FLIP_LR=0, FLIP_UD=0): `dst(x_dst, y_dst) = src(y_dst, 1599 - x_dst)`.
    // Matches macOS `GaokunLivePresent.inc:266` (`k = x * 1600 + 1599 - y`).
    // Left portrait half (`VIG0`, x_dst in [0..799]) reads bottom landscape half `y_src in [800..1599]`.
    // Right portrait half (`VIG1`, x_dst in [800..1599]) reads top landscape half `y_src in [0..799]`.
    ClockwiseMac = 0,

    // SSPP ROT90 | FLIP_LR | FLIP_UD (Linux DRM_MODE_ROTATE_90, patch 0049):
    // `dst(x_dst, y_dst) = src(2559 - y_dst, x_dst)`.
    // Left portrait half (`VIG0`) reads `y_src in [0..799]`; right (`VIG1`) reads `y_src in [800..1599]`.
    CounterClockwiseDrm = 1,
};

enum class Error : uint8_t {
    None            = 0,
    InvalidArg      = 1,
    MdssVersion     = 2,
    UbwcDecVersion  = 3,
    QseedVersion    = 4,
    CtlTopology     = 5,
    PipeGeometry    = 6,
    HbbMismatch     = 7,
    MdssReadback    = 8,
    LayoutBounds    = 9,
    NotIdle         = 10,
    LatchTimeout    = 11,
    UbwcDecodeErr   = 12,
    RestoreTimeout  = 13,
    SlotConflict    = 14,
    Readback        = 15,
};

// One 96-byte DUBT row. Bits in wait are accumulated during the failed
// wait, never overwritten by the subsequent RGB565 restore.
struct LatchTrace {
    unsigned wait=0,mask[2]{},firstXor=0;
    unsigned blend=4; // VIG0/1 BLEND_CFG bits, 4 if OP_MODE was never read
};

struct SurfaceDesc {
    uint32_t flagIova;       // 32-bit CB4/CB126 display address of UBWC flag plane (4K-aligned)
    uint32_t pixelIova;      // 32-bit display address of UBWC pixel plane (flagIova + 0x13000)
    uint32_t totalBytes;     // >= 0xfb3000 (16,461,824 B)
    uint16_t width;          // 2560
    uint16_t height;         // 1600
    uint16_t pixelPitch;     // 10240
    uint16_t flagPitch;      // 192
    uint8_t  producerHbb;    // Must match live MDSS_UBWC_STATIC HBB (15 or 16)
    bool     alphaEnable;    // false = XBGR8888 (0x80023eff), true = ABGR8888 (0x80023fff)

    constexpr bool validForPanel(uint32_t panelW = 1600U, uint32_t panelH = 2560U) const {
        const bool isPortrait = (width == panelW && height == panelH);
        const bool isRotated  = (width == panelH && height == panelW && (height % 32U) == 0U && (height / 2U) <= 1088U);
        if (!isPortrait && !isRotated) return false;
        if (!flagIova || (flagIova & 4095U) != 0U || pixelIova <= flagIova) return false;
        const uint32_t pixelOff = pixelIova - flagIova;
        if (uint64_t(flagIova) + totalBytes > (1ULL << 32)) return false;
        const auto expected = ubwc4::computeRgb32Layout(width, height);
        if (!expected.valid || pixelOff != expected.pixelOffset ||
            pixelPitch != expected.pixelPitch || flagPitch != expected.flagPitch ||
            totalBytes < expected.totalBytes4K) {
            return false;
        }
        return ubwc4::ubwcCovers(totalBytes, pixelOff, pixelPitch, flagPitch, width, height);
    }
};

constexpr uint32_t kPhaseRegs[]={kQseedPhaseInitYH,kQseedPhaseInitYV,kQseedPhaseInitUvH,kQseedPhaseInitUvV,
                                 kQseedPhaseStepYH,kQseedPhaseStepYV,kQseedPhaseStepUvH,kQseedPhaseStepUvV};
struct SavedPipeRegs {
    uint32_t phase[8];
    uint32_t srcSize;
    uint32_t srcXy;
    uint32_t outSize;
    uint32_t outXy;
    uint32_t src0Addr;
    uint32_t src1Addr;
    uint32_t src2Addr;
    uint32_t src3Addr;
    uint32_t ystride0;
    uint32_t ystride1;
    uint32_t srcFmt;
    uint32_t unpack;
    uint32_t opMode;
    uint32_t ubwcStatic;
    uint32_t fetchCfg;
    uint32_t multirectOp;
    uint32_t peC0Lr, peC0Tb, peC0Req;
    uint32_t peC1Lr, peC1Tb, peC1Req;
    uint32_t peC3Lr, peC3Tb, peC3Req;
    uint32_t qseedOpMode;
    uint32_t qseedPreload;
    uint32_t qseedSrcY;
    uint32_t qseedSrcUv;
    uint32_t qseedDst;
};

struct SavedMdssUbwc {
    bool     valid;
    bool     modified;
    uint32_t ubwcStatic;
    uint32_t ubwcCtrl2;
    uint32_t ubwcPred;
};

// Same-board 0052/0057: a two-pixel overlap feeds the bilinear filter,
// without contributing to the phase step. Only VIG1 has left overfetch.
// Compact is a single, temporary image within a *retired* RGB565 page.
constexpr auto trialLayout=ubwc4::computeRgb32Layout(2560,768);
constexpr unsigned trialPad=16384;
static_assert(trialLayout.valid && trialLayout.pixelPitch==10240 &&
              trialLayout.flagPitch==192 && 2*trialPad+trialLayout.totalBytes16K<=packed::bytes);
constexpr SurfaceDesc trialSurface(unsigned slot) {
    const auto base=packed::plane(slot)+trialPad;
    return {base,base+trialLayout.pixelOffset,trialLayout.totalBytes4K,2560,768,
            10240,192,15,false};
}
// Exactly the SSPP and scaler registers saved by readPipe(). Neither MDSS,
// IRQ/error status, timing, nor any other pipe is writable from the trial.
// Full-screen 2560x1600 32-bit UBWC 4.0 double-buffer carveout slots (0xc6200000..0xc8168000 < 0xc8600000).
using ubwc4::kGaokunPortraitLayout;
constexpr uint32_t fullUbwcBase(unsigned slot) {
    return GaokunDsiProbe::kCarveoutBase + slot * 0x01000000U;
}
constexpr uint64_t fullUbwcGpuVa(unsigned slot) {
    return 0x90000000ULL + uint64_t(slot) * 0x01000000ULL;
}
constexpr SurfaceDesc fullUbwcSurface(unsigned slot, bool rotateInDpu = false) {
    const uint32_t base = fullUbwcBase(slot);
    const auto &layout = ubwc4::scanoutLayout(rotateInDpu);
    return {
        base,
        base + layout.pixelOffset,
        layout.totalBytes4K,
        uint16_t(layout.width), uint16_t(layout.height),
        uint16_t(layout.pixelPitch), uint16_t(layout.flagPitch),
        16U, false
    };
}
static_assert(fullUbwcBase(1) + ubwc4::kGaokunLandscapeLayout.totalBytes16K <= GaokunDsiProbe::kCarveoutEnd,
              "dual full-screen 32-bit UBWC4 buffers must fit inside 36 MiB carveout");

constexpr bool fullUbwcWriteAllowed(unsigned off, unsigned value, bool rotateInDpu = false) {
    if(off==kCtlBase+kCtlFlushRegOff)return value==3;
    if((off&3) || off<kVigBase || off>=kVigBase+2*kSsppStride)return false;
    const unsigned r=(off-kVigBase)%kSsppStride;
    if(r==GaokunDsiProbe::kSsppUbwcErrOff)return value==kUbwcErrClearBit;
    if(r==kSsppCdpCntlOff || r==kSsppDangerLutOff || r==kSsppSafeLutOff ||
       r==kSsppQosCtrlOff || r==kSsppCreqLut0Off || r==kSsppCreqLut1Off)return true;
    if(r==kSsppSrc0AddrOff)return value==packed::boot || value==packed::plane(0) || value==packed::plane(1) ||
        value==fullUbwcSurface(0,rotateInDpu).pixelIova || value==fullUbwcSurface(1,rotateInDpu).pixelIova;
    if(r==kSsppSrcSizeOff || r==kSsppSrcXyOff || r==kSsppOutSizeOff || r==kSsppOutXyOff ||
       r==kSsppSrc2AddrOff || r==kSsppYStride0Off || r==kSsppYStride1Off ||
       r==kSsppSrcFmtOff || r==kSsppUnpackOff || r==kSsppOpModeOff ||
       r==GaokunDsiProbe::kSsppUbwcStaticOff || r==GaokunDsiProbe::kSsppFetchCfgOff ||
       r==kSsppMultirectOpOff || (r>=kSsppPixExtC0LrOff && r<=kSsppPixExtC0ReqOff) ||
       (r>=kSsppPixExtC1LrOff && r<=kSsppPixExtC1ReqOff) ||
       (r>=kSsppPixExtC3LrOff && r<=kSsppPixExtC3ReqOff))return true;
    const unsigned q=r-kQseedBaseOff;
    for(unsigned o:kPhaseRegs)if(q==o)return true;
    return q==kQseedOpModeOff || q==kQseedPreloadOff ||
           q==kQseedSrcSizeYOff || q==kQseedSrcSizeUvOff || q==kQseedDstSizeOff;
}

constexpr bool trialWriteAllowed(unsigned off,unsigned value) {
    if(off==kCtlBase+kCtlFlushRegOff)return value==3;
    if((off&3) || off<kVigBase || off>=kVigBase+2*kSsppStride)return false;
    const unsigned r=(off-kVigBase)%kSsppStride;
    if(r==kSsppSrc0AddrOff)return value==packed::plane(0) || value==packed::plane(1) ||
        value==trialSurface(0).pixelIova || value==trialSurface(1).pixelIova;
    if(r==kSsppSrcSizeOff || r==kSsppSrcXyOff || r==kSsppOutSizeOff || r==kSsppOutXyOff ||
       r==kSsppSrc2AddrOff || r==kSsppYStride0Off || r==kSsppYStride1Off ||
       r==kSsppSrcFmtOff || r==kSsppUnpackOff || r==kSsppOpModeOff ||
       r==GaokunDsiProbe::kSsppUbwcStaticOff || r==GaokunDsiProbe::kSsppFetchCfgOff ||
       r==kSsppMultirectOpOff || (r>=kSsppPixExtC0LrOff && r<=kSsppPixExtC0ReqOff) ||
       (r>=kSsppPixExtC1LrOff && r<=kSsppPixExtC1ReqOff) ||
       (r>=kSsppPixExtC3LrOff && r<=kSsppPixExtC3ReqOff))return true;
    const unsigned q=r-kQseedBaseOff;
    for(unsigned o:kPhaseRegs)if(q==o)return true;
    return q==kQseedOpModeOff || q==kQseedPreloadOff ||
           q==kQseedSrcSizeYOff || q==kQseedSrcSizeUvOff || q==kQseedDstSizeOff;
}
template <class MdssIo, class DpuIo, bool Compact=false>
class Scanout {
    static constexpr uint32_t kFlushReg   = kCtlBase + kCtlFlushRegOff;
    static constexpr uint32_t kVigFlush   = 3U; // VIG0 (bit 0) | VIG1 (bit 1)
    static constexpr uint32_t kPanelHalfW = 800U;
    static constexpr uint32_t kPanelH     = 2560U;
    static constexpr uint32_t kOutHalfSz  = (kPanelH << 16) | kPanelHalfW; // 0x0a000320
    static constexpr unsigned half=Compact ? trialLayout.height/2 : kPanelHalfW;
    static constexpr unsigned seam=Compact ? 2 : 0;
    static constexpr uint32_t kSrcHalfSz  = ((half+seam) << 16) | kPanelH;
    static constexpr uint32_t kScalerSrc  = (kPanelH << 16) | (half+seam);
    static constexpr uint32_t stepX=uint32_t(uint64_t(half)*kQseedPhaseStep1To1/kPanelHalfW);
    static constexpr uint32_t preload(unsigned pipe) {
        return kQseed4RotRgbPreloadReg+(pipe ? seam*0x10001U : 0U);
    }

    MdssIo &mdss;
    DpuIo  &dpu;
    SavedPipeRegs savedPipes[2]{};
    uint32_t      savedCdp[2]{};
    uint32_t      savedQos[2][5]{};
    SavedMdssUbwc savedMdss{};
    SurfaceDesc   slots[2]{};
    Orientation   orient = Orientation::ClockwiseMac;
    uint8_t       activeHbb = 0U;
    unsigned      slotCount = 0U;
    unsigned      front = 2U;  // 0 or 1 = UBWC slot, 2 = saved linear scanout
    unsigned      queued = 2U;
    uint32_t      armFrame = 0U;
    bool          owned = false;
    bool          blocked = false;
    bool          haveSnapshot = false;
    bool          trialQseedRev = false;

    void setError(Error e) {
        if (__atomic_load_n(&errorCode, __ATOMIC_RELAXED) == 0U) {
            __atomic_store_n(&errorCode, static_cast<uint8_t>(e), __ATOMIC_RELEASE);
        }
    }
    static void bump(unsigned &v) { __atomic_add_fetch(&v, 1U, __ATOMIC_RELAXED); }

    bool sampleDual(Scan &s) const {
        return readScan(dpu, s) && s.activeMask == 3U && s.master == s.secondary;
    }

    bool waitIdle(Scan &s) const {
        for (unsigned t = 0U; t < 6U; ++t) {
            if (sampleDual(s) && (s.flush & kVigFlush) == 0U) return true;
        }
        return false;
    }

    bool checkCtlTopology() const {
        return dpu.read(kCtlBase + kCtlFetchPipeOff) == 0x30000U &&
               dpu.read(kCtlBase + kCtlIntfActiveOff) == 0x6U &&
               dpu.read(kCtlBase + kCtlDscActiveOff) == 0x3U;
    }

    // Verify existing linear Dual-VIG split (accepts either 32-bit boot GOP or 16-bit RGB565).
    bool checkLinearGeometry() const {
        if (!checkCtlTopology()) return false;
        for (unsigned i = 0U; i < 2U; ++i) {
            const uint32_t b = kVigBase + i * kSsppStride;
            const uint32_t fmt = dpu.read(b + kSsppSrcFmtOff);
            const uint32_t op  = dpu.read(b + kSsppOpModeOff);
            const bool isLinearRgb = (fmt == 0x237ffU || fmt == packed::format) && ((op & kOpBwcEn) == 0U);
            if (!isLinearRgb ||
                dpu.read(b + kSsppSrcXyOff) != i * kPanelHalfW ||
                dpu.read(b + kSsppSrcSizeOff) != kOutHalfSz ||
                dpu.read(b + kSsppOutSizeOff) != kOutHalfSz) {
                return false;
            }
        }
        return true;
    }

    uint32_t pipeSrcXy(unsigned pipeIdx) const {
        if constexpr(Compact) return pipeIdx ? 0 : ((half-seam)<<16);
        // Pipe 0 (VIG0 -> LM_0, left portrait half x in [0..799]):
        //   ClockwiseMac:        reads y_src = 800..1599 -> SRC_XY = (0, 800)
        //   CounterClockwiseDrm: reads y_src = 0..799    -> SRC_XY = (0, 0)
        const uint32_t srcY = (orient == Orientation::ClockwiseMac)
            ? ((pipeIdx == 0U) ? kPanelHalfW : 0U)
            : ((pipeIdx == 0U) ? 0U : kPanelHalfW);
        return (srcY << 16);
    }

    uint32_t pipeUbwcOpMode(unsigned pipeIdx) const {
        const uint32_t preserved = savedPipes[pipeIdx].opMode & ~kOpClearMask;
        const uint32_t flipBits = (orient == Orientation::CounterClockwiseDrm)
            ? (kOpFlipLr | kOpFlipUd)
            : 0U;
        return preserved | kOpPeOverride | kOpBwcEn | flipBits;
    }

    // Use the same comparisons as the original latch gate. Record all mismatches
    // in the same pass so a masked field on VIG0 cannot hide a VIG1 failure.
    bool matchesUbwcSlot(unsigned slot, LatchTrace *trace=nullptr) const {
        if (slot >= slotCount) return false;
        LatchTrace local{};
        auto &t=trace ? *trace : local;
        if(!checkCtlTopology()) {
            t.mask[0]=t.mask[1]=1U<<24;
            return false;
        }
        const SurfaceDesc &S = slots[slot];
        const bool portraitNoRot = (!Compact && S.width == 1600U && S.height == 2560U);
        const uint32_t wantFmt   = portraitNoRot ? kSrcFmtXbgr8888UbwcNoRot
                                                 : (S.alphaEnable ? kSrcFmtAbgr8888UbwcRot : kSrcFmtXbgr8888UbwcRot);
        const uint32_t wantFetch = encodeSsppFetchConfig(S.producerHbb);
        uint32_t wantQseed = qseed4RotRgbOpMode(S.alphaEnable);
        t.blend=0;

        for (unsigned i = 0U; i < 2U; ++i) {
            const uint32_t b = kVigBase + i * kSsppStride;
            const uint32_t q = b + kQseedBaseOff;
            auto compare=[&](unsigned bit,uint32_t actual,uint32_t wanted) {
                if(actual==wanted)return;
                // Never export an address, including a reversible address XOR.
                if(!(t.mask[0]|t.mask[1]) && bit!=4 && bit!=5)t.firstXor=actual^wanted;
                t.mask[i]|=1U<<bit;
            };
            compare(0, dpu.read(b + kSsppSrcSizeOff), portraitNoRot ? kOutHalfSz : kSrcHalfSz);
            compare(1, dpu.read(b + kSsppSrcXyOff), portraitNoRot ? (i * kPanelHalfW) : pipeSrcXy(i));
            compare(2, dpu.read(b + kSsppOutSizeOff), kOutHalfSz);
            compare(3, dpu.read(b + kSsppOutXyOff), savedPipes[i].outXy);
            compare(4, dpu.read(b + kSsppSrc0AddrOff), S.pixelIova);
            compare(5, dpu.read(b + kSsppSrc2AddrOff), S.flagIova);
            compare(6, (dpu.read(b + kSsppYStride0Off) & 0xffffU), S.pixelPitch);
            compare(7, (dpu.read(b + kSsppYStride1Off) & 0xffffU), S.flagPitch);
            compare(8, dpu.read(b + kSsppSrcFmtOff), wantFmt);
            compare(9, dpu.read(b + kSsppUnpackOff), kUbwcCanonicalUnpack);
            const uint32_t wantOp = portraitNoRot ? ((savedPipes[i].opMode & ~kOpClearMask) | kOpBwcEn) : pipeUbwcOpMode(i);
            compare(10, dpu.read(b + kSsppOpModeOff), wantOp);
            compare(11, dpu.read(b + GaokunDsiProbe::kSsppUbwcStaticOff), kUbwc4RgbStaticCtrl);
            compare(12, dpu.read(b + GaokunDsiProbe::kSsppFetchCfgOff), wantFetch);
            compare(13, dpu.read(b + kSsppMultirectOpOff), 0U);
            if (!portraitNoRot) {
                compare(14, dpu.read(b + kSsppPixExtC0ReqOff), kSrcHalfSz);
                const uint32_t op = dpu.read(q + kQseedOpModeOff);
                // Only the first VIG0 sample may select the 0x3000 readback
                // variant. Both pipes must then agree across subsequent scans.
                if(i==0 && trialQseedRev && (activeHbb==15 || activeHbb==16) &&
                   !S.alphaEnable && (owned ? blend[0]==0 : op==kTrialQseedReadback))
                    wantQseed=kTrialQseedReadback;
                t.blend|=(op>>31)<<i;
                compare(15, op, wantQseed);
                compare(16, dpu.read(q + kQseedPreloadOff), preload(i));
                compare(17, dpu.read(q + kQseedSrcSizeYOff), kScalerSrc);
                compare(18, dpu.read(q + kQseedSrcSizeUvOff), kScalerSrc);
                compare(19, dpu.read(q + kQseedPhaseStepYH), stepX);
                compare(20, dpu.read(q + kQseedPhaseStepUvH), stepX);
                compare(21, dpu.read(q + kQseedPhaseStepYV), kQseedPhaseStep1To1);
                compare(22, dpu.read(q + kQseedPhaseStepUvV), kQseedPhaseStep1To1);
                compare(23, dpu.read(q + kQseedDstSizeOff), kOutHalfSz);
            }
        }
        return !(t.mask[0]|t.mask[1]);
    }

    bool matchesSavedLinear() const {
        if (!haveSnapshot || !checkCtlTopology()) return false;
        for (unsigned i=0;i<2;++i) {
            SavedPipeRegs current{};
            readPipe(i,current);
            static_assert(sizeof(SavedPipeRegs)==38*sizeof(uint32_t));
            if (__builtin_memcmp(&current,&savedPipes[i],sizeof(current))!=0) return false;
        }
        return true;
    }

    bool checkNoUbwcErrors() {
        const uint32_t e0 = dpu.read(kVigBase + GaokunDsiProbe::kSsppUbwcErrOff);
        const uint32_t e1 = dpu.read(kVigBase + kSsppStride + GaokunDsiProbe::kSsppUbwcErrOff);
        lastVig0Err = e0;
        lastVig1Err = e1;
        if (e0 != 0U || e1 != 0U) {
            bump(ubwcErrors);
            return false;
        }
        return true;
    }

    void readPipe(unsigned i,SavedPipeRegs &P) const {
        const uint32_t b = kVigBase + i * kSsppStride;
        const uint32_t q = b + kQseedBaseOff;
        P.srcSize     = dpu.read(b + kSsppSrcSizeOff);
        P.srcXy       = dpu.read(b + kSsppSrcXyOff);
        P.outSize     = dpu.read(b + kSsppOutSizeOff);
        P.outXy       = dpu.read(b + kSsppOutXyOff);
        P.src0Addr    = dpu.read(b + kSsppSrc0AddrOff);
        P.src1Addr    = dpu.read(b + kSsppSrc1AddrOff);
        P.src2Addr    = dpu.read(b + kSsppSrc2AddrOff);
        P.src3Addr    = dpu.read(b + kSsppSrc3AddrOff);
        P.ystride0    = dpu.read(b + kSsppYStride0Off);
        P.ystride1    = dpu.read(b + kSsppYStride1Off);
        P.srcFmt      = dpu.read(b + kSsppSrcFmtOff);
        P.unpack      = dpu.read(b + kSsppUnpackOff);
        P.opMode      = dpu.read(b + kSsppOpModeOff);
        P.ubwcStatic  = dpu.read(b + GaokunDsiProbe::kSsppUbwcStaticOff);
        P.fetchCfg    = dpu.read(b + GaokunDsiProbe::kSsppFetchCfgOff);
        P.multirectOp = dpu.read(b + kSsppMultirectOpOff);
        P.peC0Lr      = dpu.read(b + kSsppPixExtC0LrOff);
        P.peC0Tb      = dpu.read(b + kSsppPixExtC0TbOff);
        P.peC0Req     = dpu.read(b + kSsppPixExtC0ReqOff);
        P.peC1Lr      = dpu.read(b + kSsppPixExtC1LrOff);
        P.peC1Tb      = dpu.read(b + kSsppPixExtC1TbOff);
        P.peC1Req     = dpu.read(b + kSsppPixExtC1ReqOff);
        P.peC3Lr      = dpu.read(b + kSsppPixExtC3LrOff);
        P.peC3Tb      = dpu.read(b + kSsppPixExtC3TbOff);
        P.peC3Req     = dpu.read(b + kSsppPixExtC3ReqOff);
        for(unsigned k=0;k<8;++k) P.phase[k]=dpu.read(q+kPhaseRegs[k]);
        P.qseedOpMode  = dpu.read(q + kQseedOpModeOff);
        P.qseedPreload = dpu.read(q + kQseedPreloadOff);
        P.qseedSrcY    = dpu.read(q + kQseedSrcSizeYOff);
        P.qseedSrcUv   = dpu.read(q + kQseedSrcSizeUvOff);
        P.qseedDst     = dpu.read(q + kQseedDstSizeOff);
    }
    void snapshotPipes() {
        for (unsigned i=0;i<2;++i) {
            readPipe(i,savedPipes[i]);
            const uint32_t b = kVigBase + i * kSsppStride;
            savedCdp[i] = dpu.read(b + kSsppCdpCntlOff);
            savedQos[i][0] = dpu.read(b + kSsppDangerLutOff);
            savedQos[i][1] = dpu.read(b + kSsppSafeLutOff);
            savedQos[i][2] = dpu.read(b + kSsppCreqLut0Off);
            savedQos[i][3] = dpu.read(b + kSsppCreqLut1Off);
            savedQos[i][4] = dpu.read(b + kSsppQosCtrlOff);
        }
        haveSnapshot = true;
    }

    void writeFullUbwcPipes(const SurfaceDesc &S) {
        const bool portraitNoRot = (!Compact && S.width == 1600U && S.height == 2560U);
        const uint32_t fmt   = portraitNoRot ? kSrcFmtXbgr8888UbwcNoRot
                                             : (S.alphaEnable ? kSrcFmtAbgr8888UbwcRot : kSrcFmtXbgr8888UbwcRot);
        const uint32_t fetch = encodeSsppFetchConfig(S.producerHbb);
        const uint32_t qop   = qseed4RotRgbOpMode(S.alphaEnable);

        for (unsigned i = 0U; i < 2U; ++i) {
            const uint32_t b = kVigBase + i * kSsppStride;
            const uint32_t q = b + kQseedBaseOff;

            dpu.write(b + kSsppMultirectOpOff, 0U);
            dpu.write(b + kSsppSrcSizeOff, portraitNoRot ? kOutHalfSz : kSrcHalfSz);
            dpu.write(b + kSsppSrcXyOff,   portraitNoRot ? (i * kPanelHalfW) : pipeSrcXy(i));
            dpu.write(b + kSsppOutSizeOff, kOutHalfSz);

            // UBWC 4.0 plane addresses & strides (meta @ SRC2_ADDR, pixels @ SRC0_ADDR).
            dpu.write(b + kSsppSrc0AddrOff, S.pixelIova);
            if constexpr(!Compact) dpu.write(b + kSsppSrc1AddrOff, 0U);
            dpu.write(b + kSsppSrc2AddrOff, S.flagIova);
            if constexpr(!Compact) dpu.write(b + kSsppSrc3AddrOff, 0U);
            dpu.write(b + kSsppYStride0Off, S.pixelPitch);
            dpu.write(b + kSsppYStride1Off, S.flagPitch);

            dpu.write(b + GaokunDsiProbe::kSsppFetchCfgOff,   fetch);
            dpu.write(b + GaokunDsiProbe::kSsppUbwcStaticOff, kUbwc4RgbStaticCtrl);
            dpu.write(b + kSsppSrcFmtOff,                     fmt);
            dpu.write(b + kSsppUnpackOff,                     kUbwcCanonicalUnpack);
            if constexpr (!Compact) {
                dpu.write(b + kSsppDangerLutOff, kQosDangerMacrotile);
                dpu.write(b + kSsppSafeLutOff,   kQosSafeMacrotile);
                dpu.write(b + kSsppCreqLut0Off,  kQosCreq0Macrotile);
                dpu.write(b + kSsppCreqLut1Off,  kQosCreq1Macrotile);
                dpu.write(b + kSsppQosCtrlOff,   kQosCtrlDangerSafeEn);
                dpu.write(b + kSsppCdpCntlOff,   kCdpUbwcEnable);
            }
            if (portraitNoRot) {
                dpu.write(b + kSsppOpModeOff, (savedPipes[i].opMode & ~kOpClearMask) | kOpBwcEn);
                dpu.write(b + GaokunDsiProbe::kSsppUbwcErrOff, kUbwcErrClearBit);
                continue;
            }
            // Inline rotation uses pre-rotation PIX_EXT and post-rotation QSEED4.
            dpu.write(b + kSsppPixExtC0LrOff,  0U);
            dpu.write(b + kSsppPixExtC0TbOff,  0U);
            dpu.write(b + kSsppPixExtC0ReqOff, kSrcHalfSz);
            dpu.write(b + kSsppPixExtC1LrOff,  0U);
            dpu.write(b + kSsppPixExtC1TbOff,  0U);
            dpu.write(b + kSsppPixExtC1ReqOff, kSrcHalfSz);
            dpu.write(b + kSsppPixExtC3LrOff,  0U);
            dpu.write(b + kSsppPixExtC3TbOff,  0U);
            dpu.write(b + kSsppPixExtC3ReqOff, kSrcHalfSz);
            dpu.write(b + kSsppOpModeOff, pipeUbwcOpMode(i));
            if constexpr(!Compact) dpu.write(b + GaokunDsiProbe::kSsppUbwcErrOff,kUbwcErrClearBit);
            dpu.write(q + kQseedPhaseInitYH,  0U);
            dpu.write(q + kQseedPhaseInitYV,  0U);
            dpu.write(q + kQseedPhaseInitUvH, 0U);
            dpu.write(q + kQseedPhaseInitUvV, 0U);
            dpu.write(q + kQseedPhaseStepYH,  stepX);
            dpu.write(q + kQseedPhaseStepYV,  kQseedPhaseStep1To1);
            dpu.write(q + kQseedPhaseStepUvH, stepX);
            dpu.write(q + kQseedPhaseStepUvV, kQseedPhaseStep1To1);
            dpu.write(q + kQseedPreloadOff,   preload(i));
            dpu.write(q + kQseedSrcSizeYOff,  kScalerSrc);
            dpu.write(q + kQseedSrcSizeUvOff, kScalerSrc);
            dpu.write(q + kQseedDstSizeOff,   kOutHalfSz);
            dpu.write(q + kQseedOpModeOff,    qop);
        }
    }

    void writeFastFlipAddresses(const SurfaceDesc &S) {
        for (unsigned i = 0U; i < 2U; ++i) {
            const uint32_t b = kVigBase + i * kSsppStride;
            dpu.write(b + kSsppSrc0AddrOff, S.pixelIova);
            dpu.write(b + kSsppSrc2AddrOff, S.flagIova);
        }
    }

    void writeSavedLinearPipes() {
        for (unsigned i = 0U; i < 2U; ++i) {
            const uint32_t b = kVigBase + i * kSsppStride;
            const uint32_t q = b + kQseedBaseOff;
            const SavedPipeRegs &P = savedPipes[i];
            dpu.write(b + kSsppMultirectOpOff,                P.multirectOp);
            dpu.write(b + kSsppSrcSizeOff,                    P.srcSize);
            dpu.write(b + kSsppSrcXyOff,                      P.srcXy);
            dpu.write(b + kSsppOutSizeOff,                    P.outSize);
            dpu.write(b + kSsppOutXyOff,                      P.outXy);
            dpu.write(b + kSsppSrc0AddrOff,                   P.src0Addr);
            if constexpr(!Compact) dpu.write(b + kSsppSrc1AddrOff,P.src1Addr);
            dpu.write(b + kSsppSrc2AddrOff,                   P.src2Addr);
            if constexpr(!Compact) dpu.write(b + kSsppSrc3AddrOff,P.src3Addr);
            dpu.write(b + kSsppYStride0Off,                   P.ystride0);
            dpu.write(b + kSsppYStride1Off,                   P.ystride1);
            dpu.write(b + kSsppPixExtC0LrOff,                 P.peC0Lr);
            dpu.write(b + kSsppPixExtC0TbOff,                 P.peC0Tb);
            dpu.write(b + kSsppPixExtC0ReqOff,                P.peC0Req);
            dpu.write(b + kSsppPixExtC1LrOff,                 P.peC1Lr);
            dpu.write(b + kSsppPixExtC1TbOff,                 P.peC1Tb);
            dpu.write(b + kSsppPixExtC1ReqOff,                P.peC1Req);
            dpu.write(b + kSsppPixExtC3LrOff,                 P.peC3Lr);
            dpu.write(b + kSsppPixExtC3TbOff,                 P.peC3Tb);
            dpu.write(b + kSsppPixExtC3ReqOff,                P.peC3Req);
            dpu.write(b + GaokunDsiProbe::kSsppUbwcStaticOff, P.ubwcStatic);
            dpu.write(b + GaokunDsiProbe::kSsppFetchCfgOff,   P.fetchCfg);
            dpu.write(b + kSsppSrcFmtOff,                     P.srcFmt);
            dpu.write(b + kSsppUnpackOff,                     P.unpack);
            dpu.write(b + kSsppOpModeOff,                     P.opMode);
            if constexpr(!Compact) {
                dpu.write(b + kSsppDangerLutOff, savedQos[i][0]);
                dpu.write(b + kSsppSafeLutOff,   savedQos[i][1]);
                dpu.write(b + kSsppCreqLut0Off,  savedQos[i][2]);
                dpu.write(b + kSsppCreqLut1Off,  savedQos[i][3]);
                dpu.write(b + kSsppQosCtrlOff,   savedQos[i][4]);
                dpu.write(b + kSsppCdpCntlOff,   savedCdp[i]);
                dpu.write(b + GaokunDsiProbe::kSsppUbwcErrOff,kUbwcErrClearBit);
            }
            for(unsigned k=0;k<8;++k) dpu.write(q+kPhaseRegs[k],P.phase[k]);
            dpu.write(q + kQseedPreloadOff,                   P.qseedPreload);
            dpu.write(q + kQseedSrcSizeYOff,                  P.qseedSrcY);
            dpu.write(q + kQseedSrcSizeUvOff,                 P.qseedSrcUv);
            dpu.write(q + kQseedDstSizeOff,                   P.qseedDst);
            dpu.write(q + kQseedOpModeOff,                    P.qseedOpMode);
        }
    }

    bool waitVblankLatch(unsigned target) {
        bool armed = false;
        uint32_t serial = 0U;
        LatchTrace trace{};
        const auto start = dpu.us();
        for (unsigned t = 0U; t < 80U && dpu.us() - start < 50000ULL; ++t) {
            Scan s{};
            const bool stable=readScan(dpu,s);
            const bool dual=stable && s.activeMask==3U;
            const bool synced=dual && s.master==s.secondary;
            if constexpr(Compact) {
                if(stable)trace.wait|=1U|((s.flush&kVigFlush)<<3);
                if(dual)trace.wait|=2U;
                if(synced)trace.wait|=4U;
                if(armed && synced && s.master!=serial)
                    trace.wait|=uint32_t(s.master-serial)<=4U ? 32U : 128U;
            }
            if (synced) {
                if (!armed) {
                    serial = s.master;
                    armed = true;
                } else if ((s.flush & kVigFlush) == 0U &&
                           s.master != serial && uint32_t(s.master - serial) <= 4U) {
                    if (target == 2U) {
                        if(!matchesSavedLinear())return false;
                    } else {
                        trace.wait|=64U;
                        const bool ok=matchesUbwcSlot(target,&trace);
                        blend[owned ? 1 : 0]=trace.blend;
                        // #90245 used the preflight error counters on a mismatch.
                        // Sample sticky status before the restore, without W1C.
                        const bool clean=checkNoUbwcErrors();
                        if(!ok || !clean) {
                            failedLatch=trace;
                            setError(clean ? Error::Readback : Error::UbwcDecodeErr);
                            return false;
                        }
                    }
                    __atomic_store_n(&leftFrame,  s.master,    __ATOMIC_RELEASE);
                    __atomic_store_n(&rightFrame, s.secondary, __ATOMIC_RELEASE);
                    front = target;
                    blocked = false;
                    return true;
                }
            }
            dpu.pause();
        }
        if constexpr(Compact) {
            if(target!=2U) {
                failedLatch=trace;
                if(!checkNoUbwcErrors())setError(Error::UbwcDecodeErr);
            }
        }
        return false;
    }

    bool settle() {
        if (queued == 2U) return !blocked;
        Scan s{};
        if (!sampleDual(s) || (s.flush & kVigFlush) != 0U ||
            s.master == armFrame || uint32_t(s.master - armFrame) >= 0x80000000U ||
            !matchesUbwcSlot(queued)) {
            return false;
        }
        if (!checkNoUbwcErrors()) {
            setError(Error::UbwcDecodeErr);
            return false;
        }
        __atomic_store_n(&leftFrame,  s.master,    __ATOMIC_RELEASE);
        __atomic_store_n(&rightFrame, s.secondary, __ATOMIC_RELEASE);
        front = queued;
        queued = 2U;
        blocked = false;
        intervals.observe(armFrame, s.master);
        bump(flips);
        return true;
    }

public:
    uint8_t  errorCode   = 0U;
    unsigned flips       = 0U;
    unsigned posts       = 0U;
    unsigned entries     = 0U;
    unsigned restores    = 0U;
    unsigned ubwcErrors  = 0U;
    uint32_t leftFrame   = 0U;
    uint32_t rightFrame  = 0U;
    uint32_t lastVig0Err = 0U;
    uint32_t lastVig1Err = 0U;
    LatchTrace failedLatch{};
    unsigned blend[2]{4,4}; // latch, then one further scan
    uint32_t bootMdss144 = 0U;
    uint32_t liveMdss144 = 0U;

    Scanout(MdssIo &mdssBus, DpuIo &dpuBus) : mdss(mdssBus), dpu(dpuBus) {}

    Error lastError() const { return static_cast<Error>(__atomic_load_n(&errorCode, __ATOMIC_ACQUIRE)); }
    void clearError() { __atomic_store_n(&errorCode, 0U, __ATOMIC_RELEASE); }
    bool active() const { return owned; }
    bool held() const { return blocked; }
    // Inspect only while the caller owns the presenter gate. Never drain here.
    bool linearForPulse() const {
        return !owned && !blocked && front==2U && queued==2U && lastError()==Error::None;
    }
    bool idleForProbe() const {
        return owned && !blocked && front < slotCount && queued == 2U && lastError() == Error::None;
    }
    unsigned activeSlot() const { return front; }
    uint8_t mdssHbb() const { return activeHbb; }

    // Inspect MDSS 8.0 + UBWC 4.0 + QSEED4 v3.0 capabilities and optionally align MDSS_UBWC_STATIC
    // to targetHbb (e.g. 16 to match A690) with readback verification & instant rollback on mismatch.
    // May ONLY modify MDSS_UBWC_STATIC while linear scanout (BWC_EN == 0) owns CTL_0.
    template<bool writable=true>
    bool preflight(uint8_t targetHbb, bool allowMdssHbbReprogram) {
        if (lastError()!=Error::None) return false;
        if (owned || blocked) { setError(Error::NotIdle); return false; }
        if (targetHbb < 14U || targetHbb > 16U) { setError(Error::InvalidArg); return false; }
        if (mdss.read(kMdssHwVersion) != kMdssHwVerDpu80) {
            setError(Error::MdssVersion);
            return false;
        }
        const uint32_t decVer = mdss.read(GaokunDsiProbe::kMdssUbwcDecVerOff);
        if (decVer != kUbwcDecHwVer40) {
            setError(Error::UbwcDecVersion);
            return false;
        }
        const uint32_t q0 = dpu.read(kVigBase + kQseedBaseOff + kQseedHwVerOff);
        const uint32_t q1 = dpu.read(kVigBase + kSsppStride + kQseedBaseOff + kQseedHwVerOff);
        trialQseedRev=(q0==0x3000U && q1==0x3000U);
        if (q0 == UINT32_MAX || q1 == UINT32_MAX || q0 < kQseed4MinHwVer || q1 < kQseed4MinHwVer) {
            setError(Error::QseedVersion);
            return false;
        }
        if (!checkNoUbwcErrors()) { setError(Error::UbwcDecodeErr); return false; }
        if (!checkCtlTopology()) { setError(Error::CtlTopology); return false; }
        if (!checkLinearGeometry()) { setError(Error::PipeGeometry); return false; }

        const uint32_t cur144  = mdss.read(GaokunDsiProbe::kMdssUbwcStaticOff);
        const uint32_t cur150  = mdss.read(GaokunDsiProbe::kMdssUbwcCtrl2Off);
        const uint32_t cur154  = mdss.read(GaokunDsiProbe::kMdssUbwcPredOff);
        if (cur144 == UINT32_MAX || cur150 == UINT32_MAX || cur154 == UINT32_MAX) {
            setError(Error::MdssReadback);
            return false;
        }
        if (!savedMdss.valid) {
            savedMdss = {true, false, cur144, cur150, cur154};
            bootMdss144 = cur144;
        }
        liveMdss144 = cur144;

        const ubwc4::Config wantCfg{targetHbb, ubwc4::kUbwc4DefaultSwizzle, true, true};
        const uint32_t want144 = encodeMdssUbwcStatic(wantCfg);
        const uint32_t want150 = 2U; // UBWC 4.0 version tag
        const uint32_t want154 = 1U; // Prediction mode 1 for UBWC >= 4.0

        if (cur144 == want144 && cur150 == want150 && cur154 == want154) {
            activeHbb = targetHbb;
            return true;
        }
        if (!allowMdssHbbReprogram) {
            setError(Error::HbbMismatch);
            return false;
        }

        // A ReadBus instantiation has no register write or barrier methods.
        if constexpr (!writable || Compact) {
            setError(Error::HbbMismatch);
            return false;
        } else {
            // Reprogram global MDSS UBWC 4.0 registers while linear scanout owns CTL_0 (PadDpuScanout.inc:1280).
            mdss.write(GaokunDsiProbe::kMdssUbwcStaticOff, want144);
            mdss.write(GaokunDsiProbe::kMdssUbwcCtrl2Off,  want150);
            mdss.write(GaokunDsiProbe::kMdssUbwcPredOff,   want154);
            dpu.barrier();
            const uint32_t rb144 = mdss.read(GaokunDsiProbe::kMdssUbwcStaticOff);
            const uint32_t rb150 = mdss.read(GaokunDsiProbe::kMdssUbwcCtrl2Off);
            const uint32_t rb154 = mdss.read(GaokunDsiProbe::kMdssUbwcPredOff);
            if (rb144 != want144 || rb150 != want150 || rb154 != want154) {
                mdss.write(GaokunDsiProbe::kMdssUbwcStaticOff, savedMdss.ubwcStatic);
                mdss.write(GaokunDsiProbe::kMdssUbwcCtrl2Off,  savedMdss.ubwcCtrl2);
                mdss.write(GaokunDsiProbe::kMdssUbwcPredOff,   savedMdss.ubwcPred);
                dpu.barrier();
                setError(Error::MdssReadback);
                return false;
            }
            savedMdss.modified = true;
            liveMdss144 = rb144;
            activeHbb = targetHbb;
            return true;
        }
    }

    // Enter Dual-VIG UBWC4 inline 90-degree rotation on slot 0 (with 1 or 2 pre-validated slots).
    // Automatically rolls back to the exact saved linear pipes if VBlank latch or UBWC error fails.
    bool enter(const SurfaceDesc *surfaces, unsigned count,
               Orientation dir = Orientation::ClockwiseMac) {
        if (lastError() != Error::None || owned || blocked || !surfaces || count == 0U || count > 2U) {
            setError(Error::InvalidArg);
            return false;
        }
        if (!activeHbb) { setError(Error::HbbMismatch); return false; }

        for (unsigned i = 0U; i < count; ++i) {
            if (!surfaces[i].validForPanel(Compact ? trialLayout.height : 1600U)) {
                setError(Error::LayoutBounds);
                return false;
            }
            if (surfaces[i].producerHbb != activeHbb) {
                setError(Error::HbbMismatch);
                return false;
            }
        }
        if (count == 2U) {
            const uint64_t a0 = surfaces[0].flagIova, a1 = a0 + surfaces[0].totalBytes;
            const uint64_t b0 = surfaces[1].flagIova, b1 = b0 + surfaces[1].totalBytes;
            if (a0 < b1 && b0 < a1) {
                setError(Error::SlotConflict);
                return false;
            }
            // Fast flips change only addresses. Geometry must match.
            if (surfaces[0].alphaEnable != surfaces[1].alphaEnable ||
                surfaces[0].width != surfaces[1].width || surfaces[0].height != surfaces[1].height) {
                setError(Error::InvalidArg);
                return false;
            }
        }

        Scan s{};
        if (!waitIdle(s) || !checkLinearGeometry()) {
            setError(Error::NotIdle);
            return false;
        }

        snapshotPipes();
        if constexpr(Compact) {
            const auto &src=surfaces[0];
            const unsigned back=src.flagIova==trialSurface(0).flagIova ? 0 : 1;
            if(count!=1 || dir!=Orientation::ClockwiseMac || activeHbb!=15 ||
               src.alphaEnable || src.flagIova!=trialSurface(back).flagIova ||
               src.totalBytes!=trialLayout.totalBytes4K || !matchesSavedLinear() ||
               !checkNoUbwcErrors() || (s.flush&(1U<<31))) {
                setError(Error::SlotConflict);return false;
            }
            for(const auto &p:savedPipes) {
                if(p.src0Addr!=packed::plane(back^1U) || p.srcFmt!=packed::format ||
                   p.ystride0!=packed::stride || p.unpack!=packed::unpack ||
                   p.opMode!=kOpPeOverride || p.multirectOp!=0) {
                    setError(Error::PipeGeometry);return false;
                }
            }
        }
        orient = dir;
        slotCount = count;
        for (unsigned i = 0U; i < count; ++i) slots[i] = surfaces[i];

        blocked = true;
        writeFullUbwcPipes(slots[0]);
        dpu.barrier();
        dpu.write(kFlushReg, kVigFlush);
        dpu.barrier();

        if (!waitVblankLatch(0U)) {
            if (lastError() == Error::None) setError(Error::LatchTimeout);
            // Best-effort atomic rollback to the intact linear framebuffer.
            writeSavedLinearPipes();
            dpu.barrier();
            dpu.write(kFlushReg, kVigFlush);
            dpu.barrier();
            if (waitVblankLatch(2U)) {
                blocked = false;
                bump(restores);
            }
            return false;
        }
        owned = true;
        bump(entries);
        bump(flips);
        return true;
    }

    packed::LatchIntervals intervals{};
    bool poll() { return settle(); }
    bool readyForTiming() {
        Scan s{};
        return owned && lastError()==Error::None && drain() && waitIdle(s) &&
               !(s.flush & (1U<<31)) && matchesUbwcSlot(front) && checkNoUbwcErrors();
    }

    // The first observation only proves latch. Wait a full additional scan
    // before reading the decode status. Do not infer a pixel CRC from it.
    bool observeFrame() {
        if(!owned || blocked || front>1 || lastError()!=Error::None)return false;
        const auto prior=leftFrame;
        if(!waitVblankLatch(front) || leftFrame==prior) {
            setError(Error::LatchTimeout);
            return false;
        }
        return true;
    }

    bool drain() {
        if (settle()) return true;
        if (queued == 2U || lastError() != Error::None) return false;
        const auto start = dpu.us();
        for (unsigned t = 0U; t < 80U && dpu.us() - start < 50000ULL; ++t) {
            dpu.pause();
            if (settle()) return true;
        }
        setError(Error::LatchTimeout);
        return false;
    }

    uint32_t acquireFlagIova(unsigned slot) {
        Scan s{};
        if (!owned || lastError() != Error::None || !drain() || slot >= slotCount ||
            slot == front || !waitIdle(s) || !matchesUbwcSlot(front) || !checkNoUbwcErrors()) {
            if (lastError() == Error::None) setError(Error::SlotConflict);
            return 0U;
        }
        return slots[slot].flagIova;
    }

    // Fast flip between slot 0 and slot 1 (writes only SRC0_ADDR + SRC2_ADDR + CTL_FLUSH = 3).
    bool present(unsigned slot, bool producerRetired, bool defer = false) {
        if (!producerRetired || !owned || blocked || lastError() != Error::None ||
            slot >= slotCount || slot == front) {
            setError(Error::SlotConflict);
            return false;
        }
        Scan s{};
        if (!waitIdle(s) || !matchesUbwcSlot(front) || !checkNoUbwcErrors()) {
            if (lastError() == Error::None) setError(Error::NotIdle);
            return false;
        }

        blocked = true;
        writeFastFlipAddresses(slots[slot]);
        dpu.barrier();
        dpu.write(kFlushReg, kVigFlush);
        dpu.barrier();

        if (defer) {
            for (unsigned i = 0U; i < 6U; ++i) {
                if (sampleDual(s)) {
                    armFrame = s.master;
                    queued = slot;
                    bump(posts);
                    return true;
                }
            }
        }
        if (!waitVblankLatch(slot)) {
            if (lastError() == Error::None) setError(Error::LatchTimeout);
            return false;
        }
        bump(flips);
        return true;
    }

    // Restore exact pre-UBWC linear Dual-VIG registers (and MDSS_UBWC_STATIC if restoreMdssHbb=true).
    bool restore(bool restoreMdssHbb = false) {
        if (queued != 2U) {
            if (lastError() == Error::None) {
                if (!drain()) return false;
            } else {
                Scan s{};
                (void)waitIdle(s);
                queued = 2U;
                blocked = false;
            }
        }
        if (!owned && !blocked && front == 2U) {
            if constexpr(!Compact) if (restoreMdssHbb && savedMdss.valid && savedMdss.modified) {
                mdss.write(GaokunDsiProbe::kMdssUbwcStaticOff, savedMdss.ubwcStatic);
                mdss.write(GaokunDsiProbe::kMdssUbwcCtrl2Off,  savedMdss.ubwcCtrl2);
                mdss.write(GaokunDsiProbe::kMdssUbwcPredOff,   savedMdss.ubwcPred);
                dpu.barrier();
                savedMdss.modified = false;
                liveMdss144 = savedMdss.ubwcStatic;
                activeHbb = static_cast<uint8_t>(((liveMdss144 >> 4) & 7U) + 13U);
            }
            return true;
        }
        if (!haveSnapshot) { setError(Error::RestoreTimeout); return false; }

        Scan s{};
        if (!waitIdle(s)) { setError(Error::NotIdle); return false; }

        blocked = true;
        writeSavedLinearPipes();
        dpu.barrier();
        dpu.write(kFlushReg, kVigFlush);
        dpu.barrier();

        if (!waitVblankLatch(2U)) {
            setError(Error::RestoreTimeout);
            return false;
        }
        owned = false;
        bump(restores);

        if constexpr(!Compact) if (restoreMdssHbb && savedMdss.valid && savedMdss.modified) {
            mdss.write(GaokunDsiProbe::kMdssUbwcStaticOff, savedMdss.ubwcStatic);
            mdss.write(GaokunDsiProbe::kMdssUbwcCtrl2Off,  savedMdss.ubwcCtrl2);
            mdss.write(GaokunDsiProbe::kMdssUbwcPredOff,   savedMdss.ubwcPred);
            dpu.barrier();
            savedMdss.modified = false;
            liveMdss144 = savedMdss.ubwcStatic;
            activeHbb = static_cast<uint8_t>(((liveMdss144 >> 4) & 7U) + 13U);
        }
        return true;
    }

    void formatDiagRow(char *row, size_t len) const {
        if (!row || !len) return;
        snprintf(row, len,
                 "DUBR on=%u sl=%u fl=%u er=%u/%u ue=%x/%x hbb=%u md=%x rs=%u",
                 unsigned(owned), front, flips, unsigned(lastError()), ubwcErrors,
                 lastVig0Err, lastVig1Err, unsigned(activeHbb), liveMdss144, restores);
    }
};

} // namespace gaokun::dpu_ubwc_rot
