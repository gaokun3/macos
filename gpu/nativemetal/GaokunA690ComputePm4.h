// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunA690ComputePm4.h: host-only, freestanding A690 (A6xx) minimal
// self-contained compute PM4 composer for one SSBO-processing CS variant.
//
// Calibration inputs (read-only Mesa): computerator/a6xx.cc
// (cs_program_emit_regs/cs_program_emit/cs_const_emit/cs_uav_emit/emit_grid),
// registers/adreno/a6xx.xml + generated a6xx-pack.xml.h and adreno_pm4.xml,
// fdl/fd6_view.cc fdl6_buffer_view_init<A6XX>, and the actual A690 devinfo.
//
// Scope: exactly one A690 compute program, 1..127 R32_UINT SSBO descriptors,
// optional caller-supplied direct constant upload, dispatcher tail from
// GaokunA690Pm4.h, then CP_EVENT_WRITE CACHE_FLUSH_TS. This is NOT a GPU
// bootstrap/KMD allocator, not AIR/IR3 lowering, and NOT hardware-verified.
// Shader code, the descriptor table, the SSBO, and fence memory are external
// GPU allocations referenced by IOVA; all shader/SP/CS/UAV state is in-stream.
#ifndef GAOKUN_A690_COMPUTE_PM4_H
#define GAOKUN_A690_COMPUTE_PM4_H
#include "../native/GaokunA690Pm4.h"
namespace gaokun::a690::compute {

inline constexpr uint32_t kCpLoadState6Frag = 0x34U; // A6XX-; compute uses FRAG
inline constexpr uint32_t kStateTypeConstants = 1U;
inline constexpr uint32_t kStateTypeUav = 3U;
inline constexpr uint32_t kStateSrcDirect = 0U;
inline constexpr uint32_t kStateSrcIndirect = 2U;
inline constexpr uint32_t kStateBlockCsShader = 0xdU;
inline constexpr uint32_t kInvalidRegId = 0xfcU;    // INVALID_REG = regid(63, 0)
inline constexpr uint32_t kInstrCacheSize = 127U;    // real A690 props.instr_cache_size
inline constexpr uint32_t kA690MaxSsboBytes = 0x08000000U; // 128 MiB real prop
inline constexpr uint32_t kA690SharedMemBytes = 32768U;
inline constexpr uint32_t kDescriptorDwords = 16U;
inline constexpr uint32_t kDescriptorBytes = 64U;

// cs_restore_emit<A6XX> prefix (computerator/a6xx.cc:113-132): two explicit
// initial registers plus the pinned raw A690 fd_dev_info_raw magic_raw list.
// These are ordinary Type4 writes on A6xx, grouped by fd_ncrb/fd_pkt4 when
// register numbers are consecutive. They are computerator restore inputs,
// not a substitute for KMD/GPU bootstrap or proof of safe production replay.
inline constexpr uint32_t kRestoreRegsA690[13][2] = {
    {0xae0fU, 0x00000020U}, // A6XX_SP_PERFCTR_SHADER_MASK(cs=true)
    {0xae04U, 0x00000000U}, // A6XX_SP_NC_MODE_CNTL_2() default
    {0xaaf2U, 0x00c00000U}, // magic_raw SP_UNKNOWN_AAF2
    {0x9804U, 0x0000001fU}, // magic_raw PC_MODE_CNTL
    {0x9805U, 0x00000007U}, // magic_raw PC_POWER_CNTL
    {0xa0f8U, 0x00000007U}, // magic_raw VFD_POWER_CNTL
    {0xb600U, 0x04c00000U}, // magic_raw TPL1_DBG_ECO_CNTL
    {0x8600U, 0x00000000U}, // magic_raw GRAS_DBG_ECO_CNTL
    {0xae03U, 0x00001400U}, // magic_raw SP_CHICKEN_BITS
    {0xae00U, 0x01200000U}, // magic_raw SP_DBG_ECO_CNTL
    {0xbe04U, 0x00000000U}, // magic_raw HLSQ_DBG_ECO_CNTL
    {0x9600U, 0x02000400U}, // magic_raw VPC_DBG_ECO_CNTL
    {0x0e12U, 0x00000001U}, // magic_raw UCHE_UNKNOWN_0E12
};
inline constexpr uint32_t kRestorePrefixDwords = 25U; // 12 Type4 packets, 13 registers

// A6xx word offsets, not byte offsets (a6xx.xml.h generated values).
inline constexpr uint32_t kRegSpModeCntl = 0xab00U;
inline constexpr uint32_t kRegSpUpdateCntl = 0xbb08U;
inline constexpr uint32_t kRegSpCsConstConfig = 0xb987U;
inline constexpr uint32_t kRegSpCsConfig = 0xa9bbU;
inline constexpr uint32_t kRegSpCsInstrSize = 0xa9bcU;
inline constexpr uint32_t kRegSpCsCntl0 = 0xa9b0U;
inline constexpr uint32_t kRegSpCsCntl1 = 0xa9b1U;
inline constexpr uint32_t kRegHlsqCsCtrlReg1 = 0xb9d0U;
inline constexpr uint32_t kRegSpCsConstConfig0 = 0xb997U;
inline constexpr uint32_t kRegSpCsWgeCntl = 0xb998U;
inline constexpr uint32_t kRegSpCsWieCntl0 = 0xa9c2U;
inline constexpr uint32_t kRegSpCsWieCntl1 = 0xa9c3U;
inline constexpr uint32_t kRegSpCsUavBaseLo = 0xa9f2U; // 64-bit pair on A6xx
inline constexpr uint32_t kRegSpCsUsize = 0xaa00U;

inline constexpr uint32_t kRegProgramStateDwords = 29U; // 12 singles + 64-bit base + repeated instr size
inline constexpr uint32_t kLoadStateHeaderDwords = 4U;  // Type7 hdr + word0 + addr lo/hi
inline constexpr uint32_t kRegsStateDwords = 5U;        // SP_CS_UAV_BASE pair + SP_CS_USIZE
inline constexpr uint32_t kDispatchTailDwords = 22U;    // existing calibrated tail
inline constexpr uint32_t kFenceDwords = 5U;            // CP_EVENT_WRITE count=4

// Metadata mirrors what Mesa ir3_shader_variant exposes after real gen-6
// compilation. constLenVec4 is v->constlen in vec4 units; instrLen is v->instrlen.
// absent sysvals use kInvalidRegId (INVALID_REG). numUavs equals the SSBO
// descriptor count uploaded here (computerator kernel num_bufs for this CS).
struct ComputeShaderMeta {
    uint32_t constLenVec4 = 0;
    uint32_t instrLen = 0;
    int32_t maxReg = 0;
    int32_t maxHalfReg = -1;
    bool doubleThreadsize = false;
    bool mergedRegs = false;
    bool earlyPreamble = false;
    uint32_t branchstackHw = 0;
    uint32_t numSamp = 0;
    uint32_t numUavs = 0;
    uint32_t localX = 0;
    uint32_t localY = 0;
    uint32_t localZ = 0;
    uint32_t localIdRegId = kInvalidRegId;
    uint32_t workgroupIdRegId = kInvalidRegId;
    uint32_t sharedSizeBytes = 0;
    uint32_t pvtmemSizeBytes = 0; // only zero is supported (no PVT state emitted)
};

struct SsboBuffer {
    uint64_t iova = 0;
    uint32_t sizeBytes = 0; // multiple of 4, <= 128 MiB
};

// Optional direct constant upload: pre-lowered const data, destination in vec4
// units. For NM1c real CS constLenVec4=0, so no constant packet is emitted.
struct ComputeSubmission {
    ComputeShaderMeta shader;
    const uint32_t *shaderCode = nullptr; // real IR3 words; externally mapped at shaderIova
    uint32_t shaderDwords = 0;
    uint64_t shaderIova = 0;               // 32-byte aligned, nonzero
    uint64_t descriptorTableIova = 0;      // 64-byte aligned, nonzero; 64 B per SSBO
    const SsboBuffer *ssbos = nullptr;
    uint32_t ssboCount = 0;                // must equal shader.numUavs
    uint32_t constantDstVec4 = 0;
    const uint32_t *constantDwords = nullptr;
    uint32_t constantCountDwords = 0;      // >0 iff shader.constLenVec4 > 0
    uint32_t groupsX = 1, groupsY = 1, groupsZ = 1;
    uint64_t fenceIova = 0;                // nonzero, 8-byte aligned
    uint32_t fenceValue = 0;
    bool fenceIrq = false;
};

inline TargetError validateStreamIova(uint64_t iova, uint32_t align) {
    if (iova == 0ULL) return TargetError::InvalidArgument;
    if ((iova & static_cast<uint64_t>(align - 1U)) != 0ULL) return TargetError::BadAlignment;
    return TargetError::Ok;
}

inline TargetError validateComputeShaderMeta(const ComputeShaderMeta &m) {
    if (m.constLenVec4 > 512U) return TargetError::RangeOverflow;
    if (m.instrLen == 0U || m.instrLen > 0x0fffffffU) return TargetError::RangeOverflow;
    if (m.maxReg < -1 || m.maxReg > 62 || m.maxHalfReg < -1 || m.maxHalfReg > 62)
        return TargetError::RangeOverflow;
    if (m.branchstackHw > 126U || (m.branchstackHw & 1U) != 0U)
        return TargetError::InvalidArgument;
    if (m.earlyPreamble) return TargetError::InvalidArgument; // A690 has no early-preamble opt-in
    if (m.numSamp > 31U) return TargetError::RangeOverflow;
    if (m.numUavs == 0U || m.numUavs > 127U) return TargetError::RangeOverflow;
    if (m.localX == 0U || m.localX > 1024U || m.localY == 0U || m.localY > 1024U ||
        m.localZ == 0U || m.localZ > 1024U) return TargetError::RangeOverflow;
    const uint64_t invocations = static_cast<uint64_t>(m.localX) * m.localY * m.localZ;
    if (invocations > kTargetA690.maxComputeInvocations) return TargetError::RangeOverflow;
    if (m.localIdRegId > kInvalidRegId || m.workgroupIdRegId > kInvalidRegId)
        return TargetError::InvalidArgument;
    if (m.sharedSizeBytes > kA690SharedMemBytes) return TargetError::RangeOverflow;
    if (m.pvtmemSizeBytes != 0U) return TargetError::InvalidArgument;
    return TargetError::Ok;
}

inline uint32_t computeSharedSizeUnits(uint32_t sharedBytes) {
    // Mirror computerator: MAX2(((int)v->shared_size - 1) / 1024, 1).
    const int32_t units = (static_cast<int32_t>(sharedBytes) - 1) / 1024;
    return units < 1 ? 1U : static_cast<uint32_t>(units);
}
inline uint32_t computeConstantRamMode(uint32_t constLenVec4) {
    return constLenVec4 > 256U ? 3U : (constLenVec4 > 192U ? 2U : (constLenVec4 > 128U ? 1U : 0U));
}
inline uint32_t computeAlignedConstLen(uint32_t constLenVec4) {
    return (constLenVec4 + 3U) & ~3U;
}
inline uint32_t computeThreadsizeBit(bool doubleThreadsize) { return doubleThreadsize ? 1U : 0U; }
inline uint32_t computeFullRegFootprint(const ComputeShaderMeta &m) { return static_cast<uint32_t>(m.maxReg + 1); }
inline uint32_t computeHalfRegFootprint(const ComputeShaderMeta &m) { return static_cast<uint32_t>(m.maxHalfReg + 1); }
inline uint32_t computeCsConfigWord(const ComputeShaderMeta &m) {
    return 0x00000100U | (m.numSamp << 9) | (m.numSamp << 17) | (m.numUavs << 22);
}
inline uint32_t computeConstConfigWord(const ComputeShaderMeta &m) {
    return (computeAlignedConstLen(m.constLenVec4) >> 2) | 0x00000100U;
}
inline uint32_t computeCntl0Word(const ComputeShaderMeta &m) {
    return (computeHalfRegFootprint(m) << 1) | (computeFullRegFootprint(m) << 7) |
           (m.branchstackHw << 13) | (computeThreadsizeBit(m.doubleThreadsize) << 20) |
           (m.mergedRegs ? 0x80000000U : 0U);
}
inline uint32_t computeCntl1Word(const ComputeShaderMeta &m) {
    return computeSharedSizeUnits(m.sharedSizeBytes) | (computeConstantRamMode(m.constLenVec4) << 5);
}
inline uint32_t computeRegIdAssignWord(const ComputeShaderMeta &m) {
    return (m.workgroupIdRegId & 0xffU) | (kInvalidRegId << 8) |
           (kInvalidRegId << 16) | ((m.localIdRegId & 0xffU) << 24);
}
inline uint32_t computeWgeWord(const ComputeShaderMeta &m) {
    return kInvalidRegId | (computeThreadsizeBit(m.doubleThreadsize) << 9);
}

inline TargetError validateSsboBuffer(const SsboBuffer &b) {
    if (b.iova == 0ULL) return TargetError::InvalidArgument;
    if ((b.iova & 3ULL) != 0ULL) return TargetError::BadAlignment;
    if (b.sizeBytes == 0U || (b.sizeBytes & 3U) != 0U) return TargetError::InvalidArgument;
    if (b.sizeBytes > kA690MaxSsboBytes) return TargetError::RangeOverflow;
    return TargetError::Ok;
}

// A6xx TEX_MEMOBJ buffer descriptor, calibrated against fdl6_buffer_view_init<A6XX>:
// PIPE_FORMAT_R32_UINT -> FMT6_32_UINT=75, TILE6_LINEAR=0, WZYX swap=0,
// composed swizzle [X,Y,Z,ONE]=[0,1,2,5], type A6XX_TEX_BUFFER=4, struct size 1.
// fdl normalizes base down to 64 B and stores the residual start in 4-byte texels.
inline void encodeValidatedR32UintSsboDescriptor(uint32_t out[16], const SsboBuffer &b) {
    for (uint32_t i = 0; i < 16U; ++i) out[i] = 0U;
    const uint64_t elements = static_cast<uint64_t>(b.sizeBytes) / 4ULL;
    const uint64_t base = b.iova & ~0x3fULL;
    const uint32_t texelOffset = static_cast<uint32_t>(b.iova & 0x3fULL) / 4U;
    out[0] = 0x12c0a880U; // FMT75<<22 | swizzle X,Y,Z,ONE | TILE6_LINEAR | WZYX | MIPLVLS0
    out[1] = static_cast<uint32_t>(elements); // WIDTH bits[14:0], HEIGHT bits[28:15]
    out[2] = 0x80000010U | (texelOffset << 16); // BUFFER type, START OFFSET, STRUCTSIZE=1
    out[4] = static_cast<uint32_t>(base);
    out[5] = static_cast<uint32_t>(base >> 32);
}

inline TargetError encodeR32UintSsboDescriptor(uint32_t out[16], const SsboBuffer &b) {
    if (out == nullptr) return TargetError::InvalidArgument;
    const TargetError e = validateSsboBuffer(b);
    if (e != TargetError::Ok) return e;
    encodeValidatedR32UintSsboDescriptor(out, b);
    return TargetError::Ok;
}

inline TargetError packSsboDescriptorArray(uint32_t *out, size_t outDwords,
                                           const SsboBuffer *buffers, uint32_t count) {
    if (out == nullptr || buffers == nullptr || count == 0U || count > 127U)
        return TargetError::InvalidArgument;
    const uint64_t needed = static_cast<uint64_t>(count) * kDescriptorDwords;
    if (needed > static_cast<uint64_t>(outDwords)) return TargetError::BufferOverflow;
    for (uint32_t i = 0; i < count; ++i) {
        const TargetError e = validateSsboBuffer(buffers[i]);
        if (e != TargetError::Ok) return e;
    }
    for (uint32_t i = 0; i < count; ++i)
        encodeValidatedR32UintSsboDescriptor(out + static_cast<size_t>(i) * 16U, buffers[i]);
    return TargetError::Ok;
}

inline TargetError verifyR32UintSsboDescriptor(const uint32_t *desc, size_t descDwords,
                                              const SsboBuffer &b) {
    if (desc == nullptr || descDwords != 16U) return TargetError::InvalidPayload;
    if (validateSsboBuffer(b) != TargetError::Ok) return TargetError::InvalidArgument;
    uint32_t expected[16];
    encodeValidatedR32UintSsboDescriptor(expected, b);
    for (uint32_t i = 0; i < 16U; ++i) if (desc[i] != expected[i]) return TargetError::InvalidPayload;
    return TargetError::Ok;
}

inline uint64_t computeCodeFnv1a64(const uint32_t *words, size_t dwords) {
    uint64_t h = 0xcbf29ce484222325ULL;
    const uint8_t *bytes = reinterpret_cast<const uint8_t *>(words);
    for (size_t i = 0; i < dwords * 4U; ++i) { h ^= bytes[i]; h *= 0x100000001b3ULL; }
    return h;
}
inline uint64_t computeWordsFnv1a64(const uint32_t *words, size_t dwords) {
    return computeCodeFnv1a64(words, dwords); // same little-endian byte FNV used by NM1c
}

// Packet-level builder. Every public emit method validates all arguments before
// reserving/writing; a failure latches the first error and writes nothing in
// that call. Top-level emitA690ComputeSubmission validates the whole bundle
// before touching out, so expected validation/capacity failures leave out intact.
class ComputePm4Builder {
public:
    ComputePm4Builder(uint32_t chipId, uint32_t *buf, size_t capacity)
        : chipId_(chipId), buf_(buf), capacity_(capacity), used_(0U),
          error_(buf == nullptr ? TargetError::InvalidArgument : validateChipTarget(chipId)) {}
    TargetError error() const { return error_; }
    size_t dwords() const { return used_; }

