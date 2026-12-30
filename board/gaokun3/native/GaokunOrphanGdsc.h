// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++17 safe post-boot orphan GCC GDSC check/collapse policy for SC8280XP (gaokun3).
// Register offsets verified against gaokun3-linux drivers/clk/qcom/gcc-sc8280xp.c:
//   - ufs_card_gdsc:  0x75004 (axi cbcr 0x75010) — unpopulated on gaokun3 (NVMe only)
//   - ufs_phy_gdsc:   0x77004 (axi cbcr 0x77010) — unpopulated on gaokun3 (NVMe only)
//   - emac_0_gdsc:    0xaa004 (axi cbcr 0xaa010) — unpopulated on gaokun3 (no RGMII)
//   - emac_1_gdsc:    0xba004 (axi cbcr 0xba010) — unpopulated on gaokun3 (no RGMII)
//
// HARD SAFETY INVARIANT (SC8280XP GCC display/USB GDSC protection):
//   NEVER map or touch hlos1_vote_mmnoc_mmu_tbu_hf0 (0x7d050), hf1 (0x7d058),
//   sf0 (0x7d054), sf1 (0x7d06c), or usb30_mp_gdsc (0xab004).
//   ONLY collapse a whitelisted orphan GDSC when its branch clock is confirmed
//   unvoted & halted (!(cbcr & BIT(0)) && (cbcr & BIT(31))), HW_CONTROL == 0,
//   and PWR_ON == 1.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun::gdsc {

inline constexpr uint32_t kGccBasePa = 0x00100000u;
inline constexpr uint32_t kGccPageSize = 0x1000u;

inline constexpr uint32_t kGdscSwCollapseBit = 1u << 0;
inline constexpr uint32_t kGdscHwControlBit = 1u << 1;
inline constexpr uint32_t kGdscPwrOnBit = 1u << 31;

inline constexpr uint32_t kCbcrEnableBit = 1u << 0;
inline constexpr uint32_t kCbcrClkOffBit = 1u << 31;

inline constexpr unsigned kCollapsePollLimit = 100u; // 100 x 5 us = 500 us max
inline constexpr unsigned kCollapsePollStepUs = 5u;

struct OrphanCandidate {
    const char *name;
    uint32_t pagePa;     // 4 KiB isolated page within GCC (never maps 0x0017d000 TBU page!)
    uint32_t gdscrOff;   // offset within pagePa
    uint32_t cbcrOff;    // AXI branch CBCR offset within pagePa
};

inline constexpr unsigned kCandidateCount = 4u;
inline constexpr OrphanCandidate kCandidates[kCandidateCount] = {
    {"ufs_card", kGccBasePa + 0x75000u, 0x004u, 0x010u},
    {"ufs_phy",  kGccBasePa + 0x77000u, 0x004u, 0x010u},
    {"emac_0",   kGccBasePa + 0xaa000u, 0x004u, 0x010u},
    {"emac_1",   kGccBasePa + 0xba000u, 0x004u, 0x010u},
};

// Compile-time guard proving NO candidate maps or touches display/video/USB GDSCs.
constexpr bool isForbiddenGccOffset(uint32_t gccOff) {
    return gccOff == 0x7d050u || // hlos1_vote_mmnoc_mmu_tbu_hf0_gdsc (DISPLAY — FORBIDDEN!)
           gccOff == 0x7d058u || // hlos1_vote_mmnoc_mmu_tbu_hf1_gdsc (DISPLAY — FORBIDDEN!)
           gccOff == 0x7d054u || // hlos1_vote_mmnoc_mmu_tbu_sf0_gdsc
           gccOff == 0x7d06cu || // hlos1_vote_mmnoc_mmu_tbu_sf1_gdsc
           gccOff == 0x7d05cu || // hlos1_vote_turing_mmu_tbu0_gdsc
           gccOff == 0xab004u;   // usb30_mp_gdsc (Huawei cover — FORBIDDEN!)
}

