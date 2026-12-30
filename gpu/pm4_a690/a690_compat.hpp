// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adreno 690 (A6XX_GEN4, 0x06090000) PM4 compatibility layer for NativeMetal pm4-a690.
// Sources of truth:
//   - Pinned Mesa 85fda3b36405: src/freedreno/registers/adreno/{a6xx,adreno_pm4}.xml
//   - Linux SC8280XP: drivers/gpu/drm/msm/adreno/a6xx_catalog.c (a690_protect_regs)
//   - Hardware-verified A690 SYSMEM calibration: gpu/nativemetal/GaokunA690GraphicsPm4.h
#ifndef GAOKUN_PM4_A690_COMPAT_HPP
#define GAOKUN_PM4_A690_COMPAT_HPP

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace nm::pm4::a690 {

inline constexpr uint32_t kChipIdA690 = 0x06090000u;
// Calibrated for SC8280XP A690 4 MiB GMEM (Mesa 85fda3b36405 freedreno_devices.py FD690 + fd6_gmem_cache.h):
//   num_ccu = 8, sysmem depth/color CCU = 8 * 64 KiB = 512 KiB (0x80000),
//   gmem color CCU fraction = QUARTER (2) -> 128 KiB (0x20000) at 4 MiB - 128 KiB = 0x3E0000.
//   RB_CCU_CNTL (0x8e07, A6XX):
//     SYSMEM: depth_off=0 (FULL), color_off=0x080000 (FULL), fast_clear_dis=0 -> 0x40000000 (verified #41131)
//     GMEM:   depth_off=0 (FULL), color_off=0x3E0000 (color_off_hi=1 bit9, color_off_lo=0x1E0<<23=0xF0000000),
//             color_cache_size=QUARTER(2)<<21=0x00400000, fast_clear_dis=0 -> 0xF0400200.
inline constexpr uint32_t kSysmemCcuCntl         = 0x40000000u;
inline constexpr uint32_t kGmemCcuCntl           = 0xF0400200u;
inline constexpr uint32_t kA690GmemBytes         = 0x00400000u; // 4 MiB on-chip GMEM
inline constexpr uint32_t kA690GmemColorCcuOff   = 0x003E0000u; // 3,968 KiB (top 128 KiB reserved for color CCU)
inline constexpr uint32_t kA690GmemUsableBytes   = 0x003E0000u; // strictly below color CCU carveout
inline constexpr uint64_t kA690GmemBase          = 0ULL;        // Linux adreno_gpu.c:387 (ADRENO_6XX_GEN4)
inline constexpr uint32_t kA690TileAlignW        = 64u;
inline constexpr uint32_t kA690TileAlignH        = 32u;
inline constexpr uint32_t kA690TileMaxW          = 1024u;
inline constexpr uint32_t kA690TileMaxH          = 1024u;
// Fallback non-zero 4 KiB-aligned scratch VA used only in host offline tests when no runtime
// event scratch VA has been configured via nm_pm4_a690_set_event_scratch_va().
inline constexpr uint64_t kDefaultOfflineEventScratchVa = 0x00000000FFFFF000ULL;

inline std::atomic<uint64_t> g_event_scratch_va{0ULL};

struct RegRange {
    uint32_t lo;
    uint32_t hi;
};

// Exact transcription of Linux a6xx_catalog.c:633-669 `a690_protect_regs[]`.
// Both A6XX_PROTECT_RDONLY and A6XX_PROTECT_NORDWR block CP register writes from IB1/IB2;
// A6XX_PROTECT_*(base, len) protects inclusive range [base, base + len].
// Entry 34 (0x11c00, 0x0) is the hardware infinite upper-bound range (reg >= 0x11c00).
inline constexpr RegRange kA690ProtectedRanges[] = {
    {0x00000u, 0x004ffu},
    {0x00501u, 0x00502u},
    {0x0050bu, 0x007ffu},
    {0x0050eu, 0x0050eu},
    {0x00510u, 0x00510u},
    {0x00534u, 0x00534u},
    {0x00800u, 0x00882u},
    {0x008a0u, 0x008a8u},
    {0x008abu, 0x008cfu},
    {0x008deu, 0x0098cu},
    {0x00900u, 0x0094du},
    {0x0098du, 0x00bffu},
    {0x00e00u, 0x00e01u},
    {0x00e03u, 0x00e0fu},
    {0x03c00u, 0x03cc3u},
    {0x03cc4u, 0x05cc3u},
    {0x08630u, 0x087ffu},
    {0x08e00u, 0x08e00u},
    {0x08e08u, 0x08e0fu},
    {0x08e50u, 0x08e6fu},
    {0x08e80u, 0x090ffu},
    {0x09624u, 0x097ffu},
    {0x09e60u, 0x09e71u},
    {0x09e78u, 0x09fffu},
    {0x0a630u, 0x0a7ffu},
    {0x0ae02u, 0x0ae02u},
    {0x0ae50u, 0x0af7fu},
    {0x0b604u, 0x0b604u},
    {0x0b608u, 0x0b60eu},
    {0x0be02u, 0x0be03u},
    {0x0be20u, 0x0bf7fu},
    {0x0d000u, 0x0d5ffu},
    {0x0f000u, 0x0fbffu},
    {0x0fc00u, 0x11bffu},
};

inline constexpr uint32_t kProtectedTail = 0x11c00u;
static_assert((kProtectedTail & 63u) == 0);
inline constexpr bool is_protected_reg(uint32_t reg) {
    if (reg >= kProtectedTail) return true;
    for (const auto &r : kA690ProtectedRanges) {
        if (reg >= r.lo && reg <= r.hi) return true;
    }
    return false;
}

// Exact A7XX-only register offsets (230 offsets in 96 sorted inclusive ranges) extracted from
// pinned Mesa 85fda3b36405 `src/freedreno/registers/adreno/a6xx.xml` (present in A7XX, absent in A6XX).
inline constexpr RegRange kA7xxOnlyRanges[] = {
    {0x003au, 0x003au}, {0x00adu, 0x00adu}, {0x011eu, 0x011fu}, {0x012fu, 0x012fu},
    {0x0195u, 0x0195u}, {0x0260u, 0x0260u}, {0x0284u, 0x0288u}, {0x02c0u, 0x02c1u},
    {0x0535u, 0x0535u}, {0x0803u, 0x0803u}, {0x08abu, 0x08abu}, {0x0a61u, 0x0a61u},
    {0x0a64u, 0x0a64u}, {0x0a66u, 0x0a66u}, {0x0a6du, 0x0a6eu}, {0x0a70u, 0x0a72u},
    {0x0a74u, 0x0a74u}, {0x0a81u, 0x0a88u}, {0x0a8fu, 0x0a91u}, {0x0a96u, 0x0a9bu},
    {0x0ad0u, 0x0ad0u}, {0x0adau, 0x0adau}, {0x0b0au, 0x0b0cu}, {0x0b27u, 0x0b2au},
    {0x0b31u, 0x0b31u}, {0x0b34u, 0x0b36u}, {0x0b40u, 0x0b40u}, {0x0b70u, 0x0b73u},
    {0x0b78u, 0x0b78u}, {0x0ba8u, 0x0ba9u}, {0x0bacu, 0x0badu}, {0x0bb0u, 0x0bb1u},
    {0x0bb4u, 0x0bb5u}, {0x0bb8u, 0x0bb9u}, {0x0bbcu, 0x0bbdu}, {0x0ce2u, 0x0ce7u},
    {0x0d08u, 0x0d08u}, {0x0e10u, 0x0e11u}, {0x8007u, 0x800cu}, {0x80a7u, 0x80a7u},
    {0x80f4u, 0x80f6u}, {0x80f8u, 0x80fau}, {0x810bu, 0x810bu}, {0x8111u, 0x8111u},
    {0x8113u, 0x8113u}, {0x8116u, 0x8116u}, {0x8602u, 0x8602u}, {0x8812u, 0x8812u},
    {0x8899u, 0x8899u}, {0x88e4u, 0x88e5u}, {0x88f5u, 0x88f5u}, {0x8c34u, 0x8c34u},
    {0x8e06u, 0x8e06u}, {0x8e09u, 0x8e09u}, {0x8e79u, 0x8e79u}, {0x9109u, 0x910cu},
    {0x9308u, 0x930au}, {0x9317u, 0x9317u}, {0x960au, 0x960au}, {0x9807u, 0x9807u},
    {0x9809u, 0x9809u}, {0x9810u, 0x9811u}, {0x9884u, 0x9886u}, {0x9b09u, 0x9b09u},
    {0x9e24u, 0x9e24u}, {0xa600u, 0xa600u}, {0xa827u, 0xa827u}, {0xa82du, 0xa82du},
    {0xa82fu, 0xa82fu}, {0xa83fu, 0xa83fu}, {0xa867u, 0xa868u}, {0xa898u, 0xa899u},
    {0xa9aau, 0xa9aau}, {0xa9acu, 0xa9aeu}, {0xa9bfu, 0xa9bfu}, {0xa9c5u, 0xa9cbu},
    {0xa9cdu, 0xa9cdu}, {0xa9d4u, 0xa9dfu}, {0xa9f4u, 0xa9f9u}, {0xaa01u, 0xaa03u},
    {0xab01u, 0xab03u}, {0xab0au, 0xab0fu}, {0xab1cu, 0xab1fu}, {0xab21u, 0xab22u},
    {0xae06u, 0xae06u}, {0xae08u, 0xae0au}, {0xae30u, 0xae32u}, {0xae35u, 0xae35u},
    {0xae3au, 0xae3fu}, {0xae6au, 0xae6du}, {0xae71u, 0xae71u}, {0xae73u, 0xae74u},
    {0xb2c0u, 0xb2d2u}, {0xb310u, 0xb310u}, {0xc000u, 0xc000u}, {0xfc00u, 0xfc01u},
};

inline constexpr bool is_a7xx_only_reg(uint32_t reg) {
    size_t lo = 0;
    size_t hi = sizeof(kA7xxOnlyRanges) / sizeof(kA7xxOnlyRanges[0]);
    while (lo < hi) {
        const size_t mid = lo + (hi - lo) / 2u;
        if (reg < kA7xxOnlyRanges[mid].lo) {
            hi = mid;
        } else if (reg > kA7xxOnlyRanges[mid].hi) {
            lo = mid + 1u;
        } else {
            return true;
        }
    }
    return false;
}

// Compile the union of the existing Linux and Mesa ranges once. A batch
// checks the same offsets on every draw. Keep the predicates above as
// independently testable references for both source tables.
struct RegMask {
    uint64_t bits[kProtectedTail / 64]{};
    template<size_t N>
    constexpr void mark(const RegRange (&ranges)[N]) {
        for (const auto &r : ranges)
            for (uint32_t i = r.lo; i <= r.hi && i < kProtectedTail; ++i)
                bits[i >> 6] |= uint64_t{1} << (i & 63u);
    }
    constexpr RegMask() {
        mark(kA690ProtectedRanges);
        mark(kA7xxOnlyRanges);
    }
};
inline constexpr RegMask kDropMask{};
inline constexpr bool should_drop_reg(uint32_t reg) {
    return reg >= kProtectedTail || ((kDropMask.bits[reg >> 6] >> (reg & 63u)) & 1u);
}

// Special register IDs requiring behavioral translation on A690:
inline constexpr uint32_t kRegA7xxRbCcuCacheCntl = 0x88e5u;
inline constexpr uint32_t kRegA6xxRbCcuCntl      = 0x8e07u;
inline constexpr uint32_t kRegA6xxRbRenderCntl   = 0x8801u;

// Decode A7XX RB_CCU_CACHE_CNTL (0x88e5) COLOR_CACHE_SIZE [22:21]: 0=FULL (SYSMEM), non-zero=GMEM.
inline constexpr bool ccu_cache_cntl_is_gmem(uint32_t a7xx_cache_cntl_val) {
    return ((a7xx_cache_cntl_val >> 21u) & 0x3u) != 0u;
}

// A6XX RB_RENDER_CNTL (0x8801, a6xx.xml:2238-2251, tu_cmd_buffer.cc:1028-1047):
// Inject CCUSINGLECACHELINESIZE(2) [5:3] and FLAG_MRTS [23:16] for active UBWC4 color attachments.
// FLAG_DEPTH [14] stays 0 on A690 (broken_ds_ubwc_quirk = True).
inline constexpr uint32_t patch_rb_render_cntl(uint32_t raw_val, uint8_t flag_mrts) {
    const uint32_t cleared = raw_val & ~(0x7u << 3u) & ~(1u << 14u) & ~(0xFFu << 16u);
    return cleared | (2u << 3u) | (static_cast<uint32_t>(flag_mrts) << 16u);
}

// A6XX bindless base arrays (5 slots max, stride 2) + HLSQ mirrors:
inline constexpr uint32_t kRegSpCsBindlessBase0   = 0xa9e8u;
inline constexpr uint32_t kRegHlsqCsBindlessBase0 = 0xb9c0u;
inline constexpr uint32_t kRegSpGfxBindlessBase0  = 0xab10u;
inline constexpr uint32_t kRegHlsqGfxBindlessBase0 = 0xbb20u;
inline constexpr uint32_t kMaxBindlessSlots       = 5u;

// Returns the HLSQ mirror register for an A6XX SP_*_BINDLESS_BASE register (slots 0..4), or 0.
inline constexpr uint32_t bindless_hlsq_mirror(uint32_t reg) {
    if (reg >= kRegSpCsBindlessBase0 && reg < kRegSpCsBindlessBase0 + kMaxBindlessSlots * 2u) {
        return kRegHlsqCsBindlessBase0 + (reg - kRegSpCsBindlessBase0);
    }
    if (reg >= kRegSpGfxBindlessBase0 && reg < kRegSpGfxBindlessBase0 + kMaxBindlessSlots * 2u) {
        return kRegHlsqGfxBindlessBase0 + (reg - kRegSpGfxBindlessBase0);
    }
    return 0u;
}

// Pinned Mesa freedreno_devices.py FD690 unprotected static restore registers
// (matches hardware-verified GaokunA690GraphicsPm4.h kRestoreRegs).
struct RegVal {
    uint32_t reg;
    uint32_t val;
};

inline constexpr RegVal kA690RestoreRegs[] = {
    {0xaaf2u, 0x00c00000u}, // SP_UNKNOWN_AAF2
    {0x9804u, 0x0000001fu}, // PC_UNKNOWN_9804
    {0x9805u, 0x00000007u}, // PC_UNKNOWN_9805
    {0xa0f8u, 0x00000007u}, // VFD_UNKNOWN_A0F8
    {0xb600u, 0x04c00000u}, // TPL1_DBG_ECO_CNTL (unprotected on A690)
    {0x8600u, 0x00000000u}, // GRAS_DBG_ECO_CNTL (unprotected on A690)
    {0xae03u, 0x00001400u}, // SP_CHICKEN_BITS (unprotected on A690)
    {0xae00u, 0x01200000u}, // SP_DBG_ECO_CNTL (unprotected on A690)
    {0xbe04u, 0x00000000u}, // HLSQ_DBG_ECO_CNTL (unprotected on A690)
    {0x9600u, 0x02000400u}, // VPC_DBG_ECO_CNTL (unprotected on A690)
    {0x0e12u, 0x00000001u}, // UCHE_MODE_CNTL / FD690 magic (outside 0x0e03..0x0e0f protect!)
};

// A7XX-only Type-7 opcodes that must be dropped on A690.
inline constexpr bool should_drop_pkt7(uint32_t opcode) {
    switch (opcode) {
        case 0x17u: // CP_THREAD_CONTROL (A7XX+)
        case 0x76u: // CP_BV_BR_COUNT_OPS (A7XX+)
        case 0x3au: // CP_CCHE_INVALIDATE (A7XX+)
        case 0x55u: // CP_SET_AMBLE (A7XX+)
        case 0x74u: // CP_MODIFY_TIMESTAMP (A7XX+)
        case 0x14u: // CP_WAIT_TIMESTAMP (A7XX+)
            return true;
        default:
            return false;
    }
}

struct TranslatedEvent {
    bool emit = false;
    bool unsupported = false;
    uint32_t count = 0u;
    uint32_t words[4] = {0u, 0u, 0u, 0u};
};

// Translate an A7XX CP_EVENT_WRITE7 (opcode 0x46) payload into a valid A6XX CP_EVENT_WRITE (0x46)
// payload per pinned Mesa adreno_pm4.xml `vgt_event_type`.
inline TranslatedEvent translate_event_write7(const uint32_t *payload, uint32_t count,
                                              uint64_t scratch_va) {
    TranslatedEvent out{};
    if (!payload || count == 0u) return out;

    const uint32_t w0 = payload[0];
    const uint32_t ev = w0 & 0xFFu;
    const bool irq = (w0 & (1u << 31)) != 0u;
    const bool write_en = (w0 & (1u << 27)) != 0u;
    // A7xx EV_WRITE_USER_64B (1) and EV_WRITE_ALWAYSON (3) have no
    // equivalent 64-bit write here. Timestamp commands use CP_REG_TO_MEM.
    if (write_en && (w0 & ((7u << 20) | (1u << 24)))) {
        out.unsupported = true;
        return out;
    }
    const uint32_t irq_bit = irq ? (1u << 31) : 0u;

    const uint64_t dst_va = (write_en && count >= 3u)
        ? (static_cast<uint64_t>(payload[1]) | (static_cast<uint64_t>(payload[2]) << 32))
        : scratch_va;
    const uint32_t dst_val = (write_en && count >= 4u) ? payload[3] : 0u;

    auto emit1 = [&](uint32_t a6_ev) {
        out.emit = true;
        out.count = 1u;
        out.words[0] = (a6_ev & 0xFFu) | irq_bit;
    };
    auto emit3 = [&](uint32_t a6_ev, uint64_t va) {
        out.emit = true;
        out.count = 3u;
        out.words[0] = (a6_ev & 0xFFu) | irq_bit;
        out.words[1] = static_cast<uint32_t>(va & 0xFFFFFFFFu);
        out.words[2] = static_cast<uint32_t>((va >> 32) & 0xFFFFFFFFu);
    };
    auto emit4 = [&](uint32_t a6_ev, uint64_t va, uint32_t val, uint32_t extra_bits) {
        out.emit = true;
        out.count = 4u;
        out.words[0] = (a6_ev & 0xFFu) | irq_bit | extra_bits;
        out.words[1] = static_cast<uint32_t>(va & 0xFFFFFFFFu);
        out.words[2] = static_cast<uint32_t>((va >> 32) & 0xFFFFFFFFu);
        out.words[3] = val;
    };

    switch (ev) {
        // A7XX-only events with no A6XX equivalent: drop cleanly.
        case 0x01u: // DUMMY_EVENT
        case 0x1fu: // CCU_END_RESOLVE_GROUP
        case 0x24u: // LRZ_FLIP_BUFFER
        case 0x29u: // LRZ_Q_CACHE_INVALIDATE
        case 0x30u: // CACHE_RESET
        case 0x35u: // SUBPASS_FENCE
            return out;

        // A7XX CCU clean/flush -> A6XX 4-dword PC_CCU_FLUSH_*_TS (requires valid scratch VA).
        case 0x21u: // CCU_CLEAN_COLOR (A7XX)
        case 0x1du: // CCU_FLUSH_COLOR (A7XX) / PC_CCU_FLUSH_COLOR_TS (A6XX)
            emit4(0x1du, dst_va, dst_val, 0u);
            return out;
        case 0x20u: // CCU_CLEAN_DEPTH (A7XX)
        case 0x1cu: // CCU_FLUSH_DEPTH (A7XX) / PC_CCU_FLUSH_DEPTH_TS (A6XX)
            emit4(0x1cu, dst_va, dst_val, 0u);
            return out;
        case 0x1au: // CCU_RESOLVE_CLEAN (A7XX) -> PC_CCU_RESOLVE_TS (A6XX)
            emit4(0x1au, dst_va, dst_val, 0u);
            return out;

        // A7XX UCHE cache clean/flush -> A6XX 4-dword CACHE_FLUSH_TS (0x04).
        case 0x31u: // CACHE_CLEAN (A7XX!) -> NOT A6XX 0x31 (which is CACHE_INVALIDATE)!
        case 0x32u: // CACHE_FLUSH7 (A7XX)
            emit4(0x04u, dst_va, dst_val, 0u);
            return out;

        // A7XX UCHE invalidate -> A6XX 1-dword CACHE_INVALIDATE (0x31).
        case 0x33u: // CACHE_INVALIDATE7 (A7XX)
            emit1(0x31u);
            return out;

        // CCU invalidates (same ID on A6XX & A7XX, strip A7XX-only upper control bits).
        case 0x18u: // PC_CCU_INVALIDATE_DEPTH
        case 0x19u: // PC_CCU_INVALIDATE_COLOR
            emit1(ev);
            return out;

        // LRZ events: A7XX LRZ_CACHE_FLUSH (0x26) / LRZ_CACHE_INVALIDATE (0x28) -> A6XX LRZ_FLUSH_INVALIDATE (0x26).
        case 0x26u:
        case 0x28u:
            emit1(0x26u);
            return out;
        case 0x25u: // LRZ_CLEAR
        case 0x1eu: // CCU_RESOLVE
        case 0x3fu: // DEBUG_LABEL
        case 0x05u: // CONTEXT_DONE
        case 0x2bu: // CONTEXT_DONE_2D
        case 0x0bu: // START_PRIMITIVE_CTRS
        case 0x0cu: // STOP_PRIMITIVE_CTRS
        case 0x0du: // START_FRAGMENT_CTRS
        case 0x0eu: // STOP_FRAGMENT_CTRS
        case 0x0fu: // START_COMPUTE_CTRS
        case 0x10u: // STOP_COMPUTE_CTRS
        case 0x2cu: // VSC_BINNING_START
        case 0x2du: // VSC_BINNING_END
            emit1(ev);
            return out;

        // Native 4-dword TS / fence / GPU timestamp writes.
        case 0x04u: // CACHE_FLUSH_TS
        case 0x16u: // RB_DONE_TS
            emit4(ev, dst_va, dst_val, 0u);
            return out;

        case 0x15u: // Gen6 ZPASS_DONE samples into RB_SAMPLE_COUNTER_BASE.
            emit1(ev);
            return out;
        // Native 3-dword address-bearing events.
        case 0x09u: // WRITE_PRIMITIVE_COUNTS
            if (count >= 3u) {
                const uint64_t va = static_cast<uint64_t>(payload[1]) |
                                    (static_cast<uint64_t>(payload[2]) << 32);
                emit3(ev, va);
            } else {
                emit3(ev, scratch_va);
            }
            return out;

        default:
            // Preserve any other A6XX-valid single-word event cleanly without A7XX upper bits.
            emit1(ev);
            return out;
    }
}

} // namespace nm::pm4::a690

#ifdef __cplusplus
extern "C" {
#endif
// Optional A690 runtime hook to bind a real 4 KiB-aligned mapped GPU scratch VA for
// PC_CCU_FLUSH_COLOR_TS / PC_CCU_FLUSH_DEPTH_TS / CACHE_FLUSH_TS dummy writes.
void nm_pm4_a690_set_event_scratch_va(uint64_t scratch_va);
uint64_t nm_pm4_a690_get_event_scratch_va(void);
#ifdef __cplusplus
}
#endif

#endif // GAOKUN_PM4_A690_COMPAT_HPP
