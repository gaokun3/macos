// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunA690Pm4.h: NativeMetal A690 (Adreno 690 / A6xx / 0x06090000) PM4 emitter.
//
// Calibration status: host-verified against Mesa register/PM4 definitions only.
// NOT hardware-verified. The encoder intentionally exposes only a small, checked
// subset of A6xx PM4; it is not a complete OpenGL/Vulkan/OpenCL driver.
//
// Reference definitions (read-only inputs used to derive every constant below):
//   .build/.cache/mesa-work/src/freedreno/registers/adreno/adreno_pm4.xml
//   .build/.cache/mesa-work/src/freedreno/registers/adreno/a6xx.xml
//   .build/.cache/mesa-work/src/freedreno/registers/adreno/a6xx_enums.xml
//   Mesa common/freedreno_pm4.h, computerator/a6xx.cc, drm/freedreno_pipe.c,
//   vulkan/tu_cmd_buffer.cc, vulkan/tu_clear_blit.cc.
// A740/A750 opcodes, registers, fields and markers are never substituted here.
//
// Freestanding requirement: this header depends only on <stddef.h>/<stdint.h>,
// uses no libc/OS calls, no dynamic allocation, no exceptions and no RTTI.
#ifndef GAOKUN_A690_PM4_H
#define GAOKUN_A690_PM4_H
#include <stddef.h>
#include <stdint.h>