constexpr bool candidatesSafe() {
    for (unsigned i = 0; i < kCandidateCount; ++i) {
        const auto &c = kCandidates[i];
        if ((c.pagePa & 0xfffu) != 0u) return false;
        if (c.pagePa == kGccBasePa + 0x7d000u) return false; // TBU vote page never mapped
        if (c.pagePa == kGccBasePa + 0xab000u) return false; // USB30 MP page never mapped
        if (c.gdscrOff >= kGccPageSize || c.cbcrOff >= kGccPageSize) return false;
        if ((c.gdscrOff & 3u) != 0u || (c.cbcrOff & 3u) != 0u) return false;
        const uint32_t fullOff = (c.pagePa - kGccBasePa) + c.gdscrOff;
        if (isForbiddenGccOffset(fullOff)) return false;
    }
    return true;
}
static_assert(candidatesSafe(), "orphan GDSC table violates forbidden GCC GDSC invariant");

enum class Status : uint8_t {
    Unprobed = 0,
    AlreadyOff = 1,
    PoweredUnused = 2,       // Read-only probe confirmed powered-on with unvoted clock
    Collapsed = 3,           // Safely collapsed and PWR_ON verified 0
    SkippedClockActive = 4,  // Branch clock still enabled or running -> untouched
    SkippedHwCtrl = 5,       // HW_CONTROL=1 -> untouched
    CollapseTimeout = 6,     // SW_COLLAPSE written, PWR_ON stayed 1 past 500 us
    IoError = 7,             // Mapping failed or 0xffffffff bus read
};

inline const char *statusName(Status s) {
    switch (s) {
        case Status::Unprobed:           return "unprobed";
        case Status::AlreadyOff:         return "off";
        case Status::PoweredUnused:      return "unused";
        case Status::Collapsed:          return "collapsed";
        case Status::SkippedClockActive: return "clk_on";
        case Status::SkippedHwCtrl:      return "hw_ctrl";
        case Status::CollapseTimeout:    return "timeout";
        case Status::IoError:            return "io_err";
    }
    return "unknown";
}

struct CandidateReport {
    Status status = Status::Unprobed;
    uint32_t initialCbcr = 0;
    uint32_t initialGdscr = 0;
    uint32_t finalGdscr = 0;
    uint32_t pollCount = 0;
};

struct SweepReport {
    bool probed = false;
    bool collapsedRun = false;
    CandidateReport items[kCandidateCount]{};
};

// Evaluate (and optionally collapse) one orphan GDSC using caller-provided
// page-scoped read32 / write32 / delayUs callbacks.
template <typename ReadFn, typename WriteFn, typename DelayUsFn>
inline CandidateReport processCandidate(const OrphanCandidate &c, bool allowCollapse,
                                        ReadFn &&read32, WriteFn &&write32,
                                        DelayUsFn &&delayUs) {
    CandidateReport r{};
    const uint32_t cbcr = read32(c.cbcrOff);
    const uint32_t gdscr = read32(c.gdscrOff);
    r.initialCbcr = cbcr;
    r.initialGdscr = gdscr;
    r.finalGdscr = gdscr;

    if (cbcr == UINT32_MAX || gdscr == UINT32_MAX) {
        r.status = Status::IoError;
        return r;
    }

    // Already powered down: zero writes.
    if ((gdscr & kGdscPwrOnBit) == 0u) {
        r.status = Status::AlreadyOff;
        return r;
    }

    // Refuse collapse if branch clock is voted ON or not yet halted.
    const bool clockUnused = ((cbcr & kCbcrEnableBit) == 0u) && ((cbcr & kCbcrClkOffBit) != 0u);
    if (!clockUnused) {
        r.status = Status::SkippedClockActive;
        return r;
    }

    // Refuse collapse if hardware power-control owns this GDSC.
    if ((gdscr & kGdscHwControlBit) != 0u) {
        r.status = Status::SkippedHwCtrl;
        return r;
    }

    if (!allowCollapse) {
        r.status = Status::PoweredUnused;
        return r;
    }

    // Set SW_COLLAPSE (BIT(0)) and poll up to 500 us for PWR_ON (BIT(31)) == 0.
    write32(c.gdscrOff, gdscr | kGdscSwCollapseBit);
    for (unsigned i = 0; i < kCollapsePollLimit; ++i) {
        const uint32_t cur = read32(c.gdscrOff);
        r.finalGdscr = cur;
        r.pollCount = i + 1u;
        if (cur == UINT32_MAX) {
            r.status = Status::IoError;
            return r;
        }
        if ((cur & kGdscPwrOnBit) == 0u) {
            r.status = Status::Collapsed;
            return r;
        }
        delayUs(kCollapsePollStepUs);
    }
    r.status = Status::CollapseTimeout;
    return r;
}

} // namespace gaokun::gdsc
