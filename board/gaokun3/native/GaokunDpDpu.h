// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunDpDpu.h: SC8280XP DPU 8.0 spare-pipe scanout for external DP0 (INTF0).
//
// Resource choice (see research/dpu-intf0-video.md):
//   CTL2 @0x17000 + VIG2 @0x08000 + LM2 @0x46000 + PP2 @0x6b000 -> INTF0.
//   The internal DSI0+DSI1 display owns CTL0, VIG0/VIG1, LM0/LM1, DSC0/1,
//   INTF1/INTF2 and the UEFI GOP carveout. This module never writes any of
//   those; it snapshots their key registers before/after and fails closed if
//   they changed. 1-LM first-light only (hdisplay <= 1080); 2-LM/MERGE_3D
//   modes are deliberately rejected until separately validated.
//
// Exact values: fork fc0dc32e dpu_hw_ctl.c / dpu_hw_sspp.c / dpu_hw_lm.c /
// dpu_hw_intf.c / dpu_encoder_phys_vid.c and mainline v6.12 equivalents;
// timing conversion is in GaokunDpVideo.cpp.
//
// Pixel memory: linear ARGB8888 in BGRA byte order (memory B,G,R,A), matching
// GaokunDpVideo's dpFillTestPattern(). Solid fill uses the SSPP constant
// colour path (SRC_FORMAT SOLID_FILL) and needs no SMMU/DMA. Linear scanout
// takes an already translated 32-bit display IOVA; this module never programs
// the SMMU and never allocates memory. First candidate for a test buffer is
// the tail of the display carveout (see kDpDpuCarveout* + TODO(verify)); the
// external provider must confirm live VIG0/VIG1 DMA bounds first.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include "GaokunDpAux.h"
#include "GaokunDpDisplay.h"
#include "GaokunDpVideo.h"

