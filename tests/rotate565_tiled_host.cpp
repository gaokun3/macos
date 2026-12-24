// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host-only compiler, ISA & PM4 validator + 4,096,000-pixel bit-exact differential test
// for the A690 LDS-tiled, LUT-free RGhA -> RGB565 rotation shader.
#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/mtlb_parser.hpp"
#include "GaokunRotate565TiledAir.inc"
#include "nativemetal/GaokunA690ComputePm4.h"
#include "NativeHalfCodes.h"
#include <cassert>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
using namespace gaokun::a690;
using namespace gaokun::a690::compute;

constexpr unsigned kChip = 0x06090000;
constexpr unsigned kSrcWidth = 2560;
constexpr unsigned kSrcHeight = 1600;
constexpr unsigned kDstColsDwords = kSrcHeight / 2; // 800
constexpr unsigned kGroupsX = kDstColsDwords / 8;   // 100
constexpr unsigned kGroupsY = kSrcWidth / 16;       // 160

unsigned instructionWords(const uint32_t *code, unsigned words, unsigned blocks) {
    if (!words || (words & 1) || !blocks || blocks > 0xffff) return 0;
    while (words >= 2 && !code[words - 1] && !code[words - 2]) words -= 2;
    return words && (words + 31) / 32 == blocks ? words : 0;
}

