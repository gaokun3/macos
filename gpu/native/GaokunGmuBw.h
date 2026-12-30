// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunGmuBw.h: Pure-header, host-testable Adreno 690 (SC8280XP) GMU
// HFI_H2F_MSG_BW_TABLE builder and runtime HFI_H2F_MSG_GX_VOTE bw_index policy.
//
// Grounded strictly in upstream Linux & SC8280XP cmd-db (board/a690-live.json):
//   - drivers/gpu/drm/msm/adreno/a6xx_hfi.c:
//       a690_build_bw_table(): ddr_cmds_num = 3, order SH0 (0x50004), MC0 (0x50000), ACV (0x500ac)
//       a6xx_generate_bw_table(): ddr_wait_bitmask sets BIT(j) for every BCM with COMMIT (0x7)
//   - drivers/gpu/drm/msm/adreno/a6xx_gmu.c:1661-1718:
//       a6xx_gmu_rpmh_bw_votes_init():
//         * Row 0 (bw == 0 / OFF / IFPC): BCM_TCS_CMD(commit=1, valid=0, x=0, y=0) = 0x40000000
//         * A6xx active rows: BCM_TCS_CMD(commit=1, valid=1, x=0, y=peak)
//         * ACV active rows:  BCM_TCS_CMD(commit=1, valid=1, x=0, y=BIT(3)) = 0x60000008
//         * peak = clamp((bw_kbps * bcm_width / buswidth) * 1000 / bcm_unit, 1, 0x3fff)
//   - drivers/interconnect/qcom/sc8280xp.c & board/a690-live.json:
//       SH0 (qns_llcc): addr=0x50004, vcd=1, width=128, buswidth=16, unit=9,000,000
//       MC0 (ebi):      addr=0x50000, vcd=0, width=32,  buswidth=4,  unit=4,200,000
//       ACV:            addr=0x500ac, vcd=15, fixed perfmode=BIT(3) (8)
//       GPU OPP peak_bw_kbps[0..8]: {0, 1804000, 6220000, 6220000, 6220000,
//                                       10944000, 10944000, 10944000, 10944000}
//       -> 4 unique strictly ascending BW rows:
//            row 0 (OFF/IFPC):   SH0=0x40000000, MC0=0x40000000, ACV=0x40000000
//            row 1 (1,804 MB/s): SH0=0x60000643 (1603), MC0=0x60000d6c (3436),  ACV=0x60000008
//            row 2 (6,220 MB/s): SH0=0x60001598 (5528), MC0=0x60002e47 (11847), ACV=0x60000008
//            row 3 (10,944 MB/s):SH0=0x60002600 (9728), MC0=0x60003fff (16383), ACV=0x60000008
//
// Zero XNU headers, pure integer (-mgeneral-regs-only), zero heap allocation.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace gaokun::gmu_bw {

constexpr uint32_t kBcmCommitBit      = 1U << 30;
constexpr uint32_t kBcmValidBit       = 1U << 29;
constexpr uint32_t kBcmVoteMask       = 0x3fffU;
constexpr uint32_t kOffRowVote        = kBcmCommitBit; // 0x40000000 (commit=1, valid=0, x=0, y=0)
constexpr uint32_t kAcvPerfModeBit    = 1U << 3;       // SC8280XP ACV enable mask BIT(3)
constexpr uint32_t kAcvActiveVote     = kBcmCommitBit | kBcmValidBit | kAcvPerfModeBit; // 0x60000008

constexpr unsigned kDdrCmdCount       = 3U;   // SH0, MC0, ACV (SC8280XP order)
constexpr uint32_t kDdrWaitMaskOff    = 0x1U; // legacy 1-row off table
constexpr uint32_t kDdrWaitMaskActive = 0x7U; // all 3 distinct VCDs have commit=1 (BIT 0|1|2)
constexpr unsigned kTableRows         = 4U;   // row 0=OFF + 3 unique OPP tiers
constexpr unsigned kMaxTableRows      = 16U;  // HFI_H2F_MSG_BW_TABLE max rows

constexpr uint32_t kSh0BusBytes       = 16U;  // qnm_gpu -> qns_llcc
constexpr uint32_t kMc0BusBytes       = 4U;   // llcc_mc -> ebi

// Exact SC8280XP cmd-db parameters (verified against board/a690-live.json).
constexpr uint32_t kSc8280xpSh0Unit   = 9000000U;
constexpr uint32_t kSc8280xpSh0Width  = 128U;
constexpr uint32_t kSc8280xpMc0Unit   = 4200000U;
constexpr uint32_t kSc8280xpMc0Width  = 32U;