namespace GaokunDp {

constexpr uint32_t kDpDpuBase = 0x0ae01000u;
constexpr uint32_t kDpDpuCtl1Base = kDpDpuBase + 0x16000u;
constexpr uint32_t kDpDpuCtl2Base = kDpDpuBase + 0x17000u;
constexpr uint32_t kDpDpuVig2Base = 0x0ae09000u; // kDpDpuBase + 0x8000
constexpr uint32_t kDpDpuLm2Base = 0x0ae47000u;  // +0x46000
constexpr uint32_t kDpDpuLm3Base = 0x0ae48000u;  // +0x47000 (2-LM only)
constexpr uint32_t kDpDpuMerge3d1Base = kDpDpuBase + 0x4f000u; // PP2/PP3
constexpr uint32_t kDpMerge1Mask = 1u << 1;
constexpr uint32_t kDpDpuPp2Base = 0x0ae6c000u;  // +0x6b000
constexpr uint32_t kDpDpuIntf0Base = 0x0ae35000u; // +0x34000

// SC8280XP DPU 8.0 hardware max_mixer_width=2560; 1-LM handles 1920x1080
// natively with a single VIG2 + LM2 + PP2 -> INTF0 pipe (no MERGE_3D split).
constexpr uint32_t kDpDpuOneLmMaxWidth = 1920u; // generic policy; validated QHD modes use one LM explicitly
// Linux max_mixer_width=2560 -> two mixers cover up to 5120; keep the
// single-link DPU first cut at 3840 (4K) with an even split.
constexpr uint32_t kDpDpuTwoLmMaxWidth = 3840u;

// DPU 8.0 CTL registers.
constexpr uint32_t kCtlTop = 0x014u;
constexpr uint32_t kCtlFlush = 0x018u;
constexpr uint32_t kCtlStart = 0x01cu;
constexpr uint32_t kCtlDscActive = 0x0e8u;
constexpr uint32_t kCtlIntfActive = 0x0f4u;
constexpr uint32_t kCtlFetchPipeActive = 0x0fcu;
constexpr uint32_t kCtlIntfFlush = 0x110u;
constexpr uint32_t kCtlIntfMaster = 0x134u;
constexpr uint32_t kCtlTopVideoGroup15 = 0xf0000000u;
constexpr uint32_t kCtlFetchVig2 = 1u << 18; // fetch_tbl[VIG2]
constexpr uint32_t kCtlLayerLm2 = 0x008u;    // CTL_LAYER(LM2) = (2-0)*4
constexpr uint32_t kCtlLayerExtLm2 = 0x048u; // 0x40 + 2*4
constexpr uint32_t kCtlLayerExt2Lm2 = 0x078u;
constexpr uint32_t kCtlLayerExt3Lm2 = 0x0a8u;
constexpr uint32_t kCtlLayerLm3 = 0x00cu;    // CTL_LAYER(LM3) = (3-0)*4
constexpr uint32_t kCtlLayerExtLm3 = 0x04cu; // 0x40 + 3*4
constexpr uint32_t kCtlLayerExt2Lm3 = 0x07cu;
constexpr uint32_t kCtlLayerExt3Lm3 = 0x0acu;
constexpr uint32_t kCtlMerge3dActive = 0x0e4u;
constexpr uint32_t kCtlMerge3dFlush = 0x100u;
constexpr uint32_t kCtlFlushOneLmIntf = 0x80020104u;
constexpr uint32_t kCtlFlushFlip = 0x00020104u;
constexpr uint32_t kCtlFlushTwoLmIntf = 0x80820304u;
constexpr uint32_t kCtlFlushFlipTwoLm = 0x00820304u;
constexpr uint32_t kMerge3dModeH = 0x00000003u; // BLEND_3D_H_ROW_INT=2

// DPU 8.0 VIG2 / LM2 / INTF0 registers.
constexpr uint32_t kSsppSrcSize = 0x000u;
constexpr uint32_t kSsppSrcXy = 0x008u;
constexpr uint32_t kSsppOutSize = 0x00cu;
constexpr uint32_t kSsppOutXy = 0x010u;
constexpr uint32_t kSsppSrc0Addr = 0x014u;
constexpr uint32_t kSsppSrc1Addr = 0x018u;
constexpr uint32_t kSsppSrc2Addr = 0x01cu;
constexpr uint32_t kSsppSrc3Addr = 0x020u;
constexpr uint32_t kSsppYStride0 = 0x024u;
constexpr uint32_t kSsppYStride1 = 0x028u;
constexpr uint32_t kSsppSrcFormat = 0x030u;
constexpr uint32_t kSsppUnpackPattern = 0x034u;
constexpr uint32_t kSsppOpMode = 0x038u;
constexpr uint32_t kSsppConstColor = 0x03cu;
constexpr uint32_t kSsppUbwcErrStatus = 0x138u;
constexpr uint32_t kSsppMultirectOpmode = 0x170u;
constexpr uint32_t kSsppSrcFormatArgb8888 = 0x000237ffu;
constexpr uint32_t kSsppSrcFormatSolidFill = 0x004237ffu;
constexpr uint32_t kSsppUnpackLinearArgb = 0x03020001u;
constexpr uint32_t kSsppUnpackSolid = 0x03010002u;
constexpr uint32_t kSsppOpmodeDma = 0x80000000u;
constexpr uint32_t kLmOpModeStage0 = 0x00000002u;
constexpr uint32_t kLmOutSize = 0x004u;
constexpr uint32_t kLmBlend0Op = 0x020u;
constexpr uint32_t kLmBlend0ConstAlpha = 0x024u;

constexpr uint32_t kIntfFrameLineCountEnValue = 3u;
constexpr uint32_t kIntfPanelFormatArgb8888 = 0x0000213fu;
constexpr uint32_t kIntfCfg2DataHctlEn = 0x00000010u; // widebus OFF first-light
constexpr uint32_t kIntfUnderflowValue = 0xffu;

// Protection windows for the live internal dual-DSI display.
constexpr uint32_t kDpDpuIntf1Base = 0x0ae36000u;
constexpr uint32_t kDpDpuIntf2Base = 0x0ae37000u;
constexpr uint32_t kDpDpuCtl0Base = 0x0ae16000u;
constexpr uint32_t kDpDpuVig0Base = 0x0ae05000u;
constexpr uint32_t kDpDpuVig1Base = 0x0ae07000u;
constexpr uint32_t kDpDpuLm0Base = 0x0ae45000u;
constexpr uint32_t kDpDpuLm1Base = 0x0ae46000u;

// First-light buffer placement hints (TODO(verify) on device: confirm live
// VIG0/VIG1 source address/stride and DSI DMA bounds before use).
constexpr uint32_t kDpDpuCarveoutBase = 0xc6200000u;
constexpr uint32_t kDpDpuCarveoutBytes = 0x02400000u; // 36 MiB
constexpr uint32_t kDpDpuTailCandidateIova = 0xc7200000u;

enum class DpDpuError : int32_t {
    Ok = 0,
    UnsupportedPort = 1,
    BusReadInvalid = 2,
    TargetBusy = 3,
    BadMode = 4,
    NeedsTwoLm = 5,
    TimingInvalid = 6,
    BufferInvalid = 7,
    ReadbackFailed = 8,
    GuardMismatch = 9,
    NotActive = 10,
    NotLinear = 11,
    InternalNotExpected = 12,
    TooWide = 13,
};

inline const char *dpDpuErrorName(DpDpuError e) {
    switch (e) {
        case DpDpuError::Ok: return "ok";
        case DpDpuError::UnsupportedPort: return "unsupported_port";
        case DpDpuError::BusReadInvalid: return "bus_read_invalid";
        case DpDpuError::TargetBusy: return "target_busy";
        case DpDpuError::BadMode: return "bad_mode";
        case DpDpuError::NeedsTwoLm: return "needs_two_lm";
        case DpDpuError::TimingInvalid: return "timing_invalid";
        case DpDpuError::BufferInvalid: return "buffer_invalid";
        case DpDpuError::ReadbackFailed: return "readback_failed";
        case DpDpuError::GuardMismatch: return "guard_mismatch";
        case DpDpuError::NotActive: return "not_active";
        case DpDpuError::NotLinear: return "not_linear";
        case DpDpuError::InternalNotExpected: return "internal_not_expected";
        case DpDpuError::TooWide: return "too_wide";
    }
    return "unknown";
}

// Snapshot of internal display registers that must not move across an
// external enable/flip/disable. Frame/line counters are deliberately excluded
// (they advance during normal scanout) and checked by the caller separately.
struct DpDpuDsiGuard {
    bool valid = false;
    uint32_t intfTimingEn[2] = {}, intfHsync[2] = {}, intfVsyncPer[2] = {},
             intfCfg2[2] = {}, intfStatus[2] = {};
    uint32_t ctlTop = 0, ctlLayer0 = 0, ctlLayer1 = 0,
             ctlIntfActive = 0, ctlIntfMaster = 0, ctlDscActive = 0,
             ctlFetchPipe = 0, ctlFlush = 0;
    uint32_t vigSrcAddr[2] = {}, vigSrcSize[2] = {}, vigSrcXy[2] = {},
             vigStride[2] = {}, vigFormat[2] = {}, vigUnpack[2] = {},
             vigOpmode[2] = {};
    uint32_t lmOpmode[2] = {}, lmOutSize[2] = {}, lmBlend0Op[2] = {},
             lmBlend0Alpha[2] = {};
};

bool dpCaptureDsiGuard(const MmioBus &bus, DpDpuDsiGuard &out);
bool dpDsiGuardEqual(const DpDpuDsiGuard &a, const DpDpuDsiGuard &b);

struct DpDpuResult {
    DpDpuError error = DpDpuError::Ok;
    bool active = false;
    bool solid = false;
    bool twoLm = false;
    bool guardOk = false;
    uint16_t width = 0, height = 0;
    uint32_t iova = 0, strideBytes = 0, colorArgb = 0;
    uint32_t writes = 0;
    uint32_t failedReadback = 0;
    uint32_t scalerVersion = 0, scalerOpRead = 0, scalerOpTarget = 0;
    uint32_t expectedReg = 0, actualReg = 0;
    bool centeredFallback = false;
};

class DpDpuPipe {
public:
    explicit DpDpuPipe(const MmioBus &bus) : bus_(bus) {}
    // The persistent display service reuses a stopped pipe on a new connector.
    bool selectPort(const DpPortMap &port) {
        if (active_ || prepared_ || stopPending_) return false;
        bus_.port = &port;
        return true;
    }