    // Faithful cs_restore_emit prefix: values are the real pinned A690
    // devinfo raw magic list, not guessed from another Adreno generation.
    bool emitRestorePrefix() {
        if (error_ != TargetError::Ok) return false;
        if (chipId_ != kChipIdA690) return reject(TargetError::UnsupportedChip);
        if (!reserve(kRestorePrefixDwords)) return false;
        // fd_ncrb on A6XX flushes a new Type4 packet when the next register is not prev+1.
        for (uint32_t r = 0; r < 13U; ++r) {
            if (r == 3U) { // PC_MODE_CNTL(0x9804), PC_POWER_CNTL(0x9805) are consecutive.
                put(pm4Type4Header(kRestoreRegsA690[r][0], 2U));
                put(kRestoreRegsA690[r][1]); put(kRestoreRegsA690[r + 1U][1]);
                ++r;
            } else {
                putType4Single(kRestoreRegsA690[r][0], kRestoreRegsA690[r][1]);
            }
        }
        return true;
    }

    bool emitProgramState(const ComputeShaderMeta &m, uint64_t shaderIova) {
        if (error_ != TargetError::Ok) return false;
        TargetError e = validateComputeShaderMeta(m);
        if (e != TargetError::Ok) return reject(e);
        e = validateStreamIova(shaderIova, 32U);
        if (e != TargetError::Ok) return reject(e);
        if (!reserve(kRegProgramStateDwords)) return false;
        // Order/fields mirror computerator cs_program_emit_regs<A6XX>.
        putType4Single(kRegSpModeCntl, 0x00000005U);   // demotion=1, ISAMMODE_GL=2
        putType4Single(kRegSpUpdateCntl, 0x000000bfU); // vs..cs_state=0x3f, gfx_uav=0x80
        putType4Single(kRegSpCsConstConfig, computeConstConfigWord(m));
        putType4Single(kRegSpCsConfig, computeCsConfigWord(m));
        putType4Single(kRegSpCsInstrSize, m.instrLen);
        putType4Single(kRegSpCsCntl0, computeCntl0Word(m));
        putType4Single(kRegSpCsCntl1, computeCntl1Word(m));
        // Real A690 props.has_lpac=true; computerator A6XX+LPAC explicitly
        // passes HLSQ_CS_CTRL_REG1.shared_size=1 (not the SP total in KiB units)
        // together with the same constant-RAM mode.
        putType4Single(kRegHlsqCsCtrlReg1, 1U | (computeConstantRamMode(m.constLenVec4) << 5));
        putType4Single(kRegSpCsConstConfig0, computeRegIdAssignWord(m));
        putType4Single(kRegSpCsWgeCntl, computeWgeWord(m));
        putType4Single(kRegSpCsWieCntl0, computeRegIdAssignWord(m));
        putType4Single(kRegSpCsWieCntl1, computeWgeWord(m));
        putType4Pair(kRegSpCsBaseLo, shaderIova);
        putType4Single(kRegSpCsInstrSize, m.instrLen); // computerator writes it again after base
        return true;
    }