constexpr uint32_t kTierKbps[kTableRows] = {0U, 1804000U, 6220000U, 10944000U};

// Linux a6xx_gmu.c:1700-1708 & GaokunPlan.cpp peak() vote formula.
constexpr uint32_t bcmPeakVote(uint32_t unit, uint32_t width, uint32_t busBytes, uint32_t kbps) {
    if (!unit || !width || !busBytes || !kbps) return 0U;
    const uint64_t scaled = (uint64_t(kbps) * uint64_t(width)) / uint64_t(busBytes);
    const uint64_t y = ((scaled ? scaled : 1ULL) * 1000ULL) / uint64_t(unit);
    return y > kBcmVoteMask ? kBcmVoteMask : (y ? uint32_t(y) : 1U);
}

// A6xx GMU votes vote_x=0, vote_y=peak with commit=1, valid=1 (a6xx_gmu.c:1714).
constexpr uint32_t encodeA6xxDdrVote(uint32_t peakVote) {
    if (!peakVote) return kOffRowVote;
    const uint32_t clamped = peakVote > kBcmVoteMask ? kBcmVoteMask : peakVote;
    return kBcmCommitBit | kBcmValidBit | clamped;
}

// Compile-time proofs for SC8280XP A690 tiers (matching board/a690-live.json).
static_assert(bcmPeakVote(kSc8280xpSh0Unit, kSc8280xpSh0Width, kSh0BusBytes, 1804000U) == 1603U);
static_assert(bcmPeakVote(kSc8280xpMc0Unit, kSc8280xpMc0Width, kMc0BusBytes, 1804000U) == 3436U);
static_assert(bcmPeakVote(kSc8280xpSh0Unit, kSc8280xpSh0Width, kSh0BusBytes, 6220000U) == 5528U);
static_assert(bcmPeakVote(kSc8280xpMc0Unit, kSc8280xpMc0Width, kMc0BusBytes, 6220000U) == 11847U);
static_assert(bcmPeakVote(kSc8280xpSh0Unit, kSc8280xpSh0Width, kSh0BusBytes, 10944000U) == 9728U);
static_assert(bcmPeakVote(kSc8280xpMc0Unit, kSc8280xpMc0Width, kMc0BusBytes, 10944000U) == 0x3fffU);
static_assert(encodeA6xxDdrVote(0U) == 0x40000000U);
static_assert(encodeA6xxDdrVote(1603U) == 0x60000643U);
static_assert(encodeA6xxDdrVote(3436U) == 0x60000d6cU);
static_assert(encodeA6xxDdrVote(5528U) == 0x60001598U);
static_assert(encodeA6xxDdrVote(11847U) == 0x60002e47U);
static_assert(encodeA6xxDdrVote(9728U) == 0x60002600U);
static_assert(encodeA6xxDdrVote(0x3fffU) == 0x60003fffU);
static_assert(kAcvActiveVote == 0x60000008U);

// Decode little-endian cmd-db BCM aux payload (unit @ [0..3], width @ [4..5], vcd @ [6]).
struct BcmAux {
    uint32_t unit = 0U;
    uint16_t width = 0U;
    uint8_t vcd = 0U;
};

inline bool decodeBcmAux(const uint8_t aux[8], BcmAux &out) {
    out = BcmAux{};
    if (!aux) return false;
    out.unit = uint32_t(aux[0]) | (uint32_t(aux[1]) << 8) |
               (uint32_t(aux[2]) << 16) | (uint32_t(aux[3]) << 24);
    out.width = uint16_t(uint16_t(aux[4]) | (uint16_t(aux[5]) << 8));
    out.vcd = aux[6];
    return out.unit != 0U && out.width != 0U;
}