    // Solid fill via VIG2 constant-colour (no memory traffic).
    DpDpuError startSolid(const DpDisplayMode &mode, uint32_t argbColor,
                          DpDpuResult *out = nullptr);

    // Linear BGRA scanout at a 32-bit display IOVA. strideBytes is the row
    // pitch in bytes and must fit YSTRIDE0[15:0].
    DpDpuError startLinear(const DpDisplayMode &mode, uint32_t iova,
                           uint32_t strideBytes, DpDpuResult *out = nullptr);

    // Linux split ordering. prepare*() programs INTF0 timing, VIG2, LM2/LM3
    // and CTL2 layers with INTF timing engine still OFF and no CTL flush/start.
    // Call kickoff() after the DP controller has sent SEND_VIDEO (DpStream):
    // it writes CTL_INTF_FLUSH/CTL_FLUSH/CTL_START, waits, then enables
    // INTF_TIMING_ENGINE_EN and waits for a frame. startSolid/startLinear are
    // convenience wrappers (prepare + kickoff back-to-back).
    DpDpuError prepareSolid(const DpDisplayMode &mode, uint32_t argbColor,
                            DpDpuResult *out = nullptr);
    DpDpuError preparePackedTrial(const DpDisplayMode &mode, uint32_t addr, uint32_t stride,
                                  DpDpuResult &out, bool rgb565 = true) {
        return prepare(mode,false,0u,addr,stride,out,rgb565,false,false,false,true,mode.height,0u);
    }
    // R38 packed-trial plane: full 2560x1440 timing/LM2, but VIG2 fetches
    // only planeHeight rows at source y=0 and places them at output y=planeY.
    DpDpuError preparePackedTrialPlane(const DpDisplayMode &mode, uint32_t addr, uint32_t stride,
                                       uint16_t planeHeight, uint16_t planeY, DpDpuResult &out) {
        return prepare(mode,false,0u,addr,stride,out,true,false,false,false,true,planeHeight,planeY);
    }
    DpDpuError prepareLinear(const DpDisplayMode &mode, uint32_t iova,
                             uint32_t strideBytes, DpDpuResult *out = nullptr,
                             bool rgb565 = false);
    // R25 only. Full QHD timing and LM, optionally with a 360-row BGRA plane.
    DpDpuError prepareQhdProbe(const DpDisplayMode &mode, bool band, DpDpuResult &out) {
        return prepare(mode,!band,0xff00cc44u,band?0xc8200000u:0u,
                       band?10240u:0u,out,false,true);
    }
    DpDpuError preparePreview(const DpDisplayMode &mode,DpDpuResult &out) {
        return prepare(mode,false,0u,0xc8200000u,3840u,out,true,false,true);
    }
    DpDpuError prepareScaledPreview(const DpDisplayMode &mode,DpDpuResult &out) {
        return prepare(mode,false,0u,0xc8200000u,3840u,out,true,false,true,true);
    }
    bool preview() const { return preview_; }
    DpDpuError kickoff(DpDpuResult *out = nullptr);