    bool emitShaderPreload(const ComputeShaderMeta &m, uint64_t shaderIova) {
        if (error_ != TargetError::Ok) return false;
        TargetError e = validateComputeShaderMeta(m);
        if (e != TargetError::Ok) return reject(e);
        e = validateStreamIova(shaderIova, 32U);
        if (e != TargetError::Ok) return reject(e);
        const uint32_t units = m.instrLen < kInstrCacheSize ? m.instrLen : kInstrCacheSize;
        if (!reserve(kLoadStateHeaderDwords)) return false;
        put(pm4Type7Header(kCpLoadState6Frag, 3U));
        put((2U << 16) | (kStateBlockCsShader << 18) | (units << 22)); // SHADER, INDIRECT, CS
        put(static_cast<uint32_t>(shaderIova));
        put(static_cast<uint32_t>(shaderIova >> 32));
        return true;
    }

    // CP_LOAD_STATE6_FRAG ST6_CONSTANTS, SS6_DIRECT, CS_SHADER. dstVec4 is
    // DST_OFF in vec4 units; data is zero-padded to complete vec4s exactly as
    // computerator emit_const. word1/word2 (EXT_SRC_ADDR) are zero for DIRECT.
    bool emitConstantsDirect(uint32_t dstVec4, const uint32_t *data, uint32_t countDwords) {
        if (error_ != TargetError::Ok) return false;
        if (data == nullptr || countDwords == 0U || countDwords > 4092U || dstVec4 > 0x3fffU)
            return reject(TargetError::InvalidArgument);
        const uint32_t aligned = (countDwords + 3U) & ~3U;
        const uint32_t units = aligned / 4U;
        if (units == 0U || units > 1023U || dstVec4 + units > 0x4000U)
            return reject(TargetError::RangeOverflow);
        if (!reserve(static_cast<size_t>(kLoadStateHeaderDwords) + aligned)) return false;
        put(pm4Type7Header(kCpLoadState6Frag, 3U + aligned));
        put(dstVec4 | (kStateTypeConstants << 14) | (kStateSrcDirect << 16) |
            (kStateBlockCsShader << 18) | (units << 22));
        put(0U); put(0U); // EXT_SRC_ADDR lo/hi unused by SS6_DIRECT constants
        for (uint32_t i = 0; i < aligned; ++i) put(i < countDwords ? data[i] : 0U);
        return true;
    }