namespace gaokun::a690 {

// ---------------------------------------------------------------------------
// Chip identity / target gate
// ---------------------------------------------------------------------------
constexpr uint32_t kChipIdA690 = 0x06090000U;
// Real A740/A750 IDs from upstream schema resource.rs (used only as rejection cases).
constexpr uint32_t kChipIdA740 = 0x43050a01U;
constexpr uint32_t kChipIdA750 = 0x43051401U;
constexpr uint32_t kDevGenA6xx = 6U;

enum class TargetError : int {
    Ok = 0,
    UnsupportedChip = -1,
    BufferOverflow = -2,
    BadAlignment = -3,
    InvalidOpcode = -4,
    ParityMismatch = -5,
    InvalidArgument = -6,
    InvalidPayload = -7,
    Truncated = -8,
    RangeOverflow = -9,
};

// A690 compute limits derived from the Mesa A6xx definitions:
//  - SP_CS_NDRANGE_0 LOCALSIZEX/Y/Z are 10-bit fields storing (size - 1):
//    each dimension is 1..1024. Mesa tu_device.cc gives A6xx non-A702
//    maxComputeWorkGroupSize = 1024 on every axis (A690 is not A702).
//  - maxComputeInvocations = 2048: freedreno_dev_info.py A6xxGPUInfo defaults
//    threadsize_base=64 and max_waves=16; a6xx_base supports_double_threadsize
//    is true and tu_device.cc exposes 64*2*16=2048 unless the drirc
//    restrict_subgroup_size_64 option is enabled. The caller must preprogram
//    SP_CS_CNTL_0 THREADSIZE to match its local size/wave mode; this tail does
//    not write SP_CS_CNTL_0 and cannot verify the programmed wave mode.
struct ChipTarget {
    uint32_t chipId;
    uint32_t devGen;
    uint32_t maxComputeWgX;
    uint32_t maxComputeWgY;
    uint32_t maxComputeWgZ;
    uint32_t maxComputeInvocations;
};

constexpr ChipTarget kTargetA690{
    kChipIdA690, kDevGenA6xx, 1024U, 1024U, 1024U, 2048U
};
static_assert(kTargetA690.maxComputeWgX * kTargetA690.maxComputeWgY *
              kTargetA690.maxComputeWgZ >= kTargetA690.maxComputeInvocations);

inline constexpr TargetError validateChipTarget(uint32_t chipId) {
    if (chipId != kChipIdA690) return TargetError::UnsupportedChip;
    return TargetError::Ok;
}
static_assert(validateChipTarget(kChipIdA690) == TargetError::Ok);
static_assert(validateChipTarget(kChipIdA740) == TargetError::UnsupportedChip);
static_assert(validateChipTarget(kChipIdA750) == TargetError::UnsupportedChip);

// ---------------------------------------------------------------------------
// A6xx PM4 odd-parity headers (adreno_pm4.xml / freedreno_pm4.h)
// Type-4: bits[6:0] count (1..127), bit7 count parity, bits[25:8] 18-bit
//         register offset, bit27 reg parity, bits[31:28] = 4.
// Type-7: bits[13:0] count (0..16383), bit15 count parity, bits[22:16] opcode,
//         bit23 opcode parity, bits[27:24] = 0, bits[31:28] = 7.
// ---------------------------------------------------------------------------
inline constexpr uint32_t pm4OddParityBit(uint32_t val) {
    val ^= val >> 16;
    val ^= val >> 8;
    val ^= val >> 4;
    val &= 0xfU;
    return (0x9669U >> val) & 1U;
}

inline constexpr uint32_t pm4Type4Header(uint32_t regOffset, uint32_t count) {
    return (4U << 28) |
           (count & 0x7fU) |
           (pm4OddParityBit(count & 0x7fU) << 7) |
           ((regOffset & 0x3ffffU) << 8) |
           (pm4OddParityBit(regOffset & 0x3ffffU) << 27);
}

inline constexpr uint32_t pm4Type7Header(uint32_t opcode, uint32_t count) {
    return (7U << 28) |
           (count & 0x3fffU) |
           (pm4OddParityBit(count & 0x3fffU) << 15) |
           ((opcode & 0x7fU) << 16) |
           (pm4OddParityBit(opcode & 0x7fU) << 23);
}

// ---------------------------------------------------------------------------
// Verified A6xx CP opcodes (adreno_pm4.xml enum adreno_pm4_type3_packets)
// ---------------------------------------------------------------------------
constexpr uint32_t kCpNop              = 0x10U;
constexpr uint32_t kCpWaitForMe        = 0x13U;
constexpr uint32_t kCpWaitForIdle      = 0x26U;
constexpr uint32_t kCpExecCs           = 0x33U;
constexpr uint32_t kCpDrawIndxOffset   = 0x38U;
constexpr uint32_t kCpMemWrite         = 0x3dU;
constexpr uint32_t kCpIndirectBuffer   = 0x3fU;
constexpr uint32_t kCpSetDrawState     = 0x43U;
constexpr uint32_t kCpEventWrite       = 0x46U;
constexpr uint32_t kCpSetMarker        = 0x65U;

// A6xx CP_SET_MARKER render-mode payload bits[3:0] (a6xx_marker enum).
// bit4 is USES_GMEM, which Pm4Builder::setMarker exposes as a separate bool.
// Old misnamed value 4 was RM6_BIN_RENDER_START, not RM6_COMPUTE.
constexpr uint32_t kRm6DirectRender    = 1U;
constexpr uint32_t kRm6BinVisibility   = 2U;
constexpr uint32_t kRm6BinDirect       = 3U;
constexpr uint32_t kRm6BinRenderStart  = 4U;
constexpr uint32_t kRm6BinEndOfDraws   = 5U;
constexpr uint32_t kRm6BinResolve      = 6U;
constexpr uint32_t kRm6BinRenderEnd    = 7U;
constexpr uint32_t kRm6Compute         = 8U;
constexpr uint32_t kRm6Blit2dScale     = 12U;

// A6xx vgt_event_type values (adreno_pm4.xml enum vgt_event_type, A6xx variants).
// Old 0x14 was FLUSH_SO_3 (not CACHE_INVALIDATE); old 0x18 was
// PC_CCU_INVALIDATE_DEPTH (not a color flush). A7xx reuses 0x31 as CACHE_CLEAN.
constexpr uint32_t kEventCacheFlushTs        = 0x04U;
constexpr uint32_t kEventRbDoneTs            = 0x16U;
constexpr uint32_t kEventPcCcuInvalidateDepth = 0x18U;
constexpr uint32_t kEventPcCcuInvalidateColor = 0x19U;
constexpr uint32_t kEventPcCcuResolveTs      = 0x1aU;
constexpr uint32_t kEventPcCcuFlushDepthTs   = 0x1cU;
constexpr uint32_t kEventPcCcuFlushColorTs   = 0x1dU;
constexpr uint32_t kEventCcuResolve          = 0x1eU;
constexpr uint32_t kEventLrzClear            = 0x25U;
constexpr uint32_t kEventLrzFlushInvalidate  = 0x26U;
constexpr uint32_t kEventCacheInvalidate     = 0x31U;

inline constexpr bool isA6xxBareEvent(uint32_t eventId) {
    return eventId == kEventPcCcuInvalidateDepth ||
           eventId == kEventPcCcuInvalidateColor ||
           eventId == kEventCcuResolve ||
           eventId == kEventLrzClear ||
           eventId == kEventLrzFlushInvalidate ||
           eventId == kEventCacheInvalidate;
}

inline constexpr bool isA6xxWriteEvent(uint32_t eventId) {
    return eventId == kEventCacheFlushTs ||
           eventId == kEventRbDoneTs ||
           eventId == kEventPcCcuResolveTs ||
           eventId == kEventPcCcuFlushDepthTs ||
           eventId == kEventPcCcuFlushColorTs;
}

inline constexpr bool isA6xxRenderMarker(uint32_t mode) {
    return mode == kRm6DirectRender || mode == kRm6BinVisibility ||
           mode == kRm6BinDirect || mode == kRm6BinRenderStart ||
           mode == kRm6BinEndOfDraws || mode == kRm6BinResolve ||
           mode == kRm6BinRenderEnd || mode == kRm6Compute ||
           mode == kRm6Blit2dScale;
}

// ---------------------------------------------------------------------------
// Verified A6xx register word offsets (a6xx.xml.h). These are 32-bit register
// word indices in Type-4 headers, NOT byte offsets and NOT A7xx offsets.
// ---------------------------------------------------------------------------
// SP_CS_BASE (0xa9b4/0xa9b5): 64-bit shader base, address align="32".
// Old name SP_CS_OBJ_START was A5xx; old SP_CS_IBO (0xa9e0) does not exist on
// A6xx and actually aliases SP_PS_SAMPLER_BASE, so it was removed.
constexpr uint32_t kRegSpCsBaseLo = 0xa9b4U;
// SP_CS_NDRANGE_0..6. On A6xx these are SP_CS_* registers (0xb990..0xb996),
// not "HLSQ_CS_NDRANGE". NDRANGE_2/4/6 are global offsets.
constexpr uint32_t kRegSpCsNdrange0 = 0xb990U;
// SP_CS_KERNEL_GROUP_X/Y/Z (0xb999/0xb99a/0xb99b). Old 0xb99b-only write
// actually hit Z and adjacent undefined state.
constexpr uint32_t kRegSpCsKernelGroupX = 0xb999U;
// GRAS_SC_WINDOW_SCISSOR_TL/BR (a6xx_reg_xy: X bits[13:0], Y bits[29:16]).
constexpr uint32_t kRegGrasScWindowScissorTl = 0x80f0U;
constexpr uint32_t kRegGrasScWindowScissorBr = 0x80f1U;
// RB_MRT[0].BUF_INFO = RB_MRT base 0x8820 + stride 8 + offset 2.
// RB_MRT[0].BASE is the 64-bit register at 0x8825/0x8826.
// Old 0x8820 was RB_MRT0.CONTROL and old 0x8821 was RB_MRT0.BLEND_CONTROL.
constexpr uint32_t kRegRbMrt0BufInfo = 0x8822U;
constexpr uint32_t kRegRbMrt0BaseLo  = 0x8825U;

// A6xx RB_MRT.BUF_INFO valid fields: COLOR_FORMAT[7:0], COLOR_TILE_MODE[9:8],
// UNK10 bit10, COLOR_SWAP[14:13]. A7xx-only LOSSLESSCOMPEN(11)/MUTABLEEN(16)
// and A7xx "align=1" extended fields are rejected by emitDirectDraw.
constexpr uint32_t kMrtBufInfoMaskA6xx = 0x000067ffU;
// a6xx_reg_xy coordinates are 14-bit: scissor BR is inclusive, so sizes
// 1..16384 are representable as (size - 1).
constexpr uint32_t kScissorCoordMax = 0x3fffU;
// CP_INDIRECT_BUFFER.IB_SIZE is a 20-bit dword count (not bytes).
constexpr uint32_t kIndirectSizeMax = 0x000fffffU;

// CP_SET_DRAW_STATE one-group payload descriptor. Each group occupies exactly
// three payload dwords (3*n dwords total for n groups):
//   word0 = COUNT[15:0] | DIRTY[16] | DISABLE[17] | DISABLE_ALL_GROUPS[18]
//           | BINNING[20] | GMEM[21] | SYSMEM[22] | GROUP_ID[28:24] on A690
//   word1 = ADDR_LO, word2 = ADDR_HI (64-bit state IOVA)
// COUNT is the state block size in dwords. LOAD_IMMED bit19 is A5XX-only and
// is not accepted here (nor are the unused bits 23/30/31). GROUP_ID bit29
// (A750+) is rejected. The hardware array length is 100 groups; this
// builder emits one group per call.
struct DrawStateGroup {
    // A690 exposes 32 draw-state groups: XML GROUP_ID bits[24:29] has its
    // bit29 usable only from A750, and Mesa a6xx_base max_draw_states=32.
    uint32_t groupId = 0;       // 0..31 on A690
    uint32_t stateDwords = 0;   // 0..0xffff
    uint64_t stateIova = 0;     // nonzero/4-byte aligned when enabled
    bool dirty = false;
    bool disable = false;
    bool disableAllGroups = false;
    bool binning = false;
    bool gmem = false;
    bool sysmem = false;
};

// ---------------------------------------------------------------------------
// A690 PM4 command stream builder (zero allocation, atomic compound emits)
//
// Error model: the first failure latches err_ permanently. Once err_ != Ok every
// mutating method returns false and writes nothing. Every compound emitter
// validates all arguments first, then reserves its exact total dword count, and
// only then writes. Thus BufferOverflow/validation failures never leave a
// partially emitted packet in the buffer and never advance dwords().
// ---------------------------------------------------------------------------
// Arguments for Pm4Builder::emitComputeDispatch. See that method for the exact
// A6xx SP_CS_NDRANGE / CP_EXEC_CS semantics and validation.
struct ComputeDispatch {
    uint64_t shaderIova = 0;  // SP_CS_BASE, nonzero, 32-byte aligned
    uint32_t localX = 0;
    uint32_t localY = 0;
    uint32_t localZ = 0;
    uint32_t groupsX = 0;
    uint32_t groupsY = 0;
    uint32_t groupsZ = 0;
};

class Pm4Builder {
public:
    Pm4Builder(uint32_t chipId, uint32_t *buf, size_t maxDwords)
        : chipId_(chipId), buf_(buf), cap_(maxDwords) {
        if (validateChipTarget(chipId) != TargetError::Ok) {
            err_ = TargetError::UnsupportedChip;
        } else if (buf == nullptr) {
            err_ = TargetError::InvalidArgument;
        }
    }