    // Page-flip address/stride of an active linear pipe. Hardware latches the
    // new source at the next frame boundary; the caller must clean caches and
    // keep the old buffer alive until the following vsync.
    DpDpuError flipLinear(uint32_t iova, uint32_t strideBytes,
                          DpDpuResult *out = nullptr);

    // Disable INTF0 timing, release CTL2/VIG2 state; leaves internal DSI alone.
    DpDpuError stop(DpDpuResult *out = nullptr);

    uint32_t stopStage() const { return stopStage_; }
    uint32_t stopValue() const { return stopValue_; }
    bool recoveredFlush() const { return recovered_; }
    bool active() const { return active_; }
    const DpDpuResult &last() const { return last_; }
    bool captureGuard(DpDpuDsiGuard &out) const { return dpCaptureDsiGuard(bus_, out); }

private:
    DpDpuError prepare(const DpDisplayMode &mode, bool solid, uint32_t color,
                       uint32_t iova, uint32_t stride, DpDpuResult &r,
                       bool rgb565 = false, bool qhdProbe = false, bool preview = false,
                       bool scale = false, bool packedTrial = false,
                       uint16_t packedHeight = 0, uint16_t packedY = 0);
    bool rd(uint32_t addr, uint32_t &v) const;
    bool wr(uint32_t addr, uint32_t v);
    bool checkIdle(DpDpuResult &r) const;
    void disableTarget();
    bool waitFlushCleared(uint32_t mask, uint32_t timeoutUs);
    bool waitFrameAdvance(uint32_t before, uint32_t timeoutUs);

    MmioBus bus_{};
    bool active_ = false;
    bool solid_ = false;
    bool rgb565_ = false;
    uint32_t iova_ = 0, stride_ = 0, color_ = 0;
    uint16_t width_ = 0, height_ = 0;
    uint32_t writeCount_ = 0;
    uint32_t savedMux_ = 0, savedLm2_ = 0, savedLm3_ = 0;
    bool stopPending_ = false;
    bool twoLm_ = false;
    bool band_ = false;
    bool preview_ = false;
    bool scale_ = false;
    bool packedTrial_ = false;
    uint32_t packedPlaneSize_ = 0;
    uint32_t packedOutXy_ = 0;
    uint32_t savedScale_[13] = {};
    bool prepared_ = false;
    DpDpuDsiGuard guardBefore_{};
    DpDpuResult preparedResult_{};
    DpDpuResult last_{};
    uint32_t stopReadback_=0;
    bool recovered_=false;
    uint32_t stopStage_=0, stopValue_=0;
};

} // namespace GaokunDp
