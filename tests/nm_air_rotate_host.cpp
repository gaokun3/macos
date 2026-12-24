// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host only. Real AIR from tools/rotate_gpu.py, NativeMetal compiler and NM3
// encoder. Addresses are synthetic and no BO, kernel or device is opened.
#include "air_to_nir/air_to_nir_cabi.h"
#include "air_to_nir/mtlb_parser.hpp"
#include "GaokunRotateAir.inc"
#include "nativemetal/GaokunA690ComputePm4.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace {
using namespace gaokun::a690;
using namespace gaokun::a690::compute;
#ifdef GK_PACKED
constexpr unsigned cols = 800;
#else
constexpr unsigned cols = 1600;
#endif
constexpr unsigned chip = 0x06090000;

// Mesa 85fda3b3 ir3.c:374 and ir3_shader.c:variant_unpadded_binary_size.
// The instruction fetch length excludes trailing NOPs. Keep the entire BO.
unsigned instructionWords(const uint32_t *code, unsigned words, unsigned blocks) {
    if (!words || (words & 1) || !blocks || blocks > 0xffff) return 0;
    while (words >= 2 && !code[words-1] && !code[words-2]) words -= 2;
    return words && (words+31)/32 == blocks ? words : 0;
}

// Emit only shader text and reflection. All addresses, pitches, descriptors
// and fence values must be supplied by the owner of the actual BOs.
void writeProgram(FILE *out, const ComputeSubmission &s, unsigned words, bool half) {
    const auto &m = s.shader;
    const char *name = cols==800 ? "packed" : half ? "half" : "bgra";
    std::fprintf(out, "constexpr uint32_t %sCode[] = {", name);
    for (unsigned i=0; i<words; ++i) std::fprintf(out, "0x%08xu,", s.shaderCode[i]);
    std::fprintf(out, "};\nconstexpr Program %sProgram = {{", name);
    std::fprintf(out, "%u,%u,%d,%d,%d,%d,%d,%u,%u,%u,%u,%u,%u,%u,%u,%u,%u},",
        m.constLenVec4,m.instrLen,m.maxReg,m.maxHalfReg,int(m.doubleThreadsize),
        int(m.mergedRegs),int(m.earlyPreamble),m.branchstackHw,m.numSamp,m.numUavs,
        m.localX,m.localY,m.localZ,m.localIdRegId,m.workgroupIdRegId,m.sharedSizeBytes,
        m.pvtmemSizeBytes);
    std::fprintf(out, "%sCode,%u,%u,{", name, words, s.shaderDwords);
    for (unsigned i=16; i<20; ++i) std::fprintf(out, "0x%08xu,", s.constantDwords[i]);
    std::fprintf(out, "}};\n");
}