// Populate AdrenoHfiStartupConfig DDR bandwidth table (SH0, MC0, ACV order).
// When enabled==false (gk-gmu-bw=0 kill-switch), produces the exact 1-row off table.
// When enabled==true (default), builds row 0 (OFF) + deduplicated strictly ascending
// active tiers from gpuPeak[1..8] with ddr_wait_mask = 0x7.
template <typename HfiConfig>
inline bool buildTable(HfiConfig &t,
                       uint32_t sh0Addr, const uint8_t (&auxSh0)[8],
                       uint32_t mc0Addr, const uint8_t (&auxMc0)[8],
                       uint32_t acvAddr,
                       const uint32_t (&gpuPeak)[9],
                       bool enabled) {
    if (!sh0Addr || !mc0Addr || !acvAddr ||
        sh0Addr == mc0Addr || sh0Addr == acvAddr || mc0Addr == acvAddr ||
        ((sh0Addr | mc0Addr | acvAddr) & 3U) != 0U) {
        return false;
    }

    BcmAux sh0{}, mc0{};
    if (!decodeBcmAux(auxSh0, sh0) || !decodeBcmAux(auxMc0, mc0)) return false;
    // SC8280XP: SH0 (vcd=1) and MC0 (vcd=0) are distinct VCDs -> every BCM commits.
    if (sh0.vcd == mc0.vcd) return false;

    for (unsigned r = 0U; r < kMaxTableRows; ++r) {
        for (unsigned c = 0U; c < 8U; ++c) t.ddr_data[r][c] = 0U;
    }
    for (unsigned c = 0U; c < 8U; ++c) t.ddr_addresses[c] = 0U;

    t.ddr_count = kDdrCmdCount;
    t.ddr_addresses[0] = sh0Addr;
    t.ddr_addresses[1] = mc0Addr;
    t.ddr_addresses[2] = acvAddr;
    t.ddr_data[0][0] = kOffRowVote;
    t.ddr_data[0][1] = kOffRowVote;
    t.ddr_data[0][2] = kOffRowVote;

    if (!enabled) {
        t.bandwidth_count = 1U;
        t.ddr_wait_mask = kDdrWaitMaskOff;
        return true;
    }

    if (gpuPeak[0] != 0U) return false;
    unsigned rows = 1U;
    uint32_t prevKbps = 0U;
    uint32_t prevSh0 = 0U;
    uint32_t prevMc0 = 0U;
    for (unsigned i = 1U; i < 9U; ++i) {
        const uint32_t kbps = gpuPeak[i];
        if (!kbps || kbps < prevKbps) return false;
        if (kbps == prevKbps) continue;
        if (rows >= kMaxTableRows) return false;
        const uint32_t vSh0 = bcmPeakVote(sh0.unit, sh0.width, kSh0BusBytes, kbps);
        const uint32_t vMc0 = bcmPeakVote(mc0.unit, mc0.width, kMc0BusBytes, kbps);
        if (!vSh0 || !vMc0) return false;
        if (vSh0 < prevSh0 || vMc0 < prevMc0) return false;
        t.ddr_data[rows][0] = encodeA6xxDdrVote(vSh0);
        t.ddr_data[rows][1] = encodeA6xxDdrVote(vMc0);
        t.ddr_data[rows][2] = kAcvActiveVote;
        prevKbps = kbps;
        prevSh0 = vSh0;
        prevMc0 = vMc0;
        ++rows;
    }
    if (rows != kTableRows) return false;
    t.bandwidth_count = rows;
    t.ddr_wait_mask = kDdrWaitMaskActive;
    return true;
}

// Validate that an AdrenoHfiStartupConfig bandwidth table matches either the 1-row
// kill-switch table or our exact 4-row SC8280XP active table.
template <typename HfiConfig>
inline bool tableValid(const HfiConfig &t, uint32_t sh0Addr, uint32_t mc0Addr, uint32_t acvAddr) {
    if (t.ddr_count != kDdrCmdCount) return false;
    if (t.ddr_addresses[0] != sh0Addr || t.ddr_addresses[1] != mc0Addr || t.ddr_addresses[2] != acvAddr)
        return false;
    if (t.ddr_data[0][0] != kOffRowVote || t.ddr_data[0][1] != kOffRowVote || t.ddr_data[0][2] != kOffRowVote)
        return false;
    if (t.bandwidth_count == 1U) {
        return t.ddr_wait_mask == kDdrWaitMaskOff;
    }
    if (t.bandwidth_count != kTableRows || t.ddr_wait_mask != kDdrWaitMaskActive) return false;
    uint32_t prevSh0 = 0U, prevMc0 = 0U;
    for (unsigned r = 1U; r < kTableRows; ++r) {
        const uint32_t wSh0 = t.ddr_data[r][0];
        const uint32_t wMc0 = t.ddr_data[r][1];
        const uint32_t wAcv = t.ddr_data[r][2];
        if ((wSh0 & ~kBcmVoteMask) != (kBcmCommitBit | kBcmValidBit)) return false;
        if ((wMc0 & ~kBcmVoteMask) != (kBcmCommitBit | kBcmValidBit)) return false;
        if (wAcv != kAcvActiveVote) return false;
        const uint32_t vSh0 = wSh0 & kBcmVoteMask;
        const uint32_t vMc0 = wMc0 & kBcmVoteMask;
        if (!vSh0 || !vMc0 || vSh0 < prevSh0 || vMc0 < prevMc0) return false;
        prevSh0 = vSh0;
        prevMc0 = vMc0;
    }
    return true;
}