    // computerator cs_uav_emit: ST6_UAV + SS6_INDIRECT + SB6_CS_SHADER with
    // the external 16-dword-per-R32_UINT-descriptor table address.
    bool emitUavDescriptorTableLoad(uint64_t tableIova, uint32_t count) {
        if (error_ != TargetError::Ok) return false;
        if (count == 0U || count > 127U) return reject(TargetError::RangeOverflow);
        const TargetError e = validateStreamIova(tableIova, 64U);
        if (e != TargetError::Ok) return reject(e);
        if (!reserve(kLoadStateHeaderDwords)) return false;
        put(pm4Type7Header(kCpLoadState6Frag, 3U));
        put((kStateTypeUav << 14) | (kStateSrcIndirect << 16) |
            (kStateBlockCsShader << 18) | (count << 22));
        put(static_cast<uint32_t>(tableIova));
        put(static_cast<uint32_t>(tableIova >> 32));
        return true;
    }

    // SP_CS_UAV_BASE (64-bit register pair 0xa9f2/0xa9f3), then SP_CS_USIZE.
    bool emitUavBaseAndSize(uint64_t tableIova, uint32_t count) {
        if (error_ != TargetError::Ok) return false;
        if (count == 0U || count > 127U) return reject(TargetError::RangeOverflow);
        const TargetError e = validateStreamIova(tableIova, 64U);
        if (e != TargetError::Ok) return reject(e);
        if (!reserve(kRegsStateDwords)) return false;
        putType4Pair(kRegSpCsUavBaseLo, tableIova);
        putType4Single(kRegSpCsUsize, count);
        return true;
    }