    uint32_t chipId() const { return chipId_; }
    TargetError error() const { return err_; }
    size_t dwords() const { return len_; }
    const uint32_t *data() const { return buf_; }

    // Raw single-word append. The caller owns word validity; verifier will
    // reject words that are not part of the checked subset.
    bool emitRaw(uint32_t w) {
        if (err_ != TargetError::Ok) return false;
        if (len_ >= cap_) return reject(TargetError::BufferOverflow);
        buf_[len_++] = w;
        return true;
    }

    // Type-4 single register write. reg is an A6xx register word offset
    // (1..0x3ffff); 0 is rejected rather than emitting an invalid header.
    bool writeReg(uint32_t reg, uint32_t val) {
        if (err_ != TargetError::Ok) return false;
        if (reg == 0U || reg > 0x3ffffU) return reject(TargetError::InvalidArgument);
        if (!reserve(2U)) return false;
        put(pm4Type4Header(reg, 1U));
        put(val);
        return true;
    }

    // Type-4 64-bit register write at regLo/regLo+1.
    bool writeReg64(uint32_t regLo, uint64_t val) {
        if (err_ != TargetError::Ok) return false;
        if (regLo == 0U || regLo > 0x3fffeU) return reject(TargetError::InvalidArgument);
        if (!reserve(3U)) return false;
        put(pm4Type4Header(regLo, 2U));
        put(static_cast<uint32_t>(val & 0xffffffffULL));
        put(static_cast<uint32_t>(val >> 32));
        return true;
    }