// Map SC8280XP GPU OPP level (0..8) -> HFI_H2F_MSG_GX_VOTE bw_index (0..bwCount-1).
// Returns 0 whenever bwCount <= 1 (gk-gmu-bw=0 kill-switch), level == 0, or idleDrop == true.
constexpr unsigned bwIndexForLevel(unsigned level, unsigned bwCount, bool idleDrop = false) {
    if (bwCount <= 1U || level == 0U || idleDrop) return 0U;
    unsigned idx = 1U;
    if (level >= 5U) idx = 3U;      // L5..L8 (606..690 MHz): 10,944 MB/s
    else if (level >= 2U) idx = 2U; // L2..L4 (410..547 MHz):  6,220 MB/s
    else idx = 1U;                  // L1     (270 MHz):       1,804 MB/s
    return idx < bwCount ? idx : (bwCount - 1U);
}

static_assert(bwIndexForLevel(1U, 1U, false) == 0U);
static_assert(bwIndexForLevel(6U, 1U, false) == 0U);
static_assert(bwIndexForLevel(0U, 4U, false) == 0U);
static_assert(bwIndexForLevel(1U, 4U, true) == 0U);
static_assert(bwIndexForLevel(1U, 4U, false) == 1U);
static_assert(bwIndexForLevel(2U, 4U, false) == 2U);
static_assert(bwIndexForLevel(3U, 4U, false) == 2U);
static_assert(bwIndexForLevel(4U, 4U, false) == 2U);
static_assert(bwIndexForLevel(5U, 4U, false) == 3U);
static_assert(bwIndexForLevel(6U, 4U, false) == 3U);
static_assert(bwIndexForLevel(8U, 4U, false) == 3U);

// Decide whether runtime DCVS should drop GMU DRV0 DDR/LLCC/ACV vote to row 0 (OFF).
// - Display ON: drops strictly once GPU settles in Quiet idle (floor, 0% busy, no demand).
//   Policy clears settledLow on Quiet so WakeSubmit stays armed for 0 ms restore on next frame.
// - Display OFF (panelOff): drops immediately once GPU is at floor with no demand and no
//   measured busy activity (without waiting for the 3s Quiet hold), while preserving active
//   bandwidth if a background compute workload raises demand, busyPct > 0, or level > floorLevel.
constexpr bool shouldDropBwToZero(unsigned level, unsigned floorLevel,
                                  unsigned reason, unsigned quietReason,
                                  bool demand, bool valid, unsigned busyPct,
                                  bool panelOff, bool recheck) {
    if (recheck || demand || level != floorLevel) return false;
    if (panelOff) return !valid || busyPct == 0U;
    return reason == quietReason && valid && busyPct == 0U;
}

static_assert(shouldDropBwToZero(1U, 1U, 4U, 4U, false, true, 0U, false, false));
static_assert(!shouldDropBwToZero(1U, 1U, 3U, 4U, false, true, 0U, false, false));
static_assert(!shouldDropBwToZero(1U, 1U, 4U, 4U, true, true, 0U, false, false));
static_assert(!shouldDropBwToZero(1U, 1U, 4U, 4U, false, true, 5U, false, false));
static_assert(!shouldDropBwToZero(1U, 1U, 4U, 4U, false, false, 0U, false, false));
static_assert(!shouldDropBwToZero(2U, 1U, 4U, 4U, false, true, 0U, false, false));
static_assert(!shouldDropBwToZero(1U, 1U, 4U, 4U, false, true, 0U, false, true));
static_assert(shouldDropBwToZero(1U, 1U, 3U, 4U, false, true, 0U, true, false));
static_assert(shouldDropBwToZero(1U, 1U, 3U, 4U, false, false, 0U, true, false));
static_assert(!shouldDropBwToZero(1U, 1U, 3U, 4U, false, true, 25U, true, false));
static_assert(!shouldDropBwToZero(1U, 1U, 3U, 4U, true, true, 0U, true, false));
static_assert(!shouldDropBwToZero(3U, 1U, 3U, 4U, false, true, 0U, true, false));

constexpr unsigned clampBwIndex(unsigned bwIndex, unsigned bwCount) {
    if (bwCount <= 1U) return 0U;
    return bwIndex < bwCount ? bwIndex : (bwCount - 1U);
}

} // namespace gaokun::gmu_bw