void encode(const NmAirCompiledShader &sh, bool half, unsigned scale, FILE *out) {
    const auto &r = sh.reflection;
    assert(r.chip_id == chip && r.stage == NM_AIR_STAGE_COMPUTE);
    assert(r.local_size[0] == 16 && r.local_size[1] == 8 && r.local_size[2] == 1);
    assert(!(r.flags & (NM_AIR_REFL_USES_BINDLESS | NM_AIR_REFL_EARLY_PREAMBLE)));
    assert(!r.constant_data_size && !r.num_samp && !r.pvtmem_size_bytes);
    assert(r.cs_wgsize_constid == kInvalidRegId && r.cs_num_workgroups_constid == kInvalidRegId);
    assert(r.num_uavs == (half ? 3U : 2U) && r.binding_count == r.num_uavs+1);
    unsigned mask = 0;
    for (unsigned i = 0; i < r.binding_count; ++i) {
        const auto &b = r.bindings[i];
        assert(b.metal_index < 4 && b.desc_slot == b.metal_index && !b.desc_set);
        mask |= 1u << b.metal_index;
        assert(b.kind == (b.metal_index == 3 ? NM_AIR_BIND_BUFFER_CONSTANT : NM_AIR_BIND_BUFFER_DEVICE));
        assert(b.access == unsigned(NM_AIR_ACCESS_READ | (b.metal_index == 1 ? NM_AIR_ACCESS_WRITE : 0)));
        if (b.metal_index == 3) assert(b.buffer_size == 16);
    }
    assert(mask == (half ? 15u : 11u));

    // gpu/display/GaokunRotate.mm uses tightly packed rows or a larger
    // IOSurface pitch. Model the tightly packed case for both scale factors.
    const unsigned srcPitch = 2560 * scale * (half ? 8 : 4);
    const SsboBuffer buffers[] = {{0x30000000, srcPitch * 1600 * scale},
                                  {0x40000000, cols * 2560 * 4}, {0x50000000, 65536 * 4}};
    uint32_t table[3*kDescriptorDwords]{};
    assert(packSsboDescriptorArray(table, 3*kDescriptorDwords, buffers, r.num_uavs) == TargetError::Ok);
    for (unsigned i = 0; i < r.num_uavs; ++i)
        assert(verifyR32UintSsboDescriptor(table+i*kDescriptorDwords, kDescriptorDwords,
                                          buffers[i]) == TargetError::Ok);
    // Driver promotes slot 3 to a 64-byte constant range. Only 16 bytes are
    // supplied by the caller. Zero-fill the padding before the immediates.
    assert(r.ubo_range_count == 1 && r.ubo_ranges);
    const auto &p = r.ubo_ranges[0];
    assert(p.binding == 3 && !p.bindless && !p.desc_set && !p.start_bytes &&
           !p.dst_offset_bytes && p.end_bytes == 64);
    assert(r.constlen_vec4s == 8 && r.imm_const_offset_vec4 == 4 &&
           r.imm_word_count == 4 && r.imm_words);
    uint32_t constants[32] = {cols, scale, srcPitch/4*scale, cols};
    std::memcpy(constants+4*r.imm_const_offset_vec4, r.imm_words, r.imm_word_count*4);

    assert(sh.ir3_bytes && sh.ir3_byte_count == r.binary_bytes && !(r.binary_bytes & 3) &&
           r.sizedwords <= r.binary_bytes/4);
    std::vector<uint32_t> code(r.binary_bytes/4);
    std::memcpy(code.data(), sh.ir3_bytes, r.binary_bytes);
    ComputeSubmission s{};
    s.shader = {r.constlen_vec4s, r.instrlen_blocks, r.max_full_reg, r.max_half_reg,
                bool(r.flags & NM_AIR_REFL_DOUBLE_THREADSIZE), bool(r.flags & NM_AIR_REFL_MERGED_REGS),
                false, r.branchstack, r.num_samp, r.num_uavs, 16, 8, 1, r.cs_local_id_regid,
                r.cs_wgid_constid, r.shared_size_bytes, r.pvtmem_size_bytes};
    s.shaderCode = code.data();
    s.shaderDwords = instructionWords(s.shaderCode, r.sizedwords, r.instrlen_blocks);
    assert(s.shaderDwords);
    s.shaderIova = 0x20000000;
    s.descriptorTableIova = 0x20004000;
    s.ssbos = buffers;
    s.ssboCount = r.num_uavs;
    s.constantDwords = constants;
    s.constantCountDwords = 32;
    s.groupsX = cols/16;
    s.groupsY = 2560/8;
    s.fenceIova = 0x20008000;
    s.fenceValue = 1;
    uint32_t words[256]{};
    size_t count = 0;
    assert(emitA690ComputeSubmission(s, words, 256, &count) == TargetError::Ok);
    const auto v = verifyA690ComputeStream(words, count);
    assert(v.error == TargetError::Ok && v.shaderLoads == 1 && v.constantLoads == 1 &&
           v.descriptorLoads == 1 && v.computeDispatches == 1 && v.fences == 1);
    assert(v.globalX == cols && v.globalY == 2560 && v.globalZ == 1 &&
           v.numUavs == r.num_uavs && v.fenceIova == s.fenceIova && v.fenceValue == 1);
    assert(verifyA690ComputeStream(words, count-1).error != TargetError::Ok);
    if (out && scale == 1) writeProgram(out, s, unsigned(code.size()), half);
    if (out && cols==1600) {
        // Keep differential vectors out of the arm64e product.
        std::fprintf(out, "#if defined(GK_ROTATE_COMPARE)\nconstexpr uint32_t golden%s%u[] = {",
                     half ? "Half" : "Bgra", scale);
        for (size_t i=0; i<count; ++i) std::fprintf(out, "0x%08xu,", words[i]);
        std::fprintf(out, "};\n#endif\n");
    }
    std::fprintf(stderr, "A690 host %s %ux: IR3=%u bytes, PM4=%zu dwords, 1600x2560\n",
                 half ? "RGhA" : "BGRA", scale, r.binary_bytes, count);
}
} // namespace

int main(int argc, char **argv) {
    assert(argc == 1 || argc == 2);
    FILE *out = argc == 2 ? std::fopen(argv[1], "w") : nullptr;
    assert(argc == 1 || out);
    uint32_t oversized[34]{};
    oversized[30] = 1;
    assert(instructionWords(oversized, 34, 1) == 32);
    oversized[32] = 1;
    assert(!instructionWords(oversized, 34, 1));
    NmAirCompiler *compiler = nullptr;
    assert(nm_air_compiler_create(chip, &compiler) == NM_AIR_OK && compiler);
    NmAirCompileRequest req{};
    std::string err;
    assert(nm::air::unwrap_bitcode(gkRotateAir, sizeof(gkRotateAir), req.bitcode_bytes, req.bitcode_size, err));
    req.flags = NM_AIR_FLAG_ALLOW_FP16 | NM_AIR_FLAG_SINGLE_SAMPLE | NM_AIR_FLAG_CAPTURE_DISASM;
    req.local_size_override[0] = 16;
    req.local_size_override[1] = 8;
    req.local_size_override[2] = 1;
    for (bool half : {true, false}) {
        if (!half && cols==800) continue;
        req.function_name = half ? "gaokun_rotate_half" : "gaokun_rotate_bgra";
        NmAirCompiledShader sh{};
        assert(nm_air_compile(compiler, &req, &sh) == NM_AIR_OK);
        // Reflection alone missed a late preamble reading unbound UBO 3
        // on #33169. Check the same binary that is exported for both queues.
        assert(sh.disasm_utf8 && sh.disasm_bytes);
        const std::string isa(sh.disasm_utf8, sh.disasm_bytes);
        assert(isa.find("ldc.") == std::string::npos && isa.find("shps ") == std::string::npos);
        assert(isa.find("stib.") != std::string::npos && isa.find("ldib.") != std::string::npos);
        for (const char *c : {"c0.x", "c0.y", "c0.z", "c0.w"})
            assert(isa.find(c) != std::string::npos);
        for (unsigned scale : {1, 2}) if (scale==1 || cols==1600) encode(sh, half, scale, out);
        nm_air_shader_free(&sh);
    }
    nm_air_compiler_destroy(compiler);
    if (out && (std::ferror(out) || std::fclose(out))) return 1;
}