    // CP_NOP with zero payload dwords (Type-7 opcode 0x10 count 0).
    bool nop() { return emitRaw(pm4Type7Header(kCpNop, 0U)); }
    // CP_WAIT_FOR_IDLE / CP_WAIT_FOR_ME: Type-7 count 0.
    bool waitForIdle() { return emitRaw(pm4Type7Header(kCpWaitForIdle, 0U)); }
    bool waitForMe() { return emitRaw(pm4Type7Header(kCpWaitForMe, 0U)); }

    // CP_SET_MARKER count=1: payload[0] = MODE[3:0] | USES_GMEM[4].
    // markerMode must be a known A6xx render marker (1..8 or 12). MARKER_MODE
    // bit8 (IFPC path) is intentionally not accepted.
    bool setMarker(uint32_t markerMode, bool usesGmem = false) {
        if (err_ != TargetError::Ok) return false;
        if (!isA6xxRenderMarker(markerMode)) return reject(TargetError::InvalidArgument);
        if (!reserve(2U)) return false;
        put(pm4Type7Header(kCpSetMarker, 1U));
        put((markerMode & 0x0fU) | (usesGmem ? 0x10U : 0U));
        return true;
    }

    // CP_EVENT_WRITE count=1: payload[0] = EVENT[7:0] | IRQ[31].
    // Only non-memory bare events are accepted here. CACHE_FLUSH_TS/RB_DONE_TS/
    // PC_CCU_FLUSH_*_TS/PC_CCU_RESOLVE_TS must use eventWriteWithValue().
    bool eventWrite(uint32_t eventId, bool irq = false) {
        if (err_ != TargetError::Ok) return false;
        if (!isA6xxBareEvent(eventId)) return reject(TargetError::InvalidArgument);
        if (!reserve(2U)) return false;
        put(pm4Type7Header(kCpEventWrite, 1U));
        put(eventId | (irq ? 0x80000000U : 0U));
        return true;
    }

    // CP_EVENT_WRITE count=4 (A5xx-A6xx encoding):
    //   payload[0] = EVENT[7:0] | IRQ[31] (TIMESTAMP bit30 is not exposed here)
    //   payload[1] = ADDR_LO, payload[2] = ADDR_HI, payload[3] = value
    // For CACHE_FLUSH_TS hardware completes the flush and writes payload[3]
    // to the 8-byte-aligned destination when done. For RB_DONE_TS this writes
    // the explicit value after RB completion. Do not set TIMESTAMP here: the
    // explicit value is what host-polling fences need.
    // A6xx cache ordering (Mesa tu6_emit_flushes/fd_gpu_events<A6XX>): clean
    // dirty color CCU with PC_CCU_FLUSH_COLOR_TS(0x1d) before invalidating it
    // with PC_CCU_INVALIDATE_COLOR(0x19); likewise FLUSH_DEPTH_TS(0x1c)
    // before INVALIDATE_DEPTH(0x18). PC_CCU_*INVALIDATE* is not a clean.
    // CACHE_FLUSH_TS cleans UCHE; CACHE_INVALIDATE(0x31) only invalidates
    // GPU read caches. There is no A6xx event named CACHE_FLUSH (that is
    // A2XX-A4XX); the A7xx CACHE_CLEAN=0x31 has different semantics.
    bool eventWriteWithValue(uint32_t eventId, uint64_t dstIova, uint32_t value,
                             bool irq = false) {
        if (err_ != TargetError::Ok) return false;
        if (!isA6xxWriteEvent(eventId)) return reject(TargetError::InvalidArgument);
        if (dstIova == 0ULL) return reject(TargetError::InvalidArgument);
        if ((dstIova & 7ULL) != 0ULL) return reject(TargetError::BadAlignment);
        if (!reserve(5U)) return false;
        put(pm4Type7Header(kCpEventWrite, 4U));
        put(eventId | (irq ? 0x80000000U : 0U));
        put(static_cast<uint32_t>(dstIova & 0xffffffffULL));
        put(static_cast<uint32_t>(dstIova >> 32));
        put(value);
        return true;
    }

    // A6xx GPU completion fence: CP_EVENT_WRITE(CACHE_FLUSH_TS=0x04, count=4,
    // ADDR, fenceValue). This is the A5XX-A6XX encoding used by Mesa
    // fd_pipe_emit_fence() and tu_autotune::write_fence_cs(). Once the host
    // observes fenceValue at dstIova, dirty UCHE data from earlier GPU work has
    // been flushed to memory. The host must poll memory; this method does not
    // emit a host wait. It does NOT clean color/depth CCU render-target data:
    // for draw/CCU output emit PC_CCU_FLUSH_COLOR_TS (0x1d) /
    // PC_CCU_FLUSH_DEPTH_TS (0x1c) (via eventWriteWithValue) or a resolve first.
    bool emitCacheFlushFence(uint64_t dstIova, uint32_t fenceValue, bool irq = false) {
        return eventWriteWithValue(kEventCacheFlushTs, dstIova, fenceValue, irq);
    }

    // A6xx UCHE invalidate event: CP_EVENT_WRITE count=1 EVENT=CACHE_INVALIDATE
    // (0x31). Direction is memory -> GPU: later GPU reads refetch from memory.
    // It is not a write-back/fence for prior GPU writes.
    bool cacheInvalidate(bool irq = false) {
        return eventWrite(kEventCacheInvalidate, irq);
    }

