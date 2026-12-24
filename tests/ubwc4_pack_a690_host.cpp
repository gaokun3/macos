// SPDX-License-Identifier: BSD-2-Clause-Patent
// End-to-end A690 AIR->NIR->IR3 compiler + PM4 validator + 4,096,000-pixel Mesa fd6 & DPU8 Dual-VIG
// differential test for @gaokun_pack_ubwc4_bgra8 and @gaokun_pack_ubwc4_half.
#include <algorithm>
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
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

#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/mtlb_parser.hpp"
#include "GaokunUbwc4PackAir.inc"
#include "NativeHalfCodes.h"
#include "../gpu/display/GaokunUbwc4Commands.h"
#include "../board/gaokun3/display/GaokunDpuUbwcRot.h"
#include "../gpu/native/GaokunUbwcTrial.h"

namespace {

using namespace gaokun;
using namespace gaokun::a690;
using namespace gaokun::a690::compute;

constexpr uint32_t kWidth      = 2560U;
constexpr uint32_t kHeight     = 1600U;

unsigned instructionWords(const uint32_t *code, unsigned words, unsigned blocks) {
    if (!words || (words & 1U) || !blocks || blocks > 0xffffU) return 0U;
    while (words >= 2U && !code[words - 1U] && !code[words - 2U]) words -= 2U;
    return (words && (words + 31U) / 32U == blocks) ? words : 0U;
}

// Convert 8-bit sRGB component [0..255] to exact IEEE-754 binary16 float in [0.0, 1.0].
uint16_t u8ToFp16Exact(uint8_t c) {
    if (c == 0U) return 0x0000U;
    if (c == 255U) return 0x3c00U;
    const float f = float(c) / 255.0f;
    uint32_t bits = 0U;
    std::memcpy(&bits, &f, sizeof(bits));
    const int32_t exp32 = int32_t((bits >> 23) & 0xffU) - 127;
    const uint32_t mant32 = bits & 0x7fffffU;
    const int32_t exp16 = exp32 + 15;
    if (exp16 <= 0) {
        const uint32_t shift = uint32_t(14 - exp16);
        return uint16_t(((mant32 | 0x800000U) + (1U << (shift - 1U))) >> shift);
    }
    return uint16_t((uint32_t(exp16) << 10) | ((mant32 + 0x1000U) >> 13));
}

float fp16ToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000U) << 16;
    const uint32_t exp  = (h >> 10) & 0x1fU;
    const uint32_t mant = h & 0x3ffU;
    uint32_t bits = 0U;
    if (exp == 0U) {
        if (mant == 0U) bits = sign;
        else {
            uint32_t m = mant;
            int32_t e = -14;
            while ((m & 0x400U) == 0U) { m <<= 1; --e; }
            m &= 0x3ffU;
            bits = sign | (uint32_t(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31U) {
        bits = sign | 0x7f800000U | (mant << 13);
    } else {
        bits = sign | ((exp + 112U) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

uint32_t shaderFp16ToU8(uint32_t bits) {
    if ((bits & 0x8000U) != 0U || bits > 0x7c00U) return 0U;
    if (bits >= 0x3c00U) return 255U;
    return uint32_t(std::floor(fp16ToFloat(uint16_t(bits)) * 255.0f + 0.5f));
}

using Coord=uint32_t __attribute__((ext_vector_type(2)));
extern "C" void gaokun_pack_ubwc4_bgra8(const uint32_t *,uint32_t *,const uint32_t *,Coord,Coord);
extern "C" void gaokun_pack_ubwc4_half(const uint32_t *,uint32_t *,const uint32_t *,Coord,Coord);
void executeAir(bool halfFloat,const uint32_t *src,uint32_t *dst,const uint32_t (&p)[4],
                unsigned rows=kHeight) {
    const auto shader=halfFloat ? gaokun_pack_ubwc4_half : gaokun_pack_ubwc4_bgra8;
    alignas(16) uint32_t constants[]={p[0],p[1],p[2],p[3]};
    for (unsigned by=0;by<rows/4;by++)
        for (unsigned bx=0;bx<kWidth/16;bx++)
            for (unsigned ly=0;ly<4;ly++)
                for (unsigned lx=0;lx<16;lx++)
                    shader(src,dst,constants,Coord{bx,by},Coord{lx,ly});
}

struct CompiledEntry {
    std::vector<uint32_t> code;
    ubwc4_pack::Program   prog{};
};

void compileAndVerifyKernel(NmAirCompiler *compiler, const char *fnName,
                            bool halfFloat, CompiledEntry &out) {
    NmAirCompileRequest req{};
    std::string err;
    assert(nm::air::unwrap_bitcode(gkUbwc4PackAir, sizeof(gkUbwc4PackAir),
                                   req.bitcode_bytes, req.bitcode_size, err));
    req.function_name = fnName;
    req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_SINGLE_SAMPLE | NM_AIR_FLAG_CAPTURE_DISASM;
    req.local_size_override[0] = 16U;
    req.local_size_override[1] = 4U;
    req.local_size_override[2] = 1U;

    NmAirCompiledShader sh{};
    const NmAirStatus st = nm_air_compile(compiler, &req, &sh);
    assert(st == NM_AIR_OK);

    const auto &r = sh.reflection;
    assert(sh.disasm_utf8 && sh.disasm_bytes);
    const std::string isa(sh.disasm_utf8, sh.disasm_bytes);
    assert(isa.find("offset:         c0.x") != std::string::npos);
    assert(r.constlen_vec4s == 8U && r.imm_const_offset_vec4 == 4U && r.imm_word_count);
    std::fprintf(stderr,
                 "A690 %s: IR3=%uB (%u dw, %u blk) full=%d half=%d dbl=%d lds=%uB pvt=%uB "
                 "uavs=%u constVec4=%u imm=%u/%u br=%u\n",
                 fnName, r.binary_bytes, r.sizedwords, r.instrlen_blocks,
                 r.max_full_reg, r.max_half_reg,
                 int(bool(r.flags & NM_AIR_REFL_DOUBLE_THREADSIZE)),
                 r.shared_size_bytes, r.pvtmem_size_bytes, r.num_uavs,
                 r.constlen_vec4s, r.imm_const_offset_vec4, r.imm_word_count, r.branchstack);

    // Hard A690 safety invariants: zero LDS, zero pvtmem, zero preamble/UBO3 (#33169), 2 UAVs.
    assert(r.chip_id == kChipIdA690 && r.stage == NM_AIR_STAGE_COMPUTE);
    assert(r.local_size[0] == 16U && r.local_size[1] == 4U && r.local_size[2] == 1U);
    assert(!(r.flags & (NM_AIR_REFL_USES_BINDLESS | NM_AIR_REFL_EARLY_PREAMBLE)));
    assert(r.constant_data_size == 0U && r.num_samp == 0U);
    assert(r.shared_size_bytes == 0U && r.pvtmem_size_bytes == 0U);
    assert(r.num_uavs == 2U);
    assert(isa.find("ldc.") == std::string::npos && isa.find("shps ") == std::string::npos);
    assert(isa.find("\nbar") == std::string::npos && isa.find(")bar") == std::string::npos);
    assert(isa.find("ldib.") != std::string::npos && isa.find("stib.") != std::string::npos);

    out.code.resize(r.binary_bytes / 4U);
    std::memcpy(out.code.data(), sh.ir3_bytes, r.binary_bytes);

    out.prog.meta = {
        r.constlen_vec4s, r.instrlen_blocks, r.max_full_reg, r.max_half_reg,
        bool(r.flags & NM_AIR_REFL_DOUBLE_THREADSIZE),
        bool(r.flags & NM_AIR_REFL_MERGED_REGS),
        false, r.branchstack, r.num_samp, r.num_uavs,
        16U, 4U, 1U, r.cs_local_id_regid, r.cs_wgid_constid,
        r.shared_size_bytes, r.pvtmem_size_bytes,
    };
    out.prog.code          = out.code.data();
    out.prog.words         = uint32_t(out.code.size());
    out.prog.fetchWords    = instructionWords(out.prog.code, r.sizedwords, r.instrlen_blocks);
    out.prog.immOffsetVec4 = r.imm_const_offset_vec4;
    out.prog.immWords      = r.imm_word_count;
    assert(out.prog.fetchWords != 0U && out.prog.immWords <= 8U);
    if (r.imm_word_count) {
        std::memcpy(out.prog.immediates, r.imm_words, r.imm_word_count * 4U);
    }

    // Verify PM4 indirect buffer encoding & stream verification for both HBB 15 and HBB 16.
    for (uint8_t hbb : {uint8_t(15), uint8_t(16)}) {
        ubwc4_pack::Commands cmd{};
        const ubwc4_pack::Job job{
            halfFloat, kWidth, kHeight, kWidth * (halfFloat ? 8U : 4U), hbb,
            0x30000000ULL, 0x90000000ULL, 0x20000200ULL, 0x20000600ULL, 0x20004000ULL,
        };
        const uint32_t ibWords = ubwc4_pack::encode(job, out.prog, cmd, 42U);
        assert(ibWords > 0U && ibWords <= 256U);
        auto bad=out.prog;
        bad.immOffsetVec4=0x40000004U;
        assert(!ubwc4_pack::encode(job,bad,cmd,42U));
        bad=out.prog;
        bad.meta.constLenVec4=4;
        assert(!ubwc4_pack::encode(job,bad,cmd,42U));
    }

    nm_air_shader_free(&sh);
}

void writeGeneratedHeader(FILE *out, const CompiledEntry &bgra, const CompiledEntry &half) {
    std::fprintf(out, "// Auto-generated by tools/ubwc4_pack_a690.py (A690 Zero-Rotation UBWC4 RGB32)\n");
    auto emitOne = [&](const char *prefix, const CompiledEntry &e) {
        const auto &m = e.prog.meta;
        std::fprintf(out, "constexpr uint32_t %sCode[] = {", prefix);
        for (uint32_t w : e.code) std::fprintf(out, "0x%08xu,", w);
        std::fprintf(out, "};\nconstexpr gaokun::ubwc4_pack::Program %sProgram = {{", prefix);
        std::fprintf(out, "%u,%u,%d,%d,%d,%d,%d,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u},",
                     m.constLenVec4, m.instrLen, m.maxReg, m.maxHalfReg,
                     int(m.doubleThreadsize), int(m.mergedRegs), int(m.earlyPreamble),
                     m.branchstackHw, m.numSamp, m.numUavs,
                     m.localX, m.localY, m.localZ, m.localIdRegId, m.workgroupIdRegId,
                     m.sharedSizeBytes, m.pvtmemSizeBytes);
        std::fprintf(out, "%sCode,%u,%u,%u,%u,{",
                     prefix, e.prog.words, e.prog.fetchWords,
                     e.prog.immOffsetVec4, e.prog.immWords);
        for (unsigned i = 0U; i < 8U; ++i) std::fprintf(out, "0x%08xu,", e.prog.immediates[i]);
        std::fprintf(out, "}};\n");
    };
    emitOne("ubwc4Bgra8", bgra);
    emitOne("ubwc4Half",  half);
}

} // namespace

int main(int argc, char **argv) {
    assert(argc == 1 || argc == 2);
    struct fd_dev_id devId{};
    devId.chip_id = kChipIdA690;
    const struct fd_dev_info *a690Info = fd_dev_info_raw(&devId);
    assert(a690Info != nullptr && a690Info->chip == 6);

    // 1. Exhaustive FP16 -> U8 parity across all 65,536 binary16 bit patterns.
    for (uint32_t b = 0U; b < 65536U; ++b) {
        assert(shaderFp16ToU8(b) == native_half::code(uint16_t(b), true));
    }

    // 2. Compile BOTH @gaokun_pack_ubwc4_bgra8 & @gaokun_pack_ubwc4_half for real A690 (0x06090000).
    NmAirCompiler *compiler = nullptr;
    assert(nm_air_compiler_create(kChipIdA690, &compiler) == NM_AIR_OK && compiler);
    CompiledEntry bgraEntry{}, halfEntry{};
    compileAndVerifyKernel(compiler, "gaokun_pack_ubwc4_bgra8", false, bgraEntry);
    compileAndVerifyKernel(compiler, "gaokun_pack_ubwc4_half",  true,  halfEntry);
    nm_air_compiler_destroy(compiler);

    // 3. Full 2560x1600 (4,096,000 pixels, 16,461,824 B) 0-byte differential against real Mesa
    //    fdl6_memcpy_linear_to_tiled across all 4 combinations: {BGRA8, RGhA} x {HBB=15, HBB=16}!
    const auto gl = ubwc4::kGaokunLandscapeLayout;
    std::vector<uint32_t> srcBgra(size_t(kWidth) * kHeight);
    std::vector<uint32_t> srcHalf(size_t(kWidth) * kHeight * 2U);
    for (uint32_t y = 0U; y < kHeight; ++y) {
        for (uint32_t x = 0U; x < kWidth; ++x) {
            const uint32_t bgra = ubwc4::canaryPixelBgra(x, y, kWidth, kHeight);
            srcBgra[size_t(y) * kWidth + x] = bgra;
            const uint8_t b = uint8_t(bgra & 0xffU);
            const uint8_t g = uint8_t((bgra >> 8) & 0xffU);
            const uint8_t r = uint8_t((bgra >> 16) & 0xffU);
            const uint8_t a = uint8_t((bgra >> 24) & 0xffU);
            const size_t hi = (size_t(y) * kWidth + x) * 2U;
            srcHalf[hi]      = uint32_t(u8ToFp16Exact(r)) | (uint32_t(u8ToFp16Exact(g)) << 16);
            srcHalf[hi + 1U] = uint32_t(u8ToFp16Exact(b)) | (uint32_t(u8ToFp16Exact(a)) << 16);
        }
    }

    struct fdl_layout ml{};
    struct fdl_image_params mp{};
    mp.format = PIPE_FORMAT_R8G8B8A8_UNORM;
    mp.nr_samples = 1U;
    mp.width0 = kWidth;
    mp.height0 = kHeight;
    mp.depth0 = 1U;
    mp.mip_levels = 1U;
    mp.array_size = 1U;
    mp.tile_mode = TILE6_3;
    mp.ubwc = true;
    assert(fdl6_layout_image(&ml, a690Info, &mp, nullptr));

    {
        using namespace ubwc_trial;
        struct fdl_layout compact{};
        auto spec=mp;
        spec.height0=rows;
        assert(fdl6_layout_image(&compact,a690Info,&spec,nullptr));
        struct fdl_ubwc_config mc{};
        mc.highest_bank_bit=15;
        mc.bank_swizzle_levels=6;
        mc.macrotile_mode=FDL_MACROTILE_8_CHANNEL;
        ubwc4_pack::Commands cmd{};
        for(unsigned i=0;i<2;i++) {
            auto run=[&](uint64_t target) {
                return ubwc_trial::encode(i,target,0x30000000,0x80004000,0x80400000,40,halfEntry.prog,cmd);
            };
            assert(run(packed::gpu(i)) && !run(packed::gpu(i^1)) && !run(packed::plane(i)));
        }
        std::vector<uint32_t> gop(2*packed::bytes/4,0xcab00d1eU);
        auto *back=gop.data()+packed::bytes/4;
        ubwc_trial::prepare(back);
        auto *bo=back+guardWords;
        uint32_t params[]={pitch*2/4,trialLayout.pixelOffset/4,40*1024,4};
        executeAir(true,srcHalf.data()+crop*kWidth*2,bo,params,rows);
        std::vector<uint32_t> linear(kWidth*rows);
        fdl6_memcpy_tiled_to_linear(0,0,kWidth,rows,reinterpret_cast<char *>(linear.data()),
            reinterpret_cast<const char *>(bo)+trialLayout.pixelOffset,&compact,0,kWidth*4,&mc);
        for(unsigned y=0;y<rows;y++)for(unsigned x=0;x<kWidth;x++)
            assert(ubwc4::ubwcAbgrToBgra(linear[y*kWidth+x])==srcBgra[(y*2+crop)*kWidth+x]);
        for(unsigned i=0;i<packed::bytes/4;i++)assert(gop[i]==0xcab00d1eU);
        uint32_t expected[samples]{};
        for(unsigned i=0;i<samples;i++)expected[i]=linear[sampleY(i)*kWidth+sampleX(i)];
        assert(!verify(back,expected));
        back[pixelWord(28)]^=1;
        assert(verify(back,expected)==23);
        bo[0]^=1;
        assert(verify(back,expected)==22);
        back[endWord]^=1;
        assert(verify(back,expected)==21);
        std::puts("PASS DUBT A690 AIR -> Mesa, 1966080 pixels, both aliases and guards");
    }

    std::vector<uint8_t> refBo(gl.totalBytes4K, 0U);
    std::vector<uint32_t> gpuBoWords(gl.totalBytes4K / 4U, 0U);
    std::vector<uint32_t> untiledAbgr(size_t(kWidth) * kHeight, 0U);

    for (uint8_t hbb : {uint8_t(15), uint8_t(16)}) {
        const ubwc4::Config gc{hbb, 0x6U, true, true};
        assert(ubwc4::packLinearBgraToUbwcBo(
            srcBgra.data(), kWidth * 4U, refBo.data(), uint32_t(refBo.size()), gl, gc));

        struct fdl_ubwc_config mc{};
        mc.highest_bank_bit = hbb;
        mc.bank_swizzle_levels = 0x6U;
        mc.macrotile_mode = FDL_MACROTILE_8_CHANNEL;

        for (bool half : {false, true}) {
            std::fill(gpuBoWords.begin(), gpuBoWords.end(), 0U);
            // Pre-init flag padding columns (bx=160..191) to 0x1F, intentionally zeroing active
            // columns (bx=0..159) first to prove the shader itself refreshes all 16,000 active dwords!
            ubwc4::initUncompressedFlagPlane(reinterpret_cast<uint8_t *>(gpuBoWords.data()), gl);
            for (uint32_t by = 0U; by < kHeight / 4U; ++by) {
                for (uint32_t dw = 0U; dw < (kWidth / 16U) / 4U; ++dw) {
                    gpuBoWords[by * (gl.flagPitch / 4U) + dw] = 0U;
                }
            }

            ubwc4::SurfaceLayout checkL{};
            uint32_t params[4]{};
            const ubwc4_pack::Job job{
                half, kWidth, kHeight, kWidth * (half ? 8U : 4U), hbb,
                0x30000000ULL, 0x90000000ULL, 0x20000200ULL, 0x20000600ULL, 0x20004000ULL,
            };
            assert(ubwc4_pack::buildShaderConstants(job, checkL, params));

            executeAir(half, half ? srcHalf.data() : srcBgra.data(),
                                        gpuBoWords.data(), params);

            // 0-byte difference across the ENTIRE 16,461,824-byte BO (76 KiB 0x1F flags + 16,000 KiB pixels)!
            assert(std::memcmp(gpuBoWords.data(), refBo.data(), gl.totalBytes4K) == 0);

            // Untile with real upstream Mesa fdl6_memcpy_tiled_to_linear and verify every pixel!
            std::fill(untiledAbgr.begin(), untiledAbgr.end(), 0U);
            fdl6_memcpy_tiled_to_linear(
                0U, 0U, kWidth, kHeight,
                reinterpret_cast<char *>(untiledAbgr.data()),
                reinterpret_cast<const char *>(gpuBoWords.data()) + gl.pixelOffset,
                &ml, 0U, kWidth * 4U, &mc);
            for (size_t i = 0U; i < srcBgra.size(); ++i) {
                assert(ubwc4::ubwcAbgrToBgra(untiledAbgr[i]) == srcBgra[i]);
            }
        }
    }

    if (argc == 2) {
        FILE *f = std::fopen(argv[1], "w");
        assert(f != nullptr);
        writeGeneratedHeader(f, bgraEntry, halfEntry);
        assert(!std::ferror(f) && std::fclose(f) == 0);
    }

    std::puts("PASS ubwc4_pack_a690_host: real A690 IR3 (BGRA8 & RGhA, 0 LDS/bar/LUT) + PM4 + "
              "0-byte 16.46 MB Mesa fd6 differential across HBB 15 & 16");
    return 0;
}