    // Reuse the reviewed/calibrated tail (marker, SP_CS_BASE, NDRANGE, groups,
    // CP_EXEC_CS) unchanged. It programs local/global sizes and launch counts.
    bool emitDispatchTail(const ComputeShaderMeta &m, uint64_t shaderIova, uint32_t gx,
                          uint32_t gy, uint32_t gz) {
        if (error_ != TargetError::Ok) return false;
        TargetError e = validateComputeShaderMeta(m);
        if (e != TargetError::Ok) return reject(e);
        e = validateStreamIova(shaderIova, 32U);
        if (e != TargetError::Ok) return reject(e);
        Pm4Builder tail(chipId_, buf_ + used_, capacity_ - used_);
        ComputeDispatch d{};
        d.shaderIova = shaderIova;
        d.localX = m.localX; d.localY = m.localY; d.localZ = m.localZ;
        d.groupsX = gx; d.groupsY = gy; d.groupsZ = gz;
        if (!tail.emitComputeDispatch(d)) {
            const TargetError te = tail.error();
            return reject(te == TargetError::Ok ? TargetError::InvalidPayload : te);
        }
        used_ += tail.dwords();
        return true;
    }

    bool emitFence(uint64_t dstIova, uint32_t value, bool irq) {
        if (error_ != TargetError::Ok) return false;
        Pm4Builder tail(chipId_, buf_ + used_, capacity_ - used_);
        if (!tail.emitCacheFlushFence(dstIova, value, irq)) {
            const TargetError te = tail.error();
            return reject(te == TargetError::Ok ? TargetError::InvalidPayload : te);
        }
        used_ += tail.dwords();
        return true;
    }

private:
    bool reject(TargetError e) { if (error_ == TargetError::Ok) error_ = e; return false; }
    bool reserve(size_t words) {
        if (error_ != TargetError::Ok) return false;
        if (used_ > capacity_ || words > capacity_ - used_) return reject(TargetError::BufferOverflow);
        return true;
    }
    void put(uint32_t w) { buf_[used_++] = w; }
    void putType4Single(uint32_t reg, uint32_t value) {
        put(pm4Type4Header(reg, 1U)); put(value);
    }
    void putType4Pair(uint32_t reg, uint64_t value) {
        put(pm4Type4Header(reg, 2U));
        put(static_cast<uint32_t>(value)); put(static_cast<uint32_t>(value >> 32));
    }
    uint32_t chipId_;
    uint32_t *buf_;
    size_t capacity_;
    size_t used_;
    TargetError error_;
};

inline TargetError validateComputeSubmission(const ComputeSubmission &s, size_t &requiredDwords) {
    TargetError e = validateComputeShaderMeta(s.shader);
    if (e != TargetError::Ok) return e;
    if (s.shaderCode == nullptr || s.shaderDwords == 0U) return TargetError::InvalidArgument;
    if (static_cast<uint64_t>(s.shaderDwords) >
        static_cast<uint64_t>(s.shader.instrLen) * 32ULL) return TargetError::InvalidArgument;
    e = validateStreamIova(s.shaderIova, 32U); if (e != TargetError::Ok) return e;
    e = validateStreamIova(s.descriptorTableIova, 64U); if (e != TargetError::Ok) return e;
    e = validateStreamIova(s.fenceIova, 8U); if (e != TargetError::Ok) return e;
    if (s.ssbos == nullptr || s.ssboCount != s.shader.numUavs) return TargetError::InvalidArgument;
    for (uint32_t i = 0; i < s.ssboCount; ++i) {
        e = validateSsboBuffer(s.ssbos[i]); if (e != TargetError::Ok) return e;
    }
    uint32_t constPacketDwords = 0U;
    if (s.shader.constLenVec4 == 0U) {
        if (s.constantCountDwords != 0U || s.constantDwords != nullptr ||
            s.constantDstVec4 != 0U) return TargetError::InvalidArgument;
    } else {
        // Canonical complete immediate-constant upload from vec4 zero, covering
        // exactly constlen vec4s (4 dwords each), like cs_const_emit's bounded
        // size, with caller-supplied values instead of computerator BO patching.
        if (s.constantDstVec4 != 0U || s.constantDwords == nullptr ||
            static_cast<uint64_t>(s.constantCountDwords) !=
                static_cast<uint64_t>(s.shader.constLenVec4) * 4ULL) return TargetError::InvalidArgument;
        // constLenVec4<=512 was checked above; the byte payload is exactly
        // constLenVec4*4 dwords, already a multiple of four (no extra padding
        // needed). computeAlignedConstLen is the SP register's encoded alignment,
        // not the packet payload size.
        constPacketDwords = kLoadStateHeaderDwords + s.constantCountDwords;
    }
    if (s.groupsX == 0U || s.groupsY == 0U || s.groupsZ == 0U) return TargetError::RangeOverflow;
    const uint64_t gx = static_cast<uint64_t>(s.groupsX) * s.shader.localX;
    const uint64_t gy = static_cast<uint64_t>(s.groupsY) * s.shader.localY;
    const uint64_t gz = static_cast<uint64_t>(s.groupsZ) * s.shader.localZ;
    if (gx == 0ULL || gy == 0ULL || gz == 0ULL || gx > 0xffffffffULL ||
        gy > 0xffffffffULL || gz > 0xffffffffULL) return TargetError::RangeOverflow;
    requiredDwords = kRestorePrefixDwords + kRegProgramStateDwords + kLoadStateHeaderDwords + constPacketDwords +
                     kLoadStateHeaderDwords + kRegsStateDwords + kDispatchTailDwords + kFenceDwords;
    return TargetError::Ok;
}

// Build the whole canonical stream into caller memory. On success outDwords is
// set and optional outCodeDigest reports FNV-1a over the exact real CS bytes
// consumed (the PM4 references those bytes at shaderIova; it does not embed
// them). All explicit arguments are validated before out is modified.
inline TargetError emitA690ComputeSubmission(const ComputeSubmission &s, uint32_t *out,
                                             size_t capacity, size_t *outDwords,
                                             uint64_t *outCodeDigest = nullptr) {
    if (outDwords == nullptr) return TargetError::InvalidArgument;
    size_t required = 0U;
    const TargetError e = validateComputeSubmission(s, required);
    if (e != TargetError::Ok) return e;
    if (out == nullptr) return TargetError::InvalidArgument;
    if (required > capacity) return TargetError::BufferOverflow;
    ComputePm4Builder b(kChipIdA690, out, capacity);
    if (!b.emitRestorePrefix()) return b.error();
    if (!b.emitProgramState(s.shader, s.shaderIova)) return b.error();
    if (!b.emitShaderPreload(s.shader, s.shaderIova)) return b.error();
    if (s.constantCountDwords != 0U &&
        !b.emitConstantsDirect(s.constantDstVec4, s.constantDwords, s.constantCountDwords))
        return b.error();
    if (!b.emitUavDescriptorTableLoad(s.descriptorTableIova, s.ssboCount)) return b.error();
    if (!b.emitUavBaseAndSize(s.descriptorTableIova, s.ssboCount)) return b.error();
    if (!b.emitDispatchTail(s.shader, s.shaderIova, s.groupsX, s.groupsY, s.groupsZ)) return b.error();
    if (!b.emitFence(s.fenceIova, s.fenceValue, s.fenceIrq)) return b.error();
    if (b.dwords() != required) return TargetError::InvalidPayload; // internal consistency guard
    *outDwords = b.dwords();
    if (outCodeDigest != nullptr) *outCodeDigest = computeCodeFnv1a64(s.shaderCode, s.shaderDwords);
    return TargetError::Ok;
}

struct ComputeVerifyReport {
    TargetError error = TargetError::Ok;
    uint32_t packetCount = 0, type4Packets = 0, type7Packets = 0;
    uint32_t stateLoads = 0, shaderLoads = 0, constantLoads = 0, descriptorLoads = 0;
    uint32_t computeDispatches = 0, fences = 0, restoreRegisters = 0;
    uint32_t numSamp = 0, numUavs = 0, alignedConstLenVec4 = 0;
    uint32_t sharedSizeUnits = 0, constantRamMode = 0;
    uint32_t fullRegFootprint = 0, halfRegFootprint = 0, branchstackHw = 0;
    uint32_t threadsizeBit = 0, mergedRegs = 0;
    uint32_t localX = 0, localY = 0, localZ = 0;
    uint32_t globalX = 0, globalY = 0, globalZ = 0;
    uint32_t groupsX = 0, groupsY = 0, groupsZ = 0;
    uint32_t localIdRegId = 0, workgroupIdRegId = 0;
    uint64_t shaderIova = 0, descriptorTableIova = 0, fenceIova = 0;
    uint32_t fenceValue = 0;
    bool fenceIrq = false;
};

// Independent canonical-stream verifier: exact emission order of
// emitA690ComputeSubmission (constant packet required iff constlen aligns >0).
// Checks odd parity, packet structure, reserved bits and redundant values
// (CNTL_1/HLSQ mode, UAV base==table load, shader base==preload, NDRANGE
// local/global == groups*local, cache-flush fence). It does not dereference or
// validate contents of external GPU memory (shader words/descriptors).
inline ComputeVerifyReport verifyA690ComputeStream(const uint32_t *words, size_t count) {
    ComputeVerifyReport r{};
    if (words == nullptr || count == 0U) { r.error = TargetError::InvalidArgument; return r; }
    size_t i = 0U; uint32_t lastType7Count = 0U; const uint32_t *p = nullptr;
    auto fail = [&](TargetError e) -> ComputeVerifyReport { r.error = e; return r; };
    auto read4 = [&](uint32_t regWant, uint32_t countWant) -> const uint32_t * {
        if (i >= count) { r.error = TargetError::Truncated; return nullptr; }
        const uint32_t h = words[i];
        if ((h >> 28) != 4U) { r.error = TargetError::InvalidOpcode; return nullptr; }
        if (((h >> 7) & 1U) != pm4OddParityBit(h & 0x7fU)) { r.error = TargetError::ParityMismatch; return nullptr; }
        if ((h & (1U << 26)) != 0U) { r.error = TargetError::InvalidPayload; return nullptr; }
        const uint32_t cnt = h & 0x7fU, reg = (h >> 8) & 0x3ffffU;
        if (((h >> 27) & 1U) != pm4OddParityBit(reg)) { r.error = TargetError::ParityMismatch; return nullptr; }
        if (cnt == 0U || reg == 0U) { r.error = TargetError::InvalidPayload; return nullptr; }
        if (static_cast<size_t>(cnt) + 1U > count - i) { r.error = TargetError::Truncated; return nullptr; }
        if (reg != regWant || cnt != countWant) { r.error = TargetError::InvalidPayload; return nullptr; }
        const uint32_t *q = words + i + 1U;
        i += static_cast<size_t>(cnt) + 1U; ++r.type4Packets; ++r.packetCount;
        return q;
    };
    auto read7 = [&](uint32_t opWant, uint32_t countWant) -> const uint32_t * {
        if (i >= count) { r.error = TargetError::Truncated; return nullptr; }
        const uint32_t h = words[i];
        if ((h >> 28) != 7U) { r.error = TargetError::InvalidOpcode; return nullptr; }
        if (((h >> 15) & 1U) != pm4OddParityBit(h & 0x3fffU)) { r.error = TargetError::ParityMismatch; return nullptr; }
        const uint32_t cnt = h & 0x3fffU, op = (h >> 16) & 0x7fU;
        if (((h >> 23) & 1U) != pm4OddParityBit(op)) { r.error = TargetError::ParityMismatch; return nullptr; }
        if ((h & 0x00004000U) != 0U || (h & 0x0f000000U) != 0U) { r.error = TargetError::InvalidPayload; return nullptr; }
        if (static_cast<size_t>(cnt) + 1U > count - i) { r.error = TargetError::Truncated; return nullptr; }
        if (op != opWant || (countWant != 0xffffffffU && cnt != countWant)) {
            r.error = TargetError::InvalidPayload; return nullptr;
        }
        const uint32_t *q = words + i + 1U;
        i += static_cast<size_t>(cnt) + 1U; lastType7Count = cnt;
        ++r.type7Packets; ++r.packetCount;
        return q;
    };
    auto payload = [&]() -> ComputeVerifyReport { r.error = TargetError::InvalidPayload; return r; };
    auto pair = [](const uint32_t *q) -> uint64_t {
        return static_cast<uint64_t>(q[1]) | (static_cast<uint64_t>(q[2]) << 32);
    };
    auto regPair = [](const uint32_t *q) -> uint64_t {
        return static_cast<uint64_t>(q[0]) | (static_cast<uint64_t>(q[1]) << 32);
    };

    p = read4(0xae0fU, 1U); if (p == nullptr) return r;
    if (p[0] != 0x00000020U) return payload();
    p = read4(0xae04U, 1U); if (p == nullptr) return r; if (p[0] != 0U) return payload();
    p = read4(0xaaf2U, 1U); if (p == nullptr) return r; if (p[0] != 0x00c00000U) return payload();
    p = read4(0x9804U, 2U); if (p == nullptr) return r;
    if (p[0] != 0x0000001fU || p[1] != 0x00000007U) return payload();
    p = read4(0xa0f8U, 1U); if (p == nullptr) return r; if (p[0] != 7U) return payload();
    p = read4(0xb600U, 1U); if (p == nullptr) return r; if (p[0] != 0x04c00000U) return payload();
    p = read4(0x8600U, 1U); if (p == nullptr) return r; if (p[0] != 0U) return payload();
    p = read4(0xae03U, 1U); if (p == nullptr) return r; if (p[0] != 0x00001400U) return payload();
    p = read4(0xae00U, 1U); if (p == nullptr) return r; if (p[0] != 0x01200000U) return payload();
    p = read4(0xbe04U, 1U); if (p == nullptr) return r; if (p[0] != 0U) return payload();
    p = read4(0x9600U, 1U); if (p == nullptr) return r; if (p[0] != 0x02000400U) return payload();
    p = read4(0x0e12U, 1U); if (p == nullptr) return r; if (p[0] != 1U) return payload();
    r.restoreRegisters = 13U;

    p = read4(kRegSpModeCntl, 1U); if (p == nullptr) return r;
    if (p[0] != 0x00000005U) return payload(); // demotion=1, ISAMMODE_GL=2
    p = read4(kRegSpUpdateCntl, 1U); if (p == nullptr) return r;
    if (p[0] != 0x000000bfU) return payload(); // vs..cs=0x3f | gfx_uav=0x80, no cs_uav
    p = read4(kRegSpCsConstConfig, 1U); if (p == nullptr) return r;
    if ((p[0] & ~0x3ffU) != 0U || (p[0] & 0x300U) != 0x100U) return payload();
    r.alignedConstLenVec4 = (p[0] & 0xffU) * 4U;
    if (r.alignedConstLenVec4 > 512U) return payload();
    r.constantRamMode = computeConstantRamMode(r.alignedConstLenVec4);

    p = read4(kRegSpCsConfig, 1U); if (p == nullptr) return r;
    if ((p[0] & ~0x1fffff0fU) != 0U || (p[0] & 0x10fU) != 0x100U) return payload();
    r.numSamp = (p[0] >> 17) & 0x1fU; r.numUavs = (p[0] >> 22) & 0x7fU;
    if (((p[0] >> 9) & 0xffU) != r.numSamp || r.numUavs == 0U) return payload();
    p = read4(kRegSpCsInstrSize, 1U); if (p == nullptr) return r;
    if (p[0] == 0U || p[0] > 0x0fffffffU) return payload();
    const uint32_t instrLen = p[0];

    p = read4(kRegSpCsCntl0, 1U); if (p == nullptr) return r;
    const uint32_t allowedCntl0 = (0x3fU << 1) | (0x3fU << 7) | (0x7fU << 13) |
                                 (1U << 20) | 0x80000000U;
    if ((p[0] & ~allowedCntl0) != 0U) return payload();
    r.halfRegFootprint = (p[0] >> 1) & 0x3fU; r.fullRegFootprint = (p[0] >> 7) & 0x3fU;
    r.branchstackHw = (p[0] >> 13) & 0x7fU;
    r.threadsizeBit = (p[0] >> 20) & 1U; r.mergedRegs = (p[0] >> 31) & 1U;
    if ((r.branchstackHw & 1U) != 0U) return payload();
    p = read4(kRegSpCsCntl1, 1U); if (p == nullptr) return r;
    if ((p[0] & ~0x7fU) != 0U) return payload();
    r.sharedSizeUnits = p[0] & 0x1fU;
    if (r.sharedSizeUnits == 0U || ((p[0] >> 5) & 3U) != r.constantRamMode) return payload();
    p = read4(kRegHlsqCsCtrlReg1, 1U); if (p == nullptr) return r;
    if (p[0] != (1U | (r.constantRamMode << 5))) return payload();

    p = read4(kRegSpCsConstConfig0, 1U); if (p == nullptr) return r;
    const uint32_t assignWord = p[0];
    if (((assignWord >> 8) & 0xffU) != kInvalidRegId || ((assignWord >> 16) & 0xffU) != kInvalidRegId ||
        (assignWord & 0xffU) > kInvalidRegId || (assignWord >> 24) > kInvalidRegId) return payload();
    r.workgroupIdRegId = assignWord & 0xffU; r.localIdRegId = assignWord >> 24;
    p = read4(kRegSpCsWgeCntl, 1U); if (p == nullptr) return r;
    if ((p[0] & ~0x2ffU) != 0U || (p[0] & 0xffU) != kInvalidRegId ||
        ((p[0] >> 9) & 1U) != r.threadsizeBit) return payload();
    p = read4(kRegSpCsWieCntl0, 1U); if (p == nullptr) return r;
    if (p[0] != assignWord) return payload();
    p = read4(kRegSpCsWieCntl1, 1U); if (p == nullptr) return r;
    if ((p[0] & ~0x2ffU) != 0U || (p[0] & 0xffU) != kInvalidRegId ||
        ((p[0] >> 9) & 1U) != r.threadsizeBit) return payload();

    p = read4(kRegSpCsBaseLo, 2U); if (p == nullptr) return r;
    r.shaderIova = regPair(p);
    if (validateStreamIova(r.shaderIova, 32U) != TargetError::Ok) return payload();
    p = read4(kRegSpCsInstrSize, 1U); if (p == nullptr) return r;
    if (p[0] != instrLen) return payload();

    p = read7(kCpLoadState6Frag, 3U); if (p == nullptr) return r;
    if ((p[0] & 0x3fffU) != 0U || ((p[0] >> 14) & 3U) != 0U ||
        ((p[0] >> 16) & 3U) != kStateSrcIndirect ||
        ((p[0] >> 18) & 0xfU) != kStateBlockCsShader ||
        (p[0] >> 22) != (instrLen < kInstrCacheSize ? instrLen : kInstrCacheSize) ||
        pair(p) != r.shaderIova) return payload();
    ++r.stateLoads; ++r.shaderLoads;
    if (r.alignedConstLenVec4 != 0U) {
        p = read7(kCpLoadState6Frag, 0xffffffffU); if (p == nullptr) return r;
        const uint32_t cnt = lastType7Count, dst = p[0] & 0x3fffU, units = p[0] >> 22;
        if (dst != 0U || cnt < 7U || (cnt - 3U) % 4U != 0U ||
            ((p[0] >> 14) & 3U) != kStateTypeConstants ||
            ((p[0] >> 16) & 3U) != kStateSrcDirect ||
            ((p[0] >> 18) & 0xfU) != kStateBlockCsShader || units == 0U || units > 1023U ||
            cnt != 3U + units * 4U || p[1] != 0U || p[2] != 0U ||
            units > r.alignedConstLenVec4 || units + 4U <= r.alignedConstLenVec4) return payload();
        ++r.stateLoads; ++r.constantLoads;
    }

    p = read7(kCpLoadState6Frag, 3U); if (p == nullptr) return r;
    if ((p[0] & 0x3fffU) != 0U || ((p[0] >> 14) & 3U) != kStateTypeUav ||
        ((p[0] >> 16) & 3U) != kStateSrcIndirect ||
        ((p[0] >> 18) & 0xfU) != kStateBlockCsShader || (p[0] >> 22) != r.numUavs) return payload();
    r.descriptorTableIova = pair(p);
    if (validateStreamIova(r.descriptorTableIova, 64U) != TargetError::Ok) return payload();
    ++r.stateLoads; ++r.descriptorLoads;
    p = read4(kRegSpCsUavBaseLo, 2U); if (p == nullptr) return r;
    if (regPair(p) != r.descriptorTableIova) return payload();
    p = read4(kRegSpCsUsize, 1U); if (p == nullptr) return r;
    if ((p[0] & ~0x7fU) != 0U || p[0] != r.numUavs) return payload();

    p = read7(kCpSetMarker, 1U); if (p == nullptr) return r;
    if (p[0] != kRm6Compute) return payload();
    p = read4(kRegSpCsBaseLo, 2U); if (p == nullptr) return r;
    if (regPair(p) != r.shaderIova) return payload();
    p = read4(kRegSpCsNdrange0, 7U); if (p == nullptr) return r;
    if ((p[0] & 3U) != 3U || p[2] != 0U || p[4] != 0U || p[6] != 0U) return payload();
    r.localX = ((p[0] >> 2) & 0x3ffU) + 1U;
    r.localY = ((p[0] >> 12) & 0x3ffU) + 1U;
    r.localZ = ((p[0] >> 22) & 0x3ffU) + 1U;
    r.globalX = p[1]; r.globalY = p[3]; r.globalZ = p[5];
    if (r.globalX == 0U || r.globalY == 0U || r.globalZ == 0U ||
        static_cast<uint64_t>(r.localX) * r.localY * r.localZ > kTargetA690.maxComputeInvocations)
        return payload();
    p = read4(kRegSpCsKernelGroupX, 3U); if (p == nullptr) return r;
    if (p[0] != 1U || p[1] != 1U || p[2] != 1U) return payload();
    p = read7(kCpExecCs, 4U); if (p == nullptr) return r;
    if (p[0] != 0U || p[1] == 0U || p[2] == 0U || p[3] == 0U) return payload();
    r.groupsX = p[1]; r.groupsY = p[2]; r.groupsZ = p[3];
    if (static_cast<uint64_t>(r.groupsX) * r.localX != r.globalX ||
        static_cast<uint64_t>(r.groupsY) * r.localY != r.globalY ||
        static_cast<uint64_t>(r.groupsZ) * r.localZ != r.globalZ) return payload();
    ++r.computeDispatches;

    p = read7(kCpEventWrite, 4U); if (p == nullptr) return r;
    if ((p[0] & 0x7ffffff0U) != 0U || (p[0] & 0xffU) != kEventCacheFlushTs) return payload();
    r.fenceIrq = (p[0] & 0x80000000U) != 0U;
    r.fenceIova = static_cast<uint64_t>(p[1]) | (static_cast<uint64_t>(p[2]) << 32);
    r.fenceValue = p[3];
    if (validateStreamIova(r.fenceIova, 8U) != TargetError::Ok) return payload();
    ++r.fences;
    if (i != count) return fail(TargetError::InvalidPayload); // trailing words not allowed
    return r;
}

} // namespace gaokun::a690::compute
#endif // GAOKUN_A690_COMPUTE_PM4_H