    // CP_MEM_WRITE count=3: ADDR_LO, ADDR_HI, value. This is an explicit CP
    // memory write only; it is NOT a completion fence and makes no claim that
    // prior shader/RB writes are visible. Use emitCacheFlushFence() for that.
    bool memWrite32(uint64_t dstIova, uint32_t value) {
        if (err_ != TargetError::Ok) return false;
        if (dstIova == 0ULL) return reject(TargetError::InvalidArgument);
        if ((dstIova & 3ULL) != 0ULL) return reject(TargetError::BadAlignment);
        if (!reserve(4U)) return false;
        put(pm4Type7Header(kCpMemWrite, 3U));
        put(static_cast<uint32_t>(dstIova & 0xffffffffULL));
        put(static_cast<uint32_t>(dstIova >> 32));
        put(value);
        return true;
    }

    // CP_INDIRECT_BUFFER count=3: IB_BASE_LO, IB_BASE_HI, IB_SIZE.
    // IB_SIZE is in dwords and must fit the 20-bit field (1..0xfffff).
    bool indirectBuffer(uint64_t ibIova, uint32_t ibDwords) {
        if (err_ != TargetError::Ok) return false;
        if (ibIova == 0ULL) return reject(TargetError::InvalidArgument);
        if ((ibIova & 3ULL) != 0ULL) return reject(TargetError::BadAlignment);
        if (ibDwords == 0U || ibDwords > kIndirectSizeMax) {
            return reject(TargetError::InvalidArgument);
        }
        if (!reserve(4U)) return false;
        put(pm4Type7Header(kCpIndirectBuffer, 3U));
        put(static_cast<uint32_t>(ibIova & 0xffffffffULL));
        put(static_cast<uint32_t>(ibIova >> 32));
        put(ibDwords);
        return true;
    }

    // CP_SET_DRAW_STATE for one state group (count=3 payload dwords).
    // The referenced state buffer is caller-owned and must already be present
    // in GPU memory; this only emits the group descriptor/address.
    bool setDrawStateGroup(const DrawStateGroup &g) {
        if (err_ != TargetError::Ok) return false;
        if (g.groupId > 31U || g.stateDwords > 0xffffU) {
            return reject(TargetError::InvalidArgument);
        }
        if (g.disableAllGroups) {
            if (g.disable || g.stateDwords != 0U || g.stateIova != 0ULL || g.dirty ||
                g.binning || g.gmem || g.sysmem) {
                return reject(TargetError::InvalidArgument);
            }
        } else if (g.disable) {
            if (g.stateIova != 0ULL && (g.stateIova & 3ULL) != 0ULL) {
                return reject(TargetError::BadAlignment);
            }
            if (g.stateDwords != 0U || g.stateIova != 0ULL || g.dirty ||
                g.binning || g.gmem || g.sysmem) {
                return reject(TargetError::InvalidArgument);
            }
        } else {
            if (g.stateIova == 0ULL || g.stateDwords == 0U) {
                return reject(TargetError::InvalidArgument);
            }
            if ((g.stateIova & 3ULL) != 0ULL) return reject(TargetError::BadAlignment);
        }
        const uint32_t word0 =
            (g.stateDwords & 0xffffU) |
            (g.dirty ? (1U << 16) : 0U) |
            (g.disable ? (1U << 17) : 0U) |
            (g.disableAllGroups ? (1U << 18) : 0U) |
            (g.binning ? (1U << 20) : 0U) |
            (g.gmem ? (1U << 21) : 0U) |
            (g.sysmem ? (1U << 22) : 0U) |
            ((g.groupId & 0x1fU) << 24);
        if (!reserve(4U)) return false;
        put(pm4Type7Header(kCpSetDrawState, 3U));
        put(word0);
        put(static_cast<uint32_t>(g.stateIova & 0xffffffffULL));
        put(static_cast<uint32_t>(g.stateIova >> 32));
        return true;
    }