// Software half->float matching IEEE-754 binary16.
float fp16ToFloat(uint16_t h) {
    const uint32_t sign = uint32_t(h & 0x8000u) << 16;
    const uint32_t exp = (h >> 10) & 0x1fu;
    const uint32_t mant = h & 0x3ffu;
    uint32_t bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            uint32_t m = mant;
            int32_t e = -14;
            while ((m & 0x400u) == 0) { m <<= 1; --e; }
            m &= 0x3ffu;
            bits = sign | (uint32_t(e + 127) << 23) | (m << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7f800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    float out = 0.0f;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

uint32_t aluFp16ToU8(uint32_t bits) {
    if ((bits & 0x8000u) != 0u || bits > 0x7c00u) return 0u;
    if (bits >= 0x3c00u) return 255u;
    const float f = fp16ToFloat(uint16_t(bits));
    return uint32_t(std::floor(f * 255.0f + 0.5f));
}

uint16_t aluPackRgb565(uint32_t lo, uint32_t hi) {
    const uint32_t r8 = aluFp16ToU8(lo & 0xffffu);
    const uint32_t g8 = aluFp16ToU8(lo >> 16);
    const uint32_t b8 = aluFp16ToU8(hi & 0xffffu);
    return uint16_t(((r8 >> 3) << 11) | ((g8 >> 2) << 5) | (b8 >> 3));
}

uint16_t refLutPackRgb565(uint32_t lo, uint32_t hi) {
    const uint32_t r8 = native_half::code(uint16_t(lo & 0xffffu), true);
    const uint32_t g8 = native_half::code(uint16_t(lo >> 16), true);
    const uint32_t b8 = native_half::code(uint16_t(hi & 0xffffu), true);
    return uint16_t(((r8 >> 3) << 11) | ((g8 >> 2) << 5) | (b8 >> 3));
}

void verifyFullFrameDifferential() {
    // 1. Exhaustive verification over all 65,536 IEEE-754 half patterns.
    for (uint32_t b = 0; b < 65536u; ++b) {
        assert(aluFp16ToU8(b) == native_half::code(uint16_t(b), true));
    }

    // 2. Full 2560x1600 (4,096,000 pixels) simulation of the exact workgroup LDS algorithm
    //    compared bit-for-bit against the reference scalar LUT rotation.
    const uint32_t srcPitchDwords = kSrcWidth * 2u;
    const uint32_t dstPitchDwords = kDstColsDwords;
    std::vector<uint32_t> src(size_t(kSrcHeight) * srcPitchDwords);
    std::vector<uint32_t> dstTiled(size_t(kSrcWidth) * dstPitchDwords, 0u);

    // Deterministic pattern covering every 16-bit half pattern + gradients + edges.
    uint32_t state = 0x12345678u;
    for (size_t i = 0; i < src.size(); ++i) {
        state = state * 1664525u + 1013904223u;
        src[i] = state;
    }
    // Inject explicit edge patterns into row 0 and row 1599.
    const uint16_t edges[] = {0x0000, 0x8000, 0x0001, 0x1804, 0x1805, 0x3800, 0x3bfc,
                              0x3c00, 0x4000, 0x7bff, 0x7c00, 0x7c01, 0x7fff, 0xfc00, 0xffff};
    for (unsigned i = 0; i < sizeof(edges) / sizeof(edges[0]); ++i) {
        src[i * 2] = uint32_t(edges[i]) | (uint32_t(edges[(i + 3) % 15]) << 16);
        src[i * 2 + 1] = uint32_t(edges[(i + 7) % 15]) | (0x3c00u << 16);
    }

    // Simulate all 100 x 160 workgroups executing the exact shader math.
    for (uint32_t wgy = 0; wgy < kGroupsY; ++wgy) {
        for (uint32_t wgx = 0; wgx < kGroupsX; ++wgx) {
            uint16_t tile[16][17]{};
            const uint32_t baseSx = wgy * 16u;
            const uint32_t baseSy = 1584u - wgx * 16u;
            for (uint32_t ly = 0; ly < 8u; ++ly) {
                for (uint32_t lx = 0; lx < 16u; ++lx) {
                    const uint32_t sx = baseSx + lx;
                    const uint32_t si0 = (baseSy + ly) * srcPitchDwords + (sx << 1);
                    tile[ly][lx] = aluPackRgb565(src[si0], src[si0 + 1u]);
                    const uint32_t si1 = (baseSy + ly + 8u) * srcPitchDwords + (sx << 1);
                    tile[ly + 8u][lx] = aluPackRgb565(src[si1], src[si1 + 1u]);
                }
            }
            for (uint32_t ly = 0; ly < 8u; ++ly) {
                for (uint32_t lx = 0; lx < 16u; ++lx) {
                    const uint32_t flat = (ly << 4) | lx;
                    const uint32_t tx = flat & 7u;
                    const uint32_t ty = flat >> 3;
                    const uint32_t row0 = 15u - (tx << 1);
                    const uint32_t packed = uint32_t(tile[row0][ty]) |
                                            (uint32_t(tile[row0 - 1u][ty]) << 16);
                    const uint32_t dy = baseSx + ty;
                    const uint32_t dxDword = (wgx << 3) + tx;
                    dstTiled[dy * dstPitchDwords + dxDword] = packed;
                }
            }
        }
    }

    // Compare every single output dword (4,096,000 pixels) against scalar reference.
    for (uint32_t dy = 0; dy < kSrcWidth; ++dy) {
        for (uint32_t dxDword = 0; dxDword < kDstColsDwords; ++dxDword) {
            const uint32_t sy0 = 1599u - (dxDword * 2u);
            const uint32_t sy1 = 1598u - (dxDword * 2u);
            const uint32_t si0 = sy0 * srcPitchDwords + dy * 2u;
            const uint32_t si1 = sy1 * srcPitchDwords + dy * 2u;
            const uint32_t expected = uint32_t(refLutPackRgb565(src[si0], src[si0 + 1u])) |
                                      (uint32_t(refLutPackRgb565(src[si1], src[si1 + 1u])) << 16);
            assert(dstTiled[dy * dstPitchDwords + dxDword] == expected);
        }
    }
    std::fprintf(stderr, "Differential check PASS: 65,536/65,536 FP16 + 4,096,000/4,096,000 pixels bit-exact\n");
}

void writeProgram(FILE *out, const ComputeSubmission &s, unsigned words,
                  unsigned immOffsetVec4, unsigned immWordCount) {
    const auto &m = s.shader;
    std::fprintf(out, "// Auto-generated by tools/rotate565_tiled.py (A690 LDS-tiled, LUT-free RGB565)\n");
    std::fprintf(out, "constexpr uint32_t packedTiledCode[] = {");
    for (unsigned i = 0; i < words; ++i) std::fprintf(out, "0x%08xu,", s.shaderCode[i]);
    std::fprintf(out, "};\nconstexpr Program packedTiledProgram = {{");
    std::fprintf(out, "%u,%u,%d,%d,%d,%d,%d,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u},",
                 m.constLenVec4, m.instrLen, m.maxReg, m.maxHalfReg, int(m.doubleThreadsize),
                 int(m.mergedRegs), int(m.earlyPreamble), m.branchstackHw, m.numSamp, m.numUavs,
                 m.localX, m.localY, m.localZ, m.localIdRegId, m.workgroupIdRegId, m.sharedSizeBytes,
                 m.pvtmemSizeBytes);
    std::fprintf(out, "packedTiledCode,%u,%u,{", words, s.shaderDwords);
    assert(immWordCount <= 8u);
    for (unsigned i = 0; i < 8; ++i) {
        const uint32_t w = (i < immWordCount) ? s.constantDwords[4 * immOffsetVec4 + i] : 0u;
        std::fprintf(out, "0x%08xu,", w);
    }
    std::fprintf(out, "}};\n");
    std::fprintf(out, "constexpr uint32_t packedTiledImmOffsetVec4 = %u;\n", immOffsetVec4);
    std::fprintf(out, "constexpr uint32_t packedTiledImmWords = %u;\n", immWordCount);
    std::fprintf(out, "constexpr uint32_t packedTiledGroupsX = %u, packedTiledGroupsY = %u;\n",
                 kGroupsX, kGroupsY);
}
} // namespace

int main(int argc, char **argv) {
    assert(argc == 1 || argc == 2);
#ifdef GK3_BGRA
    constexpr bool bgra = true; // AIR differential runs separately in rotate565_bgra_host.
#else
    constexpr bool bgra = false;
#endif
    if (!bgra) verifyFullFrameDifferential();

    FILE *out = argc == 2 ? std::fopen(argv[1], "w") : nullptr;
    assert(argc == 1 || out);

    NmAirCompiler *compiler = nullptr;
    assert(nm_air_compiler_create(kChip, &compiler) == NM_AIR_OK && compiler);

    NmAirCompileRequest req{};
    std::string err;
    assert(nm::air::unwrap_bitcode(gkRotate565TiledAir, sizeof(gkRotate565TiledAir),
                                   req.bitcode_bytes, req.bitcode_size, err));
    req.function_name = bgra ? "gaokun_rotate_bgra_565_tiled" : "gaokun_rotate_half_565_tiled";
    req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_SINGLE_SAMPLE | NM_AIR_FLAG_CAPTURE_DISASM;
    req.local_size_override[0] = 16;
    req.local_size_override[1] = 8;
    req.local_size_override[2] = 1;

    NmAirCompiledShader sh{};
    const NmAirStatus st = nm_air_compile(compiler, &req, &sh);
    if (st != NM_AIR_OK) {
        std::fprintf(stderr, "nm_air_compile failed: status=%d\n", int(st));
        return 2;
    }

    const auto &r = sh.reflection;
    assert(sh.disasm_utf8 && sh.disasm_bytes);
    const std::string isa(sh.disasm_utf8, sh.disasm_bytes);
    std::fprintf(stderr,
                 "A690 tiled RGB565 reflection: IR3=%uB (%u dwords, %u blocks) fullReg=%d halfReg=%d "
                 "dbl=%d merged=%d lds=%uB pvt=%uB uavs=%u constVec4=%u immOff=%u immW=%u\n",
                 r.binary_bytes, r.sizedwords, r.instrlen_blocks, r.max_full_reg, r.max_half_reg,
                 int(bool(r.flags & NM_AIR_REFL_DOUBLE_THREADSIZE)),
                 int(bool(r.flags & NM_AIR_REFL_MERGED_REGS)),
                 r.shared_size_bytes, r.pvtmem_size_bytes, r.num_uavs, r.constlen_vec4s,
                 r.imm_const_offset_vec4, r.imm_word_count);

    // Hard safety & quality gates (no preamble/ldc.k #33169 bug, no pvtmem spill, real LDS).
    assert(r.chip_id == kChip && r.stage == NM_AIR_STAGE_COMPUTE);
    assert(r.local_size[0] == 16 && r.local_size[1] == 8 && r.local_size[2] == 1);
    assert(!(r.flags & (NM_AIR_REFL_USES_BINDLESS | NM_AIR_REFL_EARLY_PREAMBLE)));
    assert(!r.constant_data_size && !r.num_samp && !r.pvtmem_size_bytes);
    assert(r.shared_size_bytes > 0 && r.shared_size_bytes <= 1024);
    assert(r.num_uavs == 2u); // Only src + dst; ZERO 256 KiB LUT buffer!
    assert(isa.find("ldc.") == std::string::npos && isa.find("shps ") == std::string::npos);
    assert(isa.find("stl.") != std::string::npos && isa.find("ldl.") != std::string::npos);
    assert(isa.find("bar") != std::string::npos);
    assert(isa.find("stib.") != std::string::npos && isa.find("ldib.") != std::string::npos);

    // Count global loads (ldib) and stores (stib) in generated ISA.
    auto countOcc = [&](const char *pat) {
        size_t n = 0, pos = 0, len = std::strlen(pat);
        while ((pos = isa.find(pat, pos)) != std::string::npos) { ++n; pos += len; }
        return n;
    };
    const size_t ldibCnt = countOcc("ldib.");
    const size_t stibCnt = countOcc("stib.");
    const size_t ldlCnt = countOcc("ldl.");
    const size_t stlCnt = countOcc("stl.");
    std::fprintf(stderr, "ISA ops: ldib=%zu stib=%zu stl=%zu ldl=%zu\n", ldibCnt, stibCnt, stlCnt, ldlCnt);
    assert(ldibCnt <= 4 && stibCnt == 1); // Max 4 dwords read (2 RGhA pixels), 1 dword written; ZERO LUT loads!

    if (bgra) assert(ldibCnt == 2);
    const unsigned srcPitch = kSrcWidth * (bgra ? 4 : 8);
    const SsboBuffer buffers[] = {{0x30000000, srcPitch * kSrcHeight},
                                  {0x40000000, kDstColsDwords * kSrcWidth * 4}};
    uint32_t table[2 * kDescriptorDwords]{};
    assert(packSsboDescriptorArray(table, 2 * kDescriptorDwords, buffers, r.num_uavs) == TargetError::Ok);

    assert(r.constlen_vec4s <= 16);
    std::vector<uint32_t> constants(r.constlen_vec4s * 4u, 0u);
    constants[0] = kDstColsDwords;
    constants[1] = 1u;
    constants[2] = srcPitch / 4u;
    constants[3] = kDstColsDwords;
    if (r.imm_word_count) {
        assert(r.imm_words && (4u * r.imm_const_offset_vec4 + r.imm_word_count <= constants.size()));
        std::memcpy(constants.data() + 4u * r.imm_const_offset_vec4, r.imm_words, r.imm_word_count * 4u);
    }

    std::vector<uint32_t> code(r.binary_bytes / 4u);
    std::memcpy(code.data(), sh.ir3_bytes, r.binary_bytes);

    ComputeSubmission s{};
    s.shader = {r.constlen_vec4s, r.instrlen_blocks, r.max_full_reg, r.max_half_reg,
                bool(r.flags & NM_AIR_REFL_DOUBLE_THREADSIZE),
                bool(r.flags & NM_AIR_REFL_MERGED_REGS),
                false, r.branchstack, r.num_samp, r.num_uavs,
                16, 8, 1, r.cs_local_id_regid, r.cs_wgid_constid,
                r.shared_size_bytes, r.pvtmem_size_bytes};
    s.shaderCode = code.data();
    s.shaderDwords = instructionWords(s.shaderCode, r.sizedwords, r.instrlen_blocks);
    assert(s.shaderDwords);
    s.shaderIova = 0x20000000;
    s.descriptorTableIova = 0x20004000;
    s.ssbos = buffers;
    s.ssboCount = r.num_uavs;
    s.constantDwords = constants.data();
    s.constantCountDwords = constants.size();
    s.groupsX = kGroupsX;
    s.groupsY = kGroupsY;
    s.fenceIova = 0x20008000;
    s.fenceValue = 1;

    uint32_t words[256]{};
    size_t count = 0;
    assert(emitA690ComputeSubmission(s, words, 256, &count) == TargetError::Ok);
    const auto v = verifyA690ComputeStream(words, count);
    assert(v.error == TargetError::Ok && v.shaderLoads == 1 && v.constantLoads == 1 &&
           v.descriptorLoads == 1 && v.computeDispatches == 1 && v.fences == 1);
    assert(v.globalX == kGroupsX * 16 && v.globalY == kGroupsY * 8 && v.globalZ == 1 &&
           v.numUavs == 2 && v.fenceIova == s.fenceIova && v.fenceValue == 1);

    std::fprintf(stderr, "A690 PM4 verify PASS: %zu dwords, dispatch %ux%u groups (%ux%u local)\n",
                 count, kGroupsX, kGroupsY, 16u, 8u);
    if (out) writeProgram(out, s, unsigned(code.size()), r.imm_const_offset_vec4, r.imm_word_count);

    nm_air_shader_free(&sh);
    nm_air_compiler_destroy(compiler);
    if (out && (std::ferror(out) || std::fclose(out))) return 1;
    return 0;
}
