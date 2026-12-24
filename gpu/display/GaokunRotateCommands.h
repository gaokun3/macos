// SPDX-License-Identifier: BSD-2-Clause-Patent
// Same AIR, A690 compiler reflection, PM4 and descriptor checks in both clients.
#pragma once
#if GK3_NM_KERNEL
#include "nm14/GaokunA690ComputePm4.h"
#include "nm14/NativeHalfCodes.h"
#else
#include "../nativemetal/GaokunA690ComputePm4.h"
#include "NativeHalfCodes.h"
#endif

namespace gaokun::rotate {
namespace {
using namespace gaokun::a690;
using namespace gaokun::a690::compute;
constexpr uint32_t width = 2560, height = 1600, page = 16384, lutBytes = 65536 * 4;
constexpr uint32_t rgbHalf = 0x52476841, bgra = 0x42475241;
struct Program {
    ComputeShaderMeta meta;
    const uint32_t *code;
    uint32_t words, fetchWords, immediates[8];
};
#if GK3_NM_KERNEL
#include "nm14/GaokunRotateIR3.inc"
#include "nm14/GaokunPackedIR3.inc"
#include "nm14/GaokunPackedTiledIR3.inc"
#include "nm14/GaokunPackedBgraIR3.inc"
#else
#include "GaokunRotateIR3.inc"
#endif

// Keep commands, code and descriptors in one read-only import. The only
// writable mappings are a separate completion page and the destination.
struct Commands {
    uint32_t ib[256], code[256], table[3*kDescriptorDwords];
};
// The command allocation is page aligned. The staging object itself need not be.
static_assert(sizeof(Commands) <= page && !(offsetof(Commands,code)%128) &&
              !(offsetof(Commands,table)%64));
struct Job {
    bool half;
    uint32_t scale, srcPitch, dstPitch;
    uint64_t src, dst, lut, code, descriptors, marker;
};

inline uint32_t encode(const Job &j, Commands &cmd, uint32_t serial, bool packed=false) {
    const Program *program = j.half ? &halfProgram : &bgraProgram;
    bool tiled = false;
#if GK3_NM_KERNEL
    if (packed) {
        if (j.scale!=1 || j.dstPitch!=height*2 || j.srcPitch!=width*(j.half?8:4)) return 0;
        // LDS 16x16 tiled, LUT-free RGhA (fb-half=2 kEncoded) -> RGB565 kernel:
        // 0-bit error across all 65,536 FP16 + 4,096,000 pixels, ldib=2, stib=1, lds=544B.
        // BGRA uses the same group geometry and packed destination, with 32-bit source loads.
        program=j.half ? &packedTiledProgram : &packedBgraProgram;
        tiled=true;
    }
#else
    if (packed) return 0;
#endif
    const auto &p=*program;
    const uint32_t cols=packed ? height/2 : height;
    const uint32_t pixel = j.half ? 8 : 4;
    const uint32_t expectedUavs = tiled ? 2u : (j.half ? 3u : 2u);
    if (!serial || (j.scale != 1 && j.scale != 2) ||
        j.srcPitch < width*j.scale*pixel || j.srcPitch%pixel ||
        j.srcPitch > kA690MaxSsboBytes/(height*j.scale) ||
        j.dstPitch < cols*4 || j.dstPitch%4 || j.dstPitch > kA690MaxSsboBytes/width ||
        p.words > sizeof(cmd.code)/4 || !p.fetchWords || p.fetchWords > p.words ||
        p.meta.numUavs != expectedUavs) return 0;
    const SsboBuffer ssbo[] = {{j.src, j.srcPitch*height*j.scale},
                                {j.dst, j.dstPitch*width}, {j.lut, lutBytes}};
    cmd = {};
    if (packSsboDescriptorArray(cmd.table, 3*kDescriptorDwords, ssbo, p.meta.numUavs)
        != TargetError::Ok) return 0;
    __builtin_memcpy(cmd.code, p.code, p.words*4);
    uint32_t constants[32] = {cols, j.scale, j.srcPitch/4*j.scale, j.dstPitch/4};
    __builtin_memcpy(constants+16, p.immediates, sizeof(p.immediates));
    const uint32_t gx = tiled ? (cols/8) : (cols/16);
    const uint32_t gy = tiled ? (width/16) : (width/8);
    ComputeSubmission s{};
    s.shader=p.meta; s.shaderCode=cmd.code; s.shaderDwords=p.fetchWords;
    s.shaderIova=j.code; s.descriptorTableIova=j.descriptors;
    s.ssbos=ssbo; s.ssboCount=p.meta.numUavs;
    s.constantDwords=constants; s.constantCountDwords=32;
    s.groupsX=gx; s.groupsY=gy;
    s.fenceIova=j.marker; s.fenceValue=serial;
    size_t n=0;
    if (emitA690ComputeSubmission(s,cmd.ib,256,&n)!=TargetError::Ok ||
        !n || n>256 || cmd.ib[n-1]!=serial) return 0;
    const auto v=verifyA690ComputeStream(cmd.ib,n);
    if (v.error!=TargetError::Ok || v.globalX!=gx*16 || v.globalY!=gy*8 ||
        v.globalZ!=1 || v.numUavs!=p.meta.numUavs || v.fenceIova!=j.marker ||
        v.fenceValue!=serial || v.shaderIova!=j.code ||
        v.descriptorTableIova!=j.descriptors) return 0;
    return uint32_t(n);
}

} // namespace
} // namespace gaokun::rotate