    // A690 compute dispatch tail (22 dwords, atomic).
    //
    // NOT a self-contained compute launch: it does NOT load shader code, does
    // not write SP_CS_CONFIG / SP_CS_INSTR_SIZE / SP_CS_CNTL_0 / SP_CS_CNTL_1 /
    // SP_CS_CONST_CONFIG / SP_MODE_CNTL / SP_UPDATE_CNTL, and does not emit
    // CP_LOAD_STATE6 constants or sampler/UAV state. The caller must have
    // already programmed those for the CS stage (see Mesa computerator a6xx
    // cs_program_emit_regs / cs_program_emit). No unknown control bits are
    // accepted: there is no raw ctrl register parameter.
    //
    // Emits, in order:
    //   1. CP_SET_MARKER payload = RM6_COMPUTE (8)
    //   2. Type-4 SP_CS_BASE (0xa9b4) count=2, 32-byte aligned shaderIova
    //   3. Type-4 SP_CS_NDRANGE_0..6 (0xb990) count=7:
    //        [0] KERNELDIM=3 | (localX-1)<<2 | (localY-1)<<12 | (localZ-1)<<22
    //        [1] GLOBALSIZE_X = localX*groupsX, [2] GLOBALOFF_X=0
    //        [3] GLOBALSIZE_Y = localY*groupsY, [4] GLOBALOFF_Y=0
    //        [5] GLOBALSIZE_Z = localZ*groupsZ, [6] GLOBALOFF_Z=0
    //   4. Type-4 SP_CS_KERNEL_GROUP_X/Y/Z (0xb999) count=3, payload 1,1,1
    //   5. CP_EXEC_CS count=4 payload [0]=0 (CP_EXEC_CS_0 reserved/unnamed),
    //      [1]=NGROUPS_X, [2]=NGROUPS_Y, [3]=NGROUPS_Z
    // Validation: local each 1..1024 and localX*localY*localZ <= 2048 (A6xx
    // maxComputeInvocations); groups each nonzero (raw hardware NGROUPS is
    // 32-bit; Vulkan's API limit of 65535 per axis is a caller-side limit);
    // each local*groups product computed in 64 bits and must be <= 0xffffffff
    // (RangeOverflow otherwise), because NDRANGE_1/3/5 are 32-bit global sizes.
    // GLOBALOFF_X/Y/Z are emitted as zero. Zero sizes/groups are rejected,
    // never treated as 1 and never clamped to 1024.
    bool emitComputeDispatch(const ComputeDispatch &d) {
        if (err_ != TargetError::Ok) return false;
        if (d.shaderIova == 0ULL) return reject(TargetError::InvalidArgument);
        if ((d.shaderIova & 0x1fULL) != 0ULL) return reject(TargetError::BadAlignment);
        if (d.localX == 0U || d.localY == 0U || d.localZ == 0U ||
            d.localX > kTargetA690.maxComputeWgX ||
            d.localY > kTargetA690.maxComputeWgY ||
            d.localZ > kTargetA690.maxComputeWgZ) {
            return reject(TargetError::InvalidArgument);
        }
        if (d.groupsX == 0U || d.groupsY == 0U || d.groupsZ == 0U) {
            return reject(TargetError::InvalidArgument);
        }
        const uint64_t invocations =
            static_cast<uint64_t>(d.localX) * d.localY * d.localZ;
        if (invocations > static_cast<uint64_t>(kTargetA690.maxComputeInvocations)) {
            return reject(TargetError::InvalidArgument);
        }
        const uint64_t gx = static_cast<uint64_t>(d.localX) * d.groupsX;
        const uint64_t gy = static_cast<uint64_t>(d.localY) * d.groupsY;
        const uint64_t gz = static_cast<uint64_t>(d.localZ) * d.groupsZ;
        if (gx > 0xffffffffULL || gy > 0xffffffffULL || gz > 0xffffffffULL) {
            return reject(TargetError::RangeOverflow);
        }
        const uint32_t nd0 =
            (3U & 0x3U) |
            (((d.localX - 1U) & 0x3ffU) << 2) |
            (((d.localY - 1U) & 0x3ffU) << 12) |
            (((d.localZ - 1U) & 0x3ffU) << 22);
        if (!reserve(22U)) return false;
        // 1. CP_SET_MARKER RM6_COMPUTE
        put(pm4Type7Header(kCpSetMarker, 1U));
        put(kRm6Compute);
        // 2. SP_CS_BASE 64-bit
        put(pm4Type4Header(kRegSpCsBaseLo, 2U));
        put(static_cast<uint32_t>(d.shaderIova & 0xffffffffULL));
        put(static_cast<uint32_t>(d.shaderIova >> 32));
        // 3. SP_CS_NDRANGE_0..6
        put(pm4Type4Header(kRegSpCsNdrange0, 7U));
        put(nd0);
        put(static_cast<uint32_t>(gx));
        put(0U);
        put(static_cast<uint32_t>(gy));
        put(0U);
        put(static_cast<uint32_t>(gz));
        put(0U);
        // 4. SP_CS_KERNEL_GROUP_X/Y/Z
        put(pm4Type4Header(kRegSpCsKernelGroupX, 3U));
        put(1U);
        put(1U);
        put(1U);
        // 5. CP_EXEC_CS
        put(pm4Type7Header(kCpExecCs, 4U));
        put(0U);
        put(d.groupsX);
        put(d.groupsY);
        put(d.groupsZ);
        return true;
    }

    // A690 minimal direct-render tail (15 dwords, atomic).
    //
    // NOT a complete render pass/pipeline: no vertex/fragment shaders, VFD,
    // PC/SP state, raster/blend/depth state, RB_MRT_PITCH/ARRAY_PITCH, or CCU
    // resolve/flush setup is emitted. The caller must have preinstalled all of
    // that (for example via CP_LOAD_STATE6 and SET_DRAW_STATE groups). This
    // emits only the checked tail:
    //   CP_SET_MARKER RM6_DIRECT_RENDER
    //   GRAS_SC_WINDOW_SCISSOR_TL = (0,0), BR = ((height-1)<<16)|(width-1)
    //   RB_MRT[0].BUF_INFO = rtBufInfo (A6xx fields only)
    //   RB_MRT[0].BASE (64-bit) = rtIova (this path imposes a stricter
    //     64-byte IOVA alignment precondition; Mesa XML declares BASE align=1)
    //   CP_DRAW_INDX_OFFSET count=3 with SOURCE_SELECT=DI_SRC_SEL_AUTO_INDEX(2),
    //     PRIM_TYPE=TRILIST(4), VIS_CULL=IGNORE_VISIBILITY(0): payload
    //     [0]=0x84, [1]=NUM_INSTANCES=1, [2]=NUM_INDICES=vertexCount.
    //     No index buffer packet is emitted because AUTO_INDEX consumes vertexCount
    //     directly. Source DMA/INDEX_SIZE or A7xx initiator bits are not accepted.
    // width/height are 1..16384 (14-bit inclusive scissor); vertexCount != 0.
    // rtBufInfo is the raw A6xx BUF_INFO word; bits outside
    // kMrtBufInfoMaskA6xx are rejected (bit11 LOSSLESSCOMPEN and bit16
    // MUTABLEEN are A7xx-only). Bit10 (UNK10) is an XML-defined A6xx field
    // whose meaning is unknown; callers should normally pass zero there.
    // The caller must also preprogram matching RB_MRT[0].CONTROL/PITCH and
    // all shader/raster state; no hardware-validation is implied.
    bool emitDirectDraw(uint64_t rtIova, uint32_t rtBufInfo,
                        uint16_t width, uint16_t height, uint32_t vertexCount) {
        if (err_ != TargetError::Ok) return false;
        if (rtIova == 0ULL) return reject(TargetError::InvalidArgument);
        if ((rtIova & 0x3fULL) != 0ULL) return reject(TargetError::BadAlignment);
        if (width == 0U || height == 0U ||
            static_cast<uint32_t>(width) - 1U > kScissorCoordMax ||
            static_cast<uint32_t>(height) - 1U > kScissorCoordMax) {
            return reject(TargetError::InvalidArgument);
        }
        if (vertexCount == 0U) return reject(TargetError::InvalidArgument);
        if ((rtBufInfo & ~kMrtBufInfoMaskA6xx) != 0U) {
            return reject(TargetError::InvalidArgument);
        }
        const uint32_t br =
            (static_cast<uint32_t>(height - 1U) << 16) |
            static_cast<uint32_t>(width - 1U);
        if (!reserve(15U)) return false;
        // CP_SET_MARKER RM6_DIRECT_RENDER
        put(pm4Type7Header(kCpSetMarker, 1U));
        put(kRm6DirectRender);
        // GRAS_SC_WINDOW_SCISSOR_TL / BR (inclusive BR)
        put(pm4Type4Header(kRegGrasScWindowScissorTl, 1U));
        put(0U);
        put(pm4Type4Header(kRegGrasScWindowScissorBr, 1U));
        put(br);
        // RB_MRT[0].BUF_INFO
        put(pm4Type4Header(kRegRbMrt0BufInfo, 1U));
        put(rtBufInfo);
        // RB_MRT[0].BASE 64-bit
        put(pm4Type4Header(kRegRbMrt0BaseLo, 2U));
        put(static_cast<uint32_t>(rtIova & 0xffffffffULL));
        put(static_cast<uint32_t>(rtIova >> 32));
        // CP_DRAW_INDX_OFFSET: TRILIST | AUTO_INDEX | IGNORE_VISIBILITY
        put(pm4Type7Header(kCpDrawIndxOffset, 3U));
        put(kPrimTrilist | (kSrcSelAutoIndex << 6) | (kVisCullIgnoreVisibility << 8));
        put(1U);
        put(vertexCount);
        return true;
    }

