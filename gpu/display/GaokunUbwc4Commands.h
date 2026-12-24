// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunUbwc4Commands.h: Freestanding Adreno 690 PM4 compute command encoder & verifier
// for @gaokun_pack_ubwc4_bgra8 and @gaokun_pack_ubwc4_half (zero-rotation, zero-LDS,
// LUT-free UBWC 4.0 ABGR8888/XBGR8888 macrotile + 0x1F flag-plane packers).
#pragma once
#include "GaokunUbwc4Layout.h"
#if GK3_NM_KERNEL
#include "nm14/GaokunA690ComputePm4.h"
#else
#include "../nativemetal/GaokunA690ComputePm4.h"
#endif

namespace gaokun::ubwc4_pack {

using namespace gaokun::a690;
using namespace gaokun::a690::compute;

constexpr uint32_t kPageBytes = 16384U;

struct Program {
    ComputeShaderMeta meta;
    const uint32_t   *code;
    uint32_t          words;
    uint32_t          fetchWords;
    uint32_t          immOffsetVec4;
    uint32_t          immWords;
    uint32_t          immediates[8];
};

// Keep IB, IR3 machine code, and 2-SSBO descriptor table inside a single 16 KiB RO page.
struct Commands {
    uint32_t ib[256];
    uint32_t code[256];
    uint32_t table[2 * kDescriptorDwords];
};
static_assert(sizeof(Commands) <= kPageBytes &&
              (offsetof(Commands, code) % 128U) == 0U &&
              (offsetof(Commands, table) % 64U) == 0U,
              "UBWC4 A690 command staging must satisfy 128B/64B hardware alignment");

struct Job {
    bool     halfFloat;       // false = 32-bit BGRA8, true = 64-bit RGhA FP16
    uint32_t width;           // e.g. 2560 (multiple of 16)
    uint32_t height;          // e.g. 1600 (multiple of 16)
    uint32_t srcPitchBytes;   // >= width * (halfFloat ? 8 : 4)
    uint8_t  highestBankBit;  // 15 or 16 (must match live MDSS_UBWC_STATIC)
    uint64_t srcIova;         // Read-only compositor surface IOVA
    uint64_t dstBoIova;       // Read-write UBWC4 BO base IOVA (flag @ +0, pixels @ +pixelOffset)
    uint64_t codeIova;        // base + offsetof(Commands, code)
    uint64_t descriptorsIova; // base + offsetof(Commands, table)
    uint64_t markerIova;      // Separate 16 KiB RW fence page
};

// Pack p[0..3] uint4 uniform constants shared by @gaokun_pack_ubwc4_bgra8 & @gaokun_pack_ubwc4_half.
constexpr bool buildShaderConstants(const Job &j, ubwc4::SurfaceLayout &outLayout,
                                    uint32_t (&outParams)[4]) {
    if (j.width != 2560U || !j.height || j.height > 1600U || (j.height % 16U) != 0U) return false;
    const ubwc4::Config cfg{j.highestBankBit, ubwc4::kUbwc4DefaultSwizzle, true, true};
    if (!cfg.valid() || j.highestBankBit < 15U) return false;
    outLayout = ubwc4::computeRgb32Layout(j.width, j.height);
    if (!outLayout.valid) return false;

    const uint32_t srcBpp = j.halfFloat ? 8U : 4U;
    if (j.srcPitchBytes < j.width * srcBpp || (j.srcPitchBytes % srcBpp) != 0U ||
        uint64_t(j.srcPitchBytes) * j.height > kA690MaxSsboBytes ||
        outLayout.totalBytes4K > kA690MaxSsboBytes) {
        return false;
    }

    const uint32_t flagPitchDwords = outLayout.flagPitch / 4U;
    const uint32_t bankMaskBlock   = ubwc4::macrotileBankMask(outLayout.macrotileStride, cfg) << 2;
    if (flagPitchDwords != 48U || bankMaskBlock != (j.highestBankBit == 15U ? 4U : 0U)) {
        return false;
    }

    outParams[0] = j.srcPitchBytes / 4U;
    outParams[1] = outLayout.pixelOffset / 4U;
    outParams[2] = outLayout.macrotileStride * 1024U; // 4096 B / 4 B
    outParams[3] = bankMaskBlock;
    return true;
}

inline uint32_t encode(const Job &j, const Program &p, Commands &cmd, uint32_t serial) {
    ubwc4::SurfaceLayout L{};
    uint32_t params[4]{};
    if (!serial || !p.code || !p.words || p.words > sizeof(cmd.code) / 4U ||
        !p.fetchWords || p.fetchWords > p.words || p.meta.numUavs != 2U ||
        p.meta.localX != 16U || p.meta.localY != 4U || p.meta.localZ != 1U ||
        p.meta.sharedSizeBytes != 0U || p.meta.pvtmemSizeBytes != 0U ||
        p.meta.constLenVec4 != 8U || p.immOffsetVec4 != 4U ||
        !p.immWords || p.immWords > 8U ||
        !buildShaderConstants(j, L, params)) {
        return 0U;
    }

    const SsboBuffer ssbos[2] = {
        {j.srcIova,   j.srcPitchBytes * j.height},
        {j.dstBoIova, L.totalBytes4K},
    };
    cmd = {};
    if (packSsboDescriptorArray(cmd.table, 2U * kDescriptorDwords, ssbos, 2U) != TargetError::Ok) {
        return 0U;
    }
    __builtin_memcpy(cmd.code, p.code, p.words * 4U);

    uint32_t constants[32]{};
    __builtin_memcpy(constants, params, sizeof(params));
    __builtin_memcpy(constants + 4U * p.immOffsetVec4, p.immediates, p.immWords * 4U);

    const uint32_t gx = j.width / 16U;
    const uint32_t gy = j.height / 4U;
    const uint32_t constDwords = p.meta.constLenVec4 * 4U;

    ComputeSubmission s{};
    s.shader              = p.meta;
    s.shaderCode          = cmd.code;
    s.shaderDwords        = p.fetchWords;
    s.shaderIova          = j.codeIova;
    s.descriptorTableIova = j.descriptorsIova;
    s.ssbos               = ssbos;
    s.ssboCount           = 2U;
    s.constantDwords      = constants;
    s.constantCountDwords = constDwords;
    s.groupsX             = gx;
    s.groupsY             = gy;
    s.fenceIova           = j.markerIova;
    s.fenceValue          = serial;

    size_t n = 0U;
    if (emitA690ComputeSubmission(s, cmd.ib, 256U, &n) != TargetError::Ok ||
        n == 0U || n > 256U || cmd.ib[n - 1U] != serial) {
        return 0U;
    }
    const auto v = verifyA690ComputeStream(cmd.ib, n);
    if (v.error != TargetError::Ok || v.globalX != j.width || v.globalY != j.height ||
        v.globalZ != 1U || v.numUavs != 2U || v.fenceIova != j.markerIova ||
        v.fenceValue != serial || v.shaderIova != j.codeIova ||
        v.descriptorTableIova != j.descriptorsIova) {
        return 0U;
    }
    return uint32_t(n);
}

} // namespace gaokun::ubwc4_pack
