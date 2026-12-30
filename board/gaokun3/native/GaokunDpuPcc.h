// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (DPU 8.0) dual-pipe DSPP_0 / DSPP_1 PCC v4 hardware color matrix
// encoder and controller for HUAWEI MateBook E Go (gaokun3).
//
// Hardware register map grounded in Linux torvalds/linux:
//   - drivers/gpu/drm/msm/disp/dpu1/catalog/dpu_8_0_sc8280xp.h:
//       mdp@0x0ae01000, CTL_0=0x15000 (len 0x204),
//       LM_0=0x44000 -> DSPP_0=0x54000 (len 0x1800),
//       LM_1=0x45000 -> DSPP_1=0x56000 (len 0x1800).
//   - drivers/gpu/drm/msm/disp/dpu1/dpu_hw_catalog.c (sdm845_dspp_sblk):
//       PCC v4.0 sub-block @ DSPP + 0x1700 (len 0x90, version 0x40000).
//   - drivers/gpu/drm/msm/disp/dpu1/dpu_hw_ctl.c (DPU core_major_ver >= 7):
//       CTL_DSPP_n_FLUSH(n) = 0x13c + 4*n, DPU_DSPP_PCC = BIT(4) (0x10),
//       CTL_FLUSH (0x018) DSPP_IDX = BIT(29) (W1S; orthogonal to VIG 0..1 & INTF 31).
//   - drivers/gpu/drm/msm/disp/dpu1/dpu_hw_dspp.c + UniXNU-caihong PadDpuColor:
//       PCC v4 uses 18-bit signed S3.15 coefficients (1.0 = 0x08000, -1.0 = 0x38000,
//       mask 0x3ffff) stored column-major across 34 x 32-bit registers:
//         +0x00 PCC_OP (BIT(0)=enable, 0=bypass)
//         +0x04/+0x08/+0x0C constant C_{R,G,B}
//         +0x10/+0x14/+0x18 R_in column (R_out, G_out, B_out)
//         +0x1C/+0x20/+0x24 G_in column (R_out, G_out, B_out)
//         +0x28/+0x2C/+0x30 B_in column (R_out, G_out, B_out)
//         +0x34..+0x84 quadratic/cubic polynomial terms (0 for linear/affine).
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::dpu_pcc {

constexpr uint32_t kMdss0Base = 0x0ae00000U;
constexpr uint32_t kMdss0Len  = 0x00001000U;
constexpr uint32_t kDpu0Base  = 0x0ae01000U;
constexpr uint32_t kDpu0PccLen = 0x00058000U; // Covers CTL_0 (0x15000) .. DSPP_1 (0x57800)

// CTL_0 (relative to kDpu0Base)
constexpr uint32_t kCtl0Base         = 0x15000U;
constexpr uint32_t kCtlLayer0Off     = 0x000U;
constexpr uint32_t kCtlLayer1Off     = 0x004U;
constexpr uint32_t kCtlFlushOff      = 0x018U;
constexpr uint32_t kCtlDscActiveOff  = 0x0e8U;
constexpr uint32_t kCtlIntfActiveOff = 0x0f4U;
constexpr uint32_t kCtlFetchPipeOff  = 0x0fcU;
constexpr uint32_t kCtlDsppFlushBase = 0x13cU; // CTL_DSPP_n_FLUSH(n) = 0x13c + 4*n

constexpr uint32_t kCtlFlushDsppBit  = 1U << 29; // DPU >= 7.0 DSPP_IDX
constexpr uint32_t kDsppFlushPccBit  = 1U << 4;  // DPU_DSPP_PCC

// Expected dual-VIG / dual-DSI DSC topology on gaokun3 (matches GaokunDpuProbe.h)
constexpr uint32_t kExpectedIntfActive = 0x6U;
constexpr uint32_t kExpectedDscActive  = 0x3U;
constexpr uint32_t kExpectedFetchPipe  = 0x30000U;

// SC8280XP DSPP_0 & DSPP_1 PCC v4 sub-blocks (relative to kDpu0Base)
constexpr unsigned kDsppCount   = 2U;
constexpr uint32_t kDsppBase    = 0x54000U;
constexpr uint32_t kDsppStride  = 0x02000U;
constexpr uint32_t kPccSubOff   = 0x01700U;
constexpr unsigned kPccRegCount  = 34U; // PCC_OP + 11 polynomial terms * 3 channels
constexpr unsigned kPccLinearEnd = 13U; // PCC_OP + C/R/G/B affine terms (+0x04..+0x30)
constexpr uint32_t kPccEnBit     = 1U;
constexpr uint32_t kPccCoeffMask = 0x3ffffU; // 18-bit two's-complement S3.15 register mask

constexpr uint32_t dsppPccBase(unsigned pipe) {
    return kDsppBase + pipe * kDsppStride + kPccSubOff;
}

constexpr uint32_t ctlDsppFlushReg(unsigned pipe) {
    return kCtl0Base + kCtlDsppFlushBase + pipe * 4U;
}

static_assert(dsppPccBase(0U) == 0x55700U);
static_assert(dsppPccBase(1U) == 0x57700U);
static_assert(dsppPccBase(kDsppCount - 1U) + kPccRegCount * 4U <= kDpu0PccLen);
static_assert(ctlDsppFlushReg(0U) == 0x1513cU && ctlDsppFlushReg(1U) == 0x15140U);

// Strict MMIO write allowlist: ONLY DSPP_0/1 PCC v4 registers, CTL_DSPP_0/1_FLUSH
// (PCC bit only), and CTL_0 FLUSH (DSPP bit 29 only). Zero SSPP/INTF/DSC/LM writes.
constexpr bool pccWriteAllowed(uint32_t offset, uint32_t value) {
    if ((offset & 3U) != 0U || offset >= kDpu0PccLen) return false;
    if (offset == kCtl0Base + kCtlFlushOff) return value == kCtlFlushDsppBit;
    if (offset == ctlDsppFlushReg(0U) || offset == ctlDsppFlushReg(1U))
        return value == kDsppFlushPccBit;
    for (unsigned i = 0U; i < kDsppCount; ++i) {
        const uint32_t base = dsppPccBase(i);
        if (offset >= base && offset < base + kPccRegCount * 4U) return true;
    }
    return false;
}

// Apple IOMobileFramebuffer Q32.32 fixed-point color matrix ABI (matches PadDpuColor.h)
struct Matrix {
    int64_t q[9];
};
static_assert(sizeof(Matrix) == 72U);

struct SwapMatrix {
    int64_t pre[3];
    Matrix transform;
    int64_t post[3];
};
static_assert(sizeof(SwapMatrix) == 120U);

struct AffineMatrix {
    Matrix m;
    int64_t offset[3];
};

constexpr int64_t kQ32One = 1LL << 32;
constexpr uint32_t kNightShiftLocation = 9U; // QuartzCore IOMFBDisplay::update_color_matrix -> IOMobileFramebufferSetMatrix(loc=9)
constexpr Matrix kUnityMatrix = {{kQ32One, 0, 0, 0, kQ32One, 0, 0, 0, kQ32One}};
constexpr AffineMatrix kUnityAffine = {kUnityMatrix, {0, 0, 0}};

// PCC v4.0 signed S3.15 representable range: [-4.0, +4.0 - 2^-15].
// Upper bound rejects values that would round to +4.0 (0x20000) and wrap to -4.0.
constexpr bool validCoeff(int64_t x) {
    return x >= -4LL * kQ32One && x <= 4LL * kQ32One - (1LL << 17);
}

inline bool validMatrix(const Matrix &m) {
    for (int64_t x : m.q) {
        if (!validCoeff(x)) return false;
    }
    return true;
}

inline bool isZeroMatrix(const Matrix &m) {
    for (int64_t x : m.q) {
        if (x != 0) return false;
    }
    return true;
}

inline bool isUnityMatrix(const Matrix &m) {
    for (unsigned i = 0U; i < 9U; ++i) {
        if (m.q[i] != kUnityMatrix.q[i]) return false;
    }
    return true;
}

inline bool hasMatrixOffDiag(const Matrix &m) {
    for (unsigned r = 0U; r < 3U; ++r) {
        for (unsigned c = 0U; c < 3U; ++c) {
            if (r != c && m.q[3U * r + c] != 0) return true;
        }
    }
    return false;
}

inline bool validAffine(const AffineMatrix &a) {
    if (!validMatrix(a.m)) return false;
    for (int64_t c : a.offset) {
        if (!validCoeff(c)) return false;
    }
    return true;
}

inline bool isUnityAffine(const AffineMatrix &a) {
    if (!isUnityMatrix(a.m)) return false;
    for (unsigned i = 0U; i < 3U; ++i) {
        if (a.offset[i] != 0) return false;
    }
    return true;
}

inline bool hasOffDiagOrOffset(const AffineMatrix &a) {
    for (unsigned r = 0U; r < 3U; ++r) {
        if (a.offset[r] != 0) return true;
    }
    return hasMatrixOffDiag(a.m);
}

// Convert validated Q32.32 value to 18-bit two's-complement S3.15 (0x08000 = +1.0,
// 0x38000 = -1.0) using unsigned shifts only (zero UB on negative inputs).
inline uint32_t encodeS315(int64_t x) {
    if (x >= 0) {
        const uint64_t q = (static_cast<uint64_t>(x) + (1ULL << 16)) >> 17;
        return static_cast<uint32_t>(q) & 0x3ffffU;
    }
    const uint64_t mag = 0ULL - static_cast<uint64_t>(x);
    const uint64_t q = (mag + (1ULL << 16)) >> 17;
    return static_cast<uint32_t>(0U - static_cast<uint32_t>(q)) & 0x3ffffU;
}

inline int32_t q32ToQ16(int64_t x) {
    if (x >= 0) return static_cast<int32_t>((static_cast<uint64_t>(x) + 0x8000ULL) >> 16);
    const uint64_t mag = 0ULL - static_cast<uint64_t>(x);
    return -static_cast<int32_t>((mag + 0x8000ULL) >> 16);
}

inline int64_t q32ToQ27(int64_t x) {
    if (x >= 0) return static_cast<int64_t>((static_cast<uint64_t>(x) + 16ULL) >> 5);
    const uint64_t mag = 0ULL - static_cast<uint64_t>(x);
    return -static_cast<int64_t>((mag + 16ULL) >> 5);
}

inline int64_t q54ToQ32(int64_t acc) {
    if (acc >= 0) return static_cast<int64_t>((static_cast<uint64_t>(acc) + (1ULL << 21)) >> 22);
    const uint64_t mag = 0ULL - static_cast<uint64_t>(acc);
    return -static_cast<int64_t>((mag + (1ULL << 21)) >> 22);
}

// 3x3 Q32.32 matrix product out = a * b (b applied first, a second).
// Inputs bounded to [-4.0, +4.0) => |a27|, |b27| <= 2^29, |3*a27*b27| <= 3*2^58 << INT64_MAX.
inline bool combineMatrix(const Matrix &a, const Matrix &b, Matrix &out) {
    if (!validMatrix(a) || !validMatrix(b)) return false;
    for (unsigned r = 0U; r < 3U; ++r) {
        for (unsigned c = 0U; c < 3U; ++c) {
            int64_t acc = 0;
            for (unsigned k = 0U; k < 3U; ++k) {
                acc += q32ToQ27(a.q[3U * r + k]) * q32ToQ27(b.q[3U * k + c]);
            }
            out.q[3U * r + c] = q54ToQ32(acc);
        }
    }
    return validMatrix(out);
}

// Compose Accessibility affine (ax) over Night Shift linear matrix (ns):
//   y = ax.m * (ns * x) + ax.offset = (ax.m * ns) * x + ax.offset.
inline bool combineAffine(const AffineMatrix &ax, const Matrix &ns, AffineMatrix &out) {
    if (!validAffine(ax) || !validMatrix(ns)) return false;
    if (!combineMatrix(ax.m, ns, out.m)) return false;
    for (unsigned i = 0U; i < 3U; ++i) out.offset[i] = ax.offset[i];
    return validAffine(out);
}

// Exact integer 3x3 inverse for well-conditioned boot reference matrices (|det| >= 1/64,
// inverse entries within [-4.0, +4.0 - 2^-15]). Zero floating point, zero 128-bit helpers.
inline bool invertMatrixQ32(const Matrix &m, Matrix &inv) {
    if (!validMatrix(m)) return false;
    int32_t m16[3][3]{};
    for (unsigned r = 0U; r < 3U; ++r)
        for (unsigned c = 0U; c < 3U; ++c)
            m16[r][c] = q32ToQ16(m.q[3U * r + c]);

    // Adjugate in Q32: |m16| < 2^18 => |adj| < 2^37.
    int64_t adj[3][3]{};
    for (unsigned o = 0U; o < 3U; ++o) {
        for (unsigned i = 0U; i < 3U; ++i) {
            adj[o][i] = int64_t(m16[(i + 1U) % 3U][(o + 1U) % 3U]) * m16[(i + 2U) % 3U][(o + 2U) % 3U] -
                        int64_t(m16[(i + 1U) % 3U][(o + 2U) % 3U]) * m16[(i + 2U) % 3U][(o + 1U) % 3U];
        }
    }

    // Determinant in Q48: |det48| <= 3 * 2^55 << INT64_MAX. Reject |det| < 1/64 (2^42).
    int64_t det48 = 0;
    for (unsigned i = 0U; i < 3U; ++i) det48 += int64_t(m16[0][i]) * adj[i][0];
    if (det48 > -(1LL << 42) && det48 < (1LL << 42)) return false;
    const int64_t det32 = det48 / (1LL << 16); // |det32| >= 2^26, never zero
    const uint64_t detAbs = (det32 >= 0) ? static_cast<uint64_t>(det32)
                                         : (0ULL - static_cast<uint64_t>(det32));

    // Compute inverse in Q24 (|adj| * 2^24 < 2^61 << UINT64_MAX), then lift by 2^8 to Q32.32.
    Matrix out{};
    for (unsigned o = 0U; o < 3U; ++o) {
        for (unsigned i = 0U; i < 3U; ++i) {
            const int64_t a = adj[o][i];
            const bool neg = (a < 0) != (det32 < 0);
            const uint64_t aAbs = (a >= 0) ? static_cast<uint64_t>(a)
                                           : (0ULL - static_cast<uint64_t>(a));
            const uint64_t num = (aAbs << 24) + (detAbs >> 1);
            const uint64_t q24 = num / detAbs;
            if (q24 > (4ULL << 24)) return false;
            const int64_t q32 = neg ? -static_cast<int64_t>(q24 << 8)
                                    : static_cast<int64_t>(q24 << 8);
            if (!validCoeff(q32)) return false;
            out.q[3U * o + i] = q32;
        }
    }
    inv = out;
    return true;
}

// Fold Apple SwapMatrix y = M * (x + pre) + post into y = M * x + (M * pre + post).
// Inputs are bounded to [-4.0, +4.0), so Q27 intermediate products stay well inside
// signed 64-bit without needing 128-bit runtime helpers.
inline bool swapToAffine(const SwapMatrix &s, AffineMatrix &out) {
    if (!validMatrix(s.transform)) return false;
    for (unsigned i = 0U; i < 3U; ++i) {
        if (!validCoeff(s.pre[i]) || !validCoeff(s.post[i])) return false;
    }
    out.m = s.transform;
    for (unsigned i = 0U; i < 3U; ++i) {
        int64_t acc = 0;
        for (unsigned k = 0U; k < 3U; ++k) {
            acc += q32ToQ27(s.transform.q[3U * i + k]) * q32ToQ27(s.pre[k]);
        }
        out.offset[i] = q54ToQ32(acc) + s.post[i];
    }
    return validAffine(out);
}

// Encode affine color transform into the 34-register PCC v4 column-major block.
// regs[0] = PCC_OP (1 if encoded transform is non-unity, 0 if unity bypass);
// regs[1..3]   = C_{R,G,B} (+0x04..+0x0c);
// regs[4..6]   = R_in col  (+0x10..+0x18: m[0][0], m[1][0], m[2][0]);
// regs[7..9]   = G_in col  (+0x1c..+0x24: m[0][1], m[1][1], m[2][1]);
// regs[10..12] = B_in col  (+0x28..+0x30: m[0][2], m[1][2], m[2][2]);
// regs[13..33] = 0 (higher-order polynomial terms).
inline void encodePccRegs(const AffineMatrix &a, uint32_t (&regs)[kPccRegCount]) {
    memset(regs, 0, sizeof(regs));
    constexpr uint32_t kOneS315 = 0x08000U;
    for (unsigned c = 0U; c < 3U; ++c) {
        regs[1U + c] = encodeS315(a.offset[c]);
        regs[4U + c] = encodeS315(a.m.q[3U * c + 0U]);
        regs[7U + c] = encodeS315(a.m.q[3U * c + 1U]);
        regs[10U + c] = encodeS315(a.m.q[3U * c + 2U]);
    }
    const bool hwUnity =
        regs[1] == 0U && regs[2] == 0U && regs[3] == 0U &&
        regs[4] == kOneS315 && regs[5] == 0U && regs[6] == 0U &&
        regs[7] == 0U && regs[8] == kOneS315 && regs[9] == 0U &&
        regs[10] == 0U && regs[11] == 0U && regs[12] == kOneS315;
    regs[0] = hwUnity ? 0U : kPccEnBit;
}

// True when all 12 quantized S3.15 affine registers (+0x04..+0x30) are zero
// (both exact zero and sub-LSB matrices that quantize to all-zero hardware output).
inline bool isAllZeroPccOutput(const uint32_t (&regs)[kPccRegCount]) {
    for (unsigned n = 1U; n < kPccLinearEnd; ++n) {
        if ((regs[n] & kPccCoeffMask) != 0U) return false;
    }
    return true;
}

struct ProbeSnapshot {
    bool valid = false;
    bool topologyOk = false;
    uint32_t mdssHwVer = 0U;
    uint32_t ctlIntfActive = 0U;
    uint32_t ctlDscActive = 0U;
    uint32_t ctlFetchPipe = 0U;
    uint32_t ctlLayer[2]{};
    uint32_t ctlFlush = 0U;
    uint32_t ctlDsppFlush[4]{};
    uint32_t dsppPccOp[kDsppCount]{};
    uint32_t dsppPccDiag[kDsppCount][3]{}; // R_R, G_G, B_B at +0x10, +0x20, +0x30
};

template <typename MdssBus, typename DpuBus>
inline bool probeHardware(const MdssBus &mdss, const DpuBus &dpu, ProbeSnapshot &out) {
    out = {};
    const uint32_t hw = mdss.read(0U);
    if (!hw || hw == UINT32_MAX) return false;
    out.mdssHwVer = hw;
    out.ctlIntfActive = dpu.read(kCtl0Base + kCtlIntfActiveOff);
    out.ctlDscActive  = dpu.read(kCtl0Base + kCtlDscActiveOff);
    out.ctlFetchPipe  = dpu.read(kCtl0Base + kCtlFetchPipeOff);
    out.ctlLayer[0]   = dpu.read(kCtl0Base + kCtlLayer0Off);
    out.ctlLayer[1]   = dpu.read(kCtl0Base + kCtlLayer1Off);
    out.ctlFlush      = dpu.read(kCtl0Base + kCtlFlushOff);
    for (unsigned i = 0U; i < 4U; ++i)
        out.ctlDsppFlush[i] = dpu.read(ctlDsppFlushReg(i));
    bool pccReadable = true;
    for (unsigned i = 0U; i < kDsppCount; ++i) {
        const uint32_t b = dsppPccBase(i);
        out.dsppPccOp[i] = dpu.read(b);
        out.dsppPccDiag[i][0] = dpu.read(b + 0x10U);
        out.dsppPccDiag[i][1] = dpu.read(b + 0x20U);
        out.dsppPccDiag[i][2] = dpu.read(b + 0x30U);
        if (out.dsppPccOp[i] == UINT32_MAX) pccReadable = false;
    }
    out.valid = true;
    out.topologyOk = pccReadable &&
                     out.ctlIntfActive == kExpectedIntfActive &&
                     out.ctlDscActive == kExpectedDscActive &&
                     out.ctlFetchPipe == kExpectedFetchPipe;
    return out.topologyOk;
}

enum class ApplyStatus : uint8_t {
    Ok = 0,
    NoOp,
    BadArgument,
    Unsupported,
    NotReady,
    Timeout,
    ReadbackError,
    FaultLatched,
};

// Stateful single-lock PCC v4 controller (owns UEFI register snapshot + dedup cache).
struct Controller {
    static constexpr unsigned kFlushTimeoutMs = 55U;
    static constexpr unsigned kMaxConsecutiveFaults = 2U;

    bool saved = false;
    bool active = false;
    bool dirty = false;
    bool faultLatched = false;
    bool lastBit29Resident = false;
    unsigned consecutiveFaults = 0U;
    uint32_t originalPcc[kDsppCount][kPccRegCount]{};
    uint32_t appliedRegs[kPccRegCount]{};
    AffineMatrix applied = kUnityAffine;

    // Dual-source color pipeline state:
    //   axState: slot 343 swapSetColorMatrix (Accessibility Color Filters, affine)
    //   nsRel  : slot 309 setDisplayMatrix(loc=9) (Night Shift, normalized to boot ref)
    //   composed = M_ax * M_ns_rel * x + o_ax
    AffineMatrix axState = kUnityAffine;
    Matrix nsRef = kUnityMatrix;
    Matrix nsInvRef = kUnityMatrix;
    bool nsRefValid = false;
    Matrix nsRel = kUnityMatrix;
    AffineMatrix composed = kUnityAffine;

    // Telemetry (Accessibility slot 343 + Night Shift slot 309 + composed output)
    uint32_t calls = 0U;
    uint32_t unityCalls = 0U;
    uint32_t flushed = 0U;
    uint32_t timeouts = 0U;
    uint32_t readbackErrors = 0U;
    uint32_t denied = 0U;
    uint32_t lastFunc = 0U;
    uint32_t lastIndex = 0U;
    uint32_t lastDiag[3]{0x8000U, 0x8000U, 0x8000U};
    bool lastOffDiag = false;
    uint32_t nsCalls = 0U;
    uint32_t nsBlankCalls = 0U;
    uint32_t nsOtherLocCalls = 0U;
    uint32_t lastNsLoc = 0U;
    uint32_t lastNsRawDiag[3]{0x8000U, 0x8000U, 0x8000U};
    bool lastNsRawOffDiag = false;
    uint32_t composedDiag[3]{0x8000U, 0x8000U, 0x8000U};

    template <typename DpuBus>
    static bool topologyMatches(const DpuBus &dpu) {
        return dpu.read(kCtl0Base + kCtlIntfActiveOff) == kExpectedIntfActive &&
               dpu.read(kCtl0Base + kCtlDscActiveOff) == kExpectedDscActive &&
               dpu.read(kCtl0Base + kCtlFetchPipeOff) == kExpectedFetchPipe;
    }

    // Check per-pipe CTL_DSPP_0/1_FLUSH PCC bits (BIT(4)). On real gaokun3 UEFI,
    // CTL_FLUSH BIT(29) can remain residently set across VBlanks (#36924/#49028);
    // require BIT(29) clear only when it was not already resident pre-write.
    template <typename DpuBus, typename SleepMs>
    bool waitPccSubFlushIdle(const DpuBus &dpu, SleepMs sleepMs, bool requireBit29Clear) {
        for (unsigned i = 0U; i < kFlushTimeoutMs; ++i) {
            const uint32_t df0 = dpu.read(ctlDsppFlushReg(0U));
            const uint32_t df1 = dpu.read(ctlDsppFlushReg(1U));
            const uint32_t fl  = dpu.read(kCtl0Base + kCtlFlushOff);
            if (df0 != UINT32_MAX && df1 != UINT32_MAX && fl != UINT32_MAX &&
                !(df0 & kDsppFlushPccBit) && !(df1 & kDsppFlushPccBit) &&
                (!requireBit29Clear || !(fl & kCtlFlushDsppBit))) {
                return true;
            }
            sleepMs(1U);
        }
        ++timeouts;
        return false;
    }

    void recordHwFault() {
        if (++consecutiveFaults >= kMaxConsecutiveFaults) faultLatched = true;
    }

    // Validate all 68 UEFI PCC registers before committing snapshot (all-or-nothing).
    // Rejects any UINT32_MAX read fault so unity restore can never write 0xFFFFFFFF.
    template <typename DpuBus>
    bool ensureSaved(const DpuBus &dpu) {
        if (saved) return true;
        uint32_t staged[kDsppCount][kPccRegCount]{};
        for (unsigned i = 0U; i < kDsppCount; ++i) {
            const uint32_t b = dsppPccBase(i);
            for (unsigned n = 0U; n < kPccRegCount; ++n) {
                const uint32_t v = dpu.read(b + n * 4U);
                if (v == UINT32_MAX) return false;
                staged[i][n] = v;
            }
        }
        memcpy(originalPcc, staged, sizeof(originalPcc));
        saved = true;
        return true;
    }

    void updateComposedDiag() {
        composedDiag[0] = encodeS315(composed.m.q[0]);
        composedDiag[1] = encodeS315(composed.m.q[4]);
        composedDiag[2] = encodeS315(composed.m.q[8]);
    }

    // Parse & record SwapMatrix (slot 343, Accessibility Color Filters) and update
    // composed = M_ax * M_ns_rel without touching DPU MMIO (used by gk-pcc=2 & 1).
    ApplyStatus parseAndRecord(const SwapMatrix *input, uint32_t function, uint32_t index,
                               AffineMatrix &outComposed) {
        ++calls;
        lastFunc = function;
        lastIndex = index;
        AffineMatrix nextAx = kUnityAffine;
        bool isUnity = true;
        if (input) {
            if (!swapToAffine(*input, nextAx)) {
                ++denied;
                return ApplyStatus::Unsupported;
            }
            isUnity = isUnityAffine(nextAx);
        }
        if (function > 3U || index > 3U) {
            ++denied;
            return ApplyStatus::BadArgument;
        }
        AffineMatrix nextComposed{};
        if (!combineAffine(nextAx, nsRel, nextComposed)) {
            ++denied;
            return ApplyStatus::Unsupported;
        }
        uint32_t testRegs[kPccRegCount]{};
        encodePccRegs(nextComposed, testRegs);
        if (isAllZeroPccOutput(testRegs)) {
            ++denied;
            return ApplyStatus::Unsupported;
        }
        if (isUnity) ++unityCalls;
        lastDiag[0] = encodeS315(nextAx.m.q[0]);
        lastDiag[1] = encodeS315(nextAx.m.q[4]);
        lastDiag[2] = encodeS315(nextAx.m.q[8]);
        lastOffDiag = hasOffDiagOrOffset(nextAx);
        axState = nextAx;
        composed = nextComposed;
        updateComposedDiag();
        outComposed = composed;
        return ApplyStatus::Ok;
    }

    // Parse & record setDisplayMatrix (slot 309, Night Shift loc=9) and update
    // composed = M_ax * M_ns_rel without touching DPU MMIO (used by gk-pcc=2 & 1).
    // Ignores all-zero display-blanking matrices (QuartzCore IOMFBDisplay::finish_update)
    // and non-loc=9 calls safely without blacking out the panel or poisoning nsRef.
    ApplyStatus parseDisplayMatrix(uint32_t location, const Matrix *input,
                                   AffineMatrix &outComposed) {
        ++nsCalls;
        lastNsLoc = location;
        if (location != kNightShiftLocation) {
            ++nsOtherLocCalls;
            return ApplyStatus::Unsupported;
        }
        if (!input) {
            ++denied;
            return ApplyStatus::BadArgument;
        }
        if (isZeroMatrix(*input)) {
            ++nsBlankCalls;
            return ApplyStatus::NoOp;
        }
        if (!validMatrix(*input)) {
            ++denied;
            return ApplyStatus::Unsupported;
        }
        uint32_t testRegs[kPccRegCount]{};
        encodePccRegs(AffineMatrix{*input, {0, 0, 0}}, testRegs);
        if (isAllZeroPccOutput(testRegs)) {
            ++nsBlankCalls;
            ++denied;
            return ApplyStatus::NoOp;
        }

        // Capture boot adaptation baseline once on first well-conditioned non-blank
        // loc=9 matrix so Night Shift OFF remains exact neutral UEFI bypass.
        Matrix nextRef = nsRef;
        Matrix nextInvRef = nsInvRef;
        bool capturedRef = false;
        if (!nsRefValid) {
            if (!invertMatrixQ32(*input, nextInvRef)) {
                ++denied;
                return ApplyStatus::Unsupported;
            }
            nextRef = *input;
            capturedRef = true;
        }

        Matrix nextNsRel = kUnityMatrix;
        if (!capturedRef && !isUnityMatrix(*input) &&
            memcmp(input, &nextRef, sizeof(nextRef)) != 0) {
            if (!combineMatrix(*input, nextInvRef, nextNsRel)) {
                ++denied;
                return ApplyStatus::Unsupported;
            }
        }
        encodePccRegs(AffineMatrix{nextNsRel, {0, 0, 0}}, testRegs);
        if (isAllZeroPccOutput(testRegs)) {
            ++nsBlankCalls;
            ++denied;
            return ApplyStatus::NoOp;
        }

        AffineMatrix nextComposed{};
        if (!combineAffine(axState, nextNsRel, nextComposed)) {
            ++denied;
            return ApplyStatus::Unsupported;
        }
        encodePccRegs(nextComposed, testRegs);
        if (isAllZeroPccOutput(testRegs)) {
            ++nsBlankCalls;
            ++denied;
            return ApplyStatus::NoOp;
        }
        lastNsRawDiag[0] = encodeS315(input->q[0]);
        lastNsRawDiag[1] = encodeS315(input->q[4]);
        lastNsRawDiag[2] = encodeS315(input->q[8]);
        lastNsRawOffDiag = hasMatrixOffDiag(*input);
        if (capturedRef) {
            nsRef = nextRef;
            nsInvRef = nextInvRef;
            nsRefValid = true;
        }
        nsRel = nextNsRel;
        composed = nextComposed;
        updateComposedDiag();
        outComposed = composed;
        return ApplyStatus::Ok;
    }

    template <typename DpuBus, typename SleepMs>
    ApplyStatus commitComposed(DpuBus &dpu, SleepMs sleepMs, const AffineMatrix &next) {
        if (faultLatched) return ApplyStatus::FaultLatched;
        uint32_t regs[kPccRegCount]{};
        encodePccRegs(next, regs);
        const bool usePcc = (regs[0] & kPccEnBit) != 0U;
        if (usePcc && isAllZeroPccOutput(regs)) {
            ++denied;
            return ApplyStatus::Unsupported;
        }

        if (!dirty && ((!usePcc && !active) ||
                       (usePcc && active && memcmp(regs, appliedRegs, sizeof(regs)) == 0))) {
            applied = next;
            return ApplyStatus::NoOp;
        }
        if (!topologyMatches(dpu)) {
            dirty = true;
            return ApplyStatus::NotReady;
        }
        if (!waitPccSubFlushIdle(dpu, sleepMs, false)) {
            dirty = true;
            recordHwFault();
            return ApplyStatus::Timeout;
        }
        const uint32_t flPre = dpu.read(kCtl0Base + kCtlFlushOff);
        if (flPre == UINT32_MAX) {
            dirty = true;
            return ApplyStatus::NotReady;
        }
        const bool bit29Resident = (flPre & kCtlFlushDsppBit) != 0U;
        lastBit29Resident = bit29Resident;
        if (!ensureSaved(dpu)) {
            dirty = true;
            return ApplyStatus::NotReady;
        }

        for (unsigned i = 0U; i < kDsppCount; ++i) {
            const uint32_t b = dsppPccBase(i);
            if (usePcc) {
                for (unsigned n = 1U; n < kPccRegCount; ++n)
                    dpu.write(b + n * 4U, regs[n]);
                dpu.write(b, kPccEnBit);
            } else {
                for (unsigned n = 1U; n < kPccRegCount; ++n)
                    dpu.write(b + n * 4U, originalPcc[i][n]);
                dpu.write(b, originalPcc[i][0]);
            }
        }
        dpu.barrier();
        for (unsigned i = 0U; i < kDsppCount; ++i)
            dpu.write(ctlDsppFlushReg(i), kDsppFlushPccBit);
        dpu.barrier();
        dpu.write(kCtl0Base + kCtlFlushOff, kCtlFlushDsppBit);
        dpu.barrier();

        if (!waitPccSubFlushIdle(dpu, sleepMs, !bit29Resident)) {
            dirty = true;
            recordHwFault();
            return ApplyStatus::Timeout;
        }
        for (unsigned i = 0U; i < kDsppCount; ++i) {
            const uint32_t b = dsppPccBase(i);
            const uint32_t expectedOp = usePcc ? kPccEnBit : (originalPcc[i][0] & kPccEnBit);
            const uint32_t gotOp = dpu.read(b);
            if (gotOp == UINT32_MAX || (gotOp & kPccEnBit) != expectedOp) {
                ++readbackErrors;
                dirty = true;
                recordHwFault();
                return ApplyStatus::ReadbackError;
            }
            for (unsigned n = 1U; n < kPccLinearEnd; ++n) {
                const uint32_t expectedReg =
                    (usePcc ? regs[n] : originalPcc[i][n]) & kPccCoeffMask;
                const uint32_t gotReg = dpu.read(b + n * 4U);
                if (gotReg == UINT32_MAX || (gotReg & kPccCoeffMask) != expectedReg) {
                    ++readbackErrors;
                    dirty = true;
                    recordHwFault();
                    return ApplyStatus::ReadbackError;
                }
            }
        }

        applied = next;
        memcpy(appliedRegs, regs, sizeof(appliedRegs));
        active = usePcc;
        dirty = false;
        consecutiveFaults = 0U;
        ++flushed;
        return ApplyStatus::Ok;
    }

    // Apply SwapMatrix (slot 343, or nullptr -> unity AX) composed with Night Shift.
    template <typename DpuBus, typename SleepMs>
    ApplyStatus apply(DpuBus &dpu, SleepMs sleepMs, const SwapMatrix *input,
                      uint32_t function, uint32_t index) {
        AffineMatrix next = kUnityAffine;
        const ApplyStatus parsed = parseAndRecord(input, function, index, next);
        if (parsed != ApplyStatus::Ok) return parsed;
        return commitComposed(dpu, sleepMs, next);
    }

    // Apply DisplayMatrix (slot 309, Night Shift loc=9) composed with Accessibility.
    template <typename DpuBus, typename SleepMs>
    ApplyStatus applyDisplayMatrix(DpuBus &dpu, SleepMs sleepMs, uint32_t location,
                                   const Matrix *input) {
        AffineMatrix next = kUnityAffine;
        const ApplyStatus parsed = parseDisplayMatrix(location, input, next);
        if (parsed != ApplyStatus::Ok) return parsed;
        return commitComposed(dpu, sleepMs, next);
    }
};

} // namespace gaokun::dpu_pcc