    // A6xx real field constants used by the draw initiator.
    static constexpr uint32_t kPrimTrilist = 4U;               // pc_di_primtype DI_PT_TRILIST
    static constexpr uint32_t kSrcSelAutoIndex = 2U;           // pc_di_src_sel DI_SRC_SEL_AUTO_INDEX
    static constexpr uint32_t kVisCullIgnoreVisibility = 0U;   // pc_di_vis_cull_mode

private:
    bool reject(TargetError e) {
        err_ = e;
        return false;
    }
    bool reserve(size_t words) {
        if (err_ != TargetError::Ok) return false;
        if (words > cap_ - len_) return reject(TargetError::BufferOverflow);
        return true;
    }
    void put(uint32_t w) { buf_[len_++] = w; }

    uint32_t chipId_ = 0;
    uint32_t *buf_ = nullptr;
    size_t cap_ = 0;
    size_t len_ = 0;
    TargetError err_ = TargetError::Ok;
};

// ---------------------------------------------------------------------------
// Offline PM4 stream verifier.
// Validates the exact checked subset emitted by Pm4Builder:
//   - Type-4: header parity, reserved bit26==0, reg 1..0x3ffff, count>0,
//             packet bounds. Payload values are not interpreted (Type-4 is
//             also used for caller-preprogrammed state registers).
//   - Type-7: header parity/reserved bits, bounds, opcode allowlist and exact
//             payload shape (counts, field masks, alignments, nonzero sizes,
//             zero groups, zero reserved CP_EXEC_CS[0]).
// Returns the first error encountered. Input is read-only.
// ---------------------------------------------------------------------------
struct VerifyReport {
    TargetError error = TargetError::Ok;
    uint32_t packetCount = 0;
    uint32_t type4Count = 0;
    uint32_t type7Count = 0;
    uint32_t computeDispatches = 0;
    uint32_t drawCalls = 0;
    uint32_t eventWrites = 0;
    uint32_t memWrites = 0;
    uint32_t indirectBuffers = 0;
    uint32_t drawStateGroups = 0;
};

inline VerifyReport verifyA690Stream(const uint32_t *words, size_t count) {
    VerifyReport r{};
    if (words == nullptr || count == 0U) {
        r.error = TargetError::InvalidArgument;
        return r;
    }
    size_t i = 0;
    while (i < count) {
        const uint32_t hdr = words[i];
        const uint32_t type = hdr >> 28;
        if (type == 4U) {
            if (((hdr >> 7) & 1U) != pm4OddParityBit(hdr & 0x7fU)) {
                r.error = TargetError::ParityMismatch;
                return r;
            }
            if ((hdr & (1U << 26)) != 0U) {
                r.error = TargetError::InvalidPayload;
                return r;
            }
            const uint32_t cnt = hdr & 0x7fU;
            const uint32_t reg = (hdr >> 8) & 0x3ffffU;
            if (((hdr >> 27) & 1U) != pm4OddParityBit(reg)) {
                r.error = TargetError::ParityMismatch;
                return r;
            }
            if (cnt == 0U || reg == 0U) {
                r.error = TargetError::InvalidPayload;
                return r;
            }
            if (static_cast<size_t>(cnt) + 1U > count - i) {
                r.error = TargetError::Truncated;
                return r;
            }
            ++r.type4Count;
            ++r.packetCount;
            i += static_cast<size_t>(cnt) + 1U;
        } else if (type == 7U) {
            if (((hdr >> 15) & 1U) != pm4OddParityBit(hdr & 0x3fffU)) {
                r.error = TargetError::ParityMismatch;
                return r;
            }
            const uint32_t cnt = hdr & 0x3fffU;
            const uint32_t op = (hdr >> 16) & 0x7fU;
            if (((hdr >> 23) & 1U) != pm4OddParityBit(op)) {
                r.error = TargetError::ParityMismatch;
                return r;
            }
            if ((hdr & 0x00004000U) != 0U || (hdr & 0x0f000000U) != 0U) {
                r.error = TargetError::InvalidPayload;
                return r;
            }
            if (static_cast<size_t>(cnt) + 1U > count - i) {
                r.error = TargetError::Truncated;
                return r;
            }
            const uint32_t *p = words + i + 1U;
            switch (op) {
            case kCpNop:
                // Arbitrary payload dwords are legal padding for CP_NOP.
                break;
            case kCpWaitForIdle:
            case kCpWaitForMe:
                if (cnt != 0U) {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                break;
            case kCpSetMarker:
                if (cnt != 1U || (p[0] & ~0x1fU) != 0U ||
                    !isA6xxRenderMarker(p[0] & 0x0fU)) {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                break;
            case kCpEventWrite:
                if (cnt == 1U) {
                    if ((p[0] & 0x7fffff00U) != 0U ||
                        !isA6xxBareEvent(p[0] & 0xffU)) {
                        r.error = TargetError::InvalidPayload;
                        return r;
                    }
                    ++r.eventWrites;
                } else if (cnt == 4U) {
                    const uint32_t event = p[0] & 0xffU;
                    const uint64_t addr =
                        static_cast<uint64_t>(p[1]) |
                        (static_cast<uint64_t>(p[2]) << 32);
                    if ((p[0] & 0x7fffff00U) != 0U ||
                        !isA6xxWriteEvent(event) || addr == 0ULL ||
                        (addr & 7ULL) != 0ULL) {
                        r.error = TargetError::InvalidPayload;
                        return r;
                    }
                    ++r.eventWrites;
                } else {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                break;
            case kCpMemWrite: {
                if (cnt < 3U) {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                const uint64_t addr =
                    static_cast<uint64_t>(p[0]) |
                    (static_cast<uint64_t>(p[1]) << 32);
                if (addr == 0ULL || (addr & 3ULL) != 0ULL) {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                ++r.memWrites;
                break;
            }
            case kCpIndirectBuffer: {
                if (cnt != 3U) {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                const uint64_t addr =
                    static_cast<uint64_t>(p[0]) |
                    (static_cast<uint64_t>(p[1]) << 32);
                if (addr == 0ULL || (addr & 3ULL) != 0ULL ||
                    p[2] == 0U || p[2] > kIndirectSizeMax) {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                ++r.indirectBuffers;
                break;
            }
            case kCpSetDrawState: {
                if (cnt == 0U || (cnt % 3U) != 0U) {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                const uint32_t groups = cnt / 3U;
                if (groups == 0U || groups > 100U) { // XML array length=100
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                for (uint32_t gidx = 0; gidx < groups; ++gidx) {
                    const uint32_t w0 = p[gidx * 3U];
                    const uint64_t addr =
                        static_cast<uint64_t>(p[gidx * 3U + 1U]) |
                        (static_cast<uint64_t>(p[gidx * 3U + 2U]) << 32);
                    if ((w0 & ~0x1f77ffffU) != 0U) { // bit29 is A750+ only
                        r.error = TargetError::InvalidPayload;
                        return r;
                    }
                    const uint32_t words16 = w0 & 0xffffU;
                    const bool disable = (w0 & (1U << 17)) != 0U;
                    const bool disableAll = (w0 & (1U << 18)) != 0U;
                    if (disableAll) {
                        // DIRTY(16), BINNING(20), GMEM(21), SYSMEM(22) must be clear;
                        // GROUP_ID[28:24] is intentionally not rejected by this mask.
                        if (disable || words16 != 0U || addr != 0ULL ||
                            (w0 & (0x00710000U)) != 0U) {
                            r.error = TargetError::InvalidPayload;
                            return r;
                        }
                    } else if (disable) {
                        if (words16 != 0U || addr != 0ULL ||
                            (w0 & (0x00710000U)) != 0U) {
                            r.error = TargetError::InvalidPayload;
                            return r;
                        }
                    } else if (words16 == 0U || addr == 0ULL || (addr & 3ULL) != 0ULL) {
                        r.error = TargetError::InvalidPayload;
                        return r;
                    }
                    ++r.drawStateGroups;
                }
                break;
            }
            case kCpExecCs:
                if (cnt != 4U || p[0] != 0U ||
                    p[1] == 0U || p[2] == 0U || p[3] == 0U) {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                ++r.computeDispatches;
                break;
            case kCpDrawIndxOffset:
                if (cnt != 3U ||
                    p[0] != (Pm4Builder::kPrimTrilist |
                             (Pm4Builder::kSrcSelAutoIndex << 6) |
                             (Pm4Builder::kVisCullIgnoreVisibility << 8)) ||
                    p[1] != 1U || p[2] == 0U) {
                    r.error = TargetError::InvalidPayload;
                    return r;
                }
                ++r.drawCalls;
                break;
            default:
                r.error = TargetError::InvalidOpcode;
                return r;
            }
            ++r.type7Count;
            ++r.packetCount;
            i += static_cast<size_t>(cnt) + 1U;
        } else {
            r.error = TargetError::InvalidOpcode;
            return r;
        }
    }
    return r;
}

} // namespace gaokun::a690

#endif // GAOKUN_A690_PM4_H
