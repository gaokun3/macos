// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (MateBook E Go / gaokun3) Hardware Video Codec (Qualcomm Iris / VPU2, HFI Gen1).
//
// Hardware constants verified directly against gaokun3-linux:
//   - arch/arm64/boot/dts/qcom/sc8280xp.dtsi (L644-647, L4254-4340)
//   - arch/arm64/boot/dts/qcom/sc8280xp-huawei-gaokun3.dts (L970-973)
//   - arch/arm64/boot/dts/qcom/sc8280xp-huawei-gaokun3-el2-board.dtso (L28-32)
//   - drivers/clk/qcom/gcc-sc8280xp.c (L6695-6740, L7445-7447, L7518-7519)
//   - drivers/clk/qcom/videocc-sm8350.c (L39-63, L156-485, L518-575)
//   - drivers/media/platform/qcom/iris/{iris_vpu_register_defines.h,iris_firmware.c,iris_platform_vpu2.c}
//
// Pure header: zero kernel includes; host-tested under ASan/UBSan by tests/video_v1_host.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace gaokun::video {

// ---------------------------------------------------------------------------
// 1. SC8280XP Physical Memory Map, IRQ, Firmware Carveout, and SMMU IDs
// ---------------------------------------------------------------------------
inline constexpr uint32_t kGccVideoPagePa       = 0x00128000u; // GCC 0x00100000 + 0x28000
inline constexpr uint32_t kGccVideoPageSize     = 0x00001000u;
inline constexpr uint32_t kVideoccBasePa        = 0x0abf0000u; // qcom,sc8280xp-videocc
inline constexpr uint32_t kVideoccSize          = 0x00010000u;
inline constexpr uint32_t kIrisBasePa           = 0x0aa00000u; // qcom,sc8280xp-iris
inline constexpr uint32_t kIrisSize             = 0x00100000u;
inline constexpr uint32_t kAppsSmmuBasePa       = 0x15000000u;
inline constexpr uint32_t kAppsSmmuGrSize       = 0x00002000u;

inline constexpr uint64_t kFwRegionPa           = 0x86700000ull; // pil_video_mem
inline constexpr uint64_t kFwRegionSize         = 0x00500000ull; // 5 MiB no-map
inline constexpr uint32_t kDmaMaskMax           = 0xdfffffffu;   // iris VPU2 dma_mask < 0xe0000000
inline constexpr uint32_t kPasId                = 9u;            // IRIS_PAS_ID
inline constexpr uint32_t kIrqSpi               = 174u;          // GIC_SPI 174 LEVEL_HIGH
inline constexpr uint32_t kIrqIntId             = 206u;          // 32 + 174

// apps_smmu SIDs: DMA <0x2a00 0x400> -> {0x2a00, 0x2e00}; EL2 FW <0x2a02 0x400> -> {0x2a02, 0x2e02}
inline constexpr uint32_t kSmmuSidDma           = 0x2a00u;
inline constexpr uint32_t kSmmuSidFw            = 0x2a02u;
inline constexpr uint32_t kSmmuSidArp           = 0x2a04u; // encoder CP non-pixel
inline constexpr uint32_t kArpBank              = 15;
inline constexpr uint32_t kVideoBank            = 101; // candidate only, 100 belongs to MP
inline constexpr uint32_t kVideoFwBank          = 120; // UEFI owner, read-only
inline constexpr uint32_t kVideoFwCandidate     = 102; // optional Linux video-firmware child domain
inline constexpr uint32_t kSmmuSidMask          = 0x0400u;
inline constexpr uint32_t kSmmuGroups           = 212u;
inline constexpr uint32_t kSmmuBanks            = 127u;

// ---------------------------------------------------------------------------
// 2. GCC Video Clocks & Resets (relative to kGccVideoPagePa = 0x00128000)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kGccVideoBcr          = 0x000u; // 0x28000
inline constexpr uint32_t kGccVideoAhbCbcr      = 0x004u; // 0x28004 critical CBCR
inline constexpr uint32_t kGccVideoAxi0Cbcr     = 0x010u; // 0x28010 bit0=en bit1=hwcg bit2=ARES
inline constexpr uint32_t kGccVideoAxi1Cbcr     = 0x018u; // 0x28018
inline constexpr uint32_t kGccVideoVcodecThrot  = 0x020u; // 0x28020
inline constexpr uint32_t kGccVideoCvpThrot     = 0x024u; // 0x28024
inline constexpr uint32_t kGccVideoXoCbcr       = 0x028u; // 0x28028 critical CBCR

inline constexpr uint32_t kCbcrEnable           = 1u << 0;
inline constexpr uint32_t kCbcrHwcg             = 1u << 1;
inline constexpr uint32_t kCbcrAres             = 1u << 2;
inline constexpr uint32_t kCbcrClkOff           = 1u << 31;

// ---------------------------------------------------------------------------
// 3. SC8280XP VIDEOCC Registers (relative to kVideoccBasePa = 0x0abf0000)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kVccPll0Base          = 0x042cu; // Lucid 5LPE PLL0 (720..1680 MHz)
inline constexpr uint32_t kVccPll1Base          = 0x07d0u;
inline constexpr uint32_t kVccPllModeOff        = 0x00u;
inline constexpr uint32_t kVccPllLValOff        = 0x04u;
inline constexpr uint32_t kVccPllStatusOff      = 0x30u;
inline constexpr uint32_t kVccPllOpmodeOff      = 0x38u;
inline constexpr uint32_t kVccPllAlphaOff       = 0x40u;

inline constexpr uint32_t kVccMvs0CmdRcgr       = 0x0b94u;
inline constexpr uint32_t kVccMvs0CfgRcgr       = 0x0b98u;
inline constexpr uint32_t kVccAhbCmdRcgr        = 0x0bd4u;
inline constexpr uint32_t kVccMvs0cBcr          = 0x0bf4u;
inline constexpr uint32_t kVccMvs0cGdscr        = 0x0bf8u; // MVS0C_GDSC ("venus")
inline constexpr uint32_t kVccMvs0cCbcr         = 0x0c34u; // VIDEO_CC_MVS0C_CLK (ARES bit 2)
inline constexpr uint32_t kVccMvs0cDiv          = 0x0c54u;
inline constexpr uint32_t kVccMvs0Bcr           = 0x0d14u;
inline constexpr uint32_t kVccMvs0Gdscr         = 0x0d18u; // MVS0_GDSC ("vcodec0", HW_CTRL)
inline constexpr uint32_t kVccMvs0Cbcr          = 0x0d34u; // VIDEO_CC_MVS0_CLK
inline constexpr uint32_t kVccMvs0Div           = 0x0d54u;
inline constexpr uint32_t kVccInterfaceBcr      = 0x0e54u;
inline constexpr uint32_t kVccAhbCbcr           = 0x0e58u; // critical CBCR
// SC8280XP-specific overrides in videocc-sm8350.c:520-563:
inline constexpr uint32_t kVccXoCmdRcgr         = 0x0f14u;
inline constexpr uint32_t kVccXoCbcr            = 0x0f34u; // critical CBCR
inline constexpr uint32_t kVccSleepCmdRcgr      = 0x0f38u;
inline constexpr uint32_t kVccSleepCbcr         = 0x0f58u;

inline constexpr uint32_t kGdscSwCollapse       = 1u << 0;
inline constexpr uint32_t kGdscHwControl        = 1u << 1;
inline constexpr uint32_t kGdscPwrOn            = 1u << 31;

// ---------------------------------------------------------------------------
// 4. Iris / VPU2 (HFI Gen1) MMIO Offsets (relative to kIrisBasePa = 0x0aa00000)
// ---------------------------------------------------------------------------
inline constexpr uint32_t kIrisCpuCsBase        = 0x0a0000u;
inline constexpr uint32_t kIrisWrapperBase      = 0x0b0000u;
inline constexpr uint32_t kIrisWrapperTzBase    = 0x0c0000u;
inline constexpr uint32_t kIrisAonBase          = 0x0e0000u;

inline constexpr uint32_t kIrisRegCtrlInit      = kIrisCpuCsBase + 0x048u;
inline constexpr uint32_t kIrisRegSciacmdArg0   = kIrisCpuCsBase + 0x04cu;
inline constexpr uint32_t kIrisRegHwVersion     = kIrisWrapperBase + 0x000u;
inline constexpr uint32_t kIrisRegIntrStatus    = kIrisWrapperBase + 0x00cu;
inline constexpr uint32_t kIrisRegCorePwrStat   = kIrisWrapperBase + 0x080u;
inline constexpr uint32_t kIrisRegCoreClkCfg    = kIrisWrapperBase + 0x088u;

// ---------------------------------------------------------------------------
// 5. V1 Read-Only Snapshot & SMMU Audit (strictly prerequisite-gated)
// ---------------------------------------------------------------------------
struct Snapshot {
    bool gccMapped = false;
    bool videoccMapped = false;
    bool videoccRead = false;
    bool irisMapped = false;
    bool irisRead = false;

    uint32_t gccAhb = 0;
    uint32_t gccAxi0 = 0;
    uint32_t gccAxi1 = 0;
    uint32_t gccXo = 0;

    uint32_t vccPll0Mode = 0;
    uint32_t vccPll0L = 0;
    uint32_t vccMvs0Cmd = 0;
    uint32_t vccMvs0cGdscr = 0;
    uint32_t vccMvs0cCbcr = 0;
    uint32_t vccMvs0Gdscr = 0;
    uint32_t vccMvs0Cbcr = 0;
    uint32_t vccAhbCbcr = 0;
    uint32_t vccXoCbcr = 0;

    uint32_t irisHwVersion = 0;
    uint32_t irisIntrStatus = 0;
    uint32_t irisSciacmdArg0 = 0;
    uint32_t irisCorePwrStat = 0;
};

struct Stream {
    uint32_t hits = 0, s2cr = 0, smr = 0, index = kSmmuGroups;
};

struct SmmuAudit {
    bool ok = false;
    bool layoutOk = false;
    uint32_t cr0 = 0;
    uint32_t gfsr = 0;
    uint32_t freeSmrs = 0;
    Stream dma{}, fw{}, arp{};
    uint32_t freeIndex = kSmmuGroups, arpAttr = 0, videoAttr = 0, videoAttr2 = 0;
    bool videoUsed = false, arpUsed = false;
    uint32_t fwAttr = 0, candidateAttr = 0, fwClients = 0;
    bool fwNested = false, candidateUsed = false;
    bool ambiguous = false;
};

inline bool cbcrRunning(uint32_t val) {
    return val != UINT32_MAX && (val & kCbcrEnable) != 0u && (val & kCbcrClkOff) == 0u;
}

inline bool gdscPowered(uint32_t val) {
    return val != UINT32_MAX && (val & kGdscPwrOn) != 0u;
}

inline bool smrMatchesSid(uint32_t smr, uint32_t sid) {
    if ((smr & (1u << 31)) == 0u) return false;
    const uint32_t mask = (smr >> 16) & 0x7fffu;
    const uint32_t id = smr & 0x7fffu;
    return ((sid & ~mask) == (id & ~mask));
}

inline bool validVideoPll0L(uint32_t l) {
    const uint32_t low = l & 0xffffu;
    return low == 0x25u || low == 0x34u || low == 0x39u || low == 0x45u;
}

template <class Bus>
inline void captureSnapshot(Bus &gccBus, Bus &vccBus, Bus &irisBus, Snapshot &out,
                            bool ownedPower = false) {
    out = {};
    if (!gccBus.map(kGccVideoPagePa, kGccVideoPageSize)) return;
    out.gccMapped = true;
    out.gccAhb  = gccBus.read(kGccVideoAhbCbcr);
    out.gccAxi0 = gccBus.read(kGccVideoAxi0Cbcr);
    out.gccAxi1 = gccBus.read(kGccVideoAxi1Cbcr);
    out.gccXo   = gccBus.read(kGccVideoXoCbcr);

    // Gate videocc MMIO strictly on GCC_VIDEO_AHB_CLK being enabled and unhalted.
    if (!cbcrRunning(out.gccAhb) || !cbcrRunning(out.gccXo)) return;
    if (!vccBus.map(kVideoccBasePa, kVideoccSize)) return;
    out.videoccMapped = true;
    out.vccPll0Mode  = vccBus.read(kVccPll0Base + kVccPllModeOff);
    out.vccPll0L     = vccBus.read(kVccPll0Base + kVccPllLValOff);
    out.vccMvs0Cmd   = vccBus.read(kVccMvs0CmdRcgr);
    out.vccMvs0cGdscr = vccBus.read(kVccMvs0cGdscr);
    out.vccMvs0cCbcr = vccBus.read(kVccMvs0cCbcr);
    out.vccMvs0Gdscr = vccBus.read(kVccMvs0Gdscr);
    out.vccMvs0Cbcr  = vccBus.read(kVccMvs0Cbcr);
    out.vccAhbCbcr   = vccBus.read(kVccAhbCbcr);
    out.vccXoCbcr    = vccBus.read(kVccXoCbcr);
    out.videoccRead  = true;

    // Gate iris wrapper MMIO strictly on MVS0C_GDSC powered + MVS0C_CLK unhalted + VIDEO_CC_AHB_CLK unhalted.
    // On #147322 the two critical CBCRs read zero before AND after the
    // enable writes. Linux qcom_branch_set_clk_en does not poll these
    // bits. Only accept this pair after our full clock sequence succeeds,
    // with positive evidence from the PLL, RCG, both domains and branches.
    const bool indirect = ownedPower && !out.vccAhbCbcr && !out.vccXoCbcr &&
        out.vccPll0Mode != UINT32_MAX && (out.vccPll0Mode & 0x80000005) == 0x80000005 &&
        out.vccPll0L != UINT32_MAX && validVideoPll0L(out.vccPll0L) && !(out.vccMvs0Cmd & 0x80000003u) &&
        gdscPowered(out.vccMvs0Gdscr) && !(out.vccMvs0Gdscr & kGdscSwCollapse) &&
        cbcrRunning(out.vccMvs0Cbcr) && !(out.vccMvs0Cbcr & kCbcrAres);
    if (!gdscPowered(out.vccMvs0cGdscr) || (out.vccMvs0cGdscr & kGdscSwCollapse) ||
        !cbcrRunning(out.vccMvs0cCbcr) || (out.vccMvs0cCbcr & kCbcrAres) ||
        (!indirect && (!cbcrRunning(out.vccAhbCbcr) || !cbcrRunning(out.vccXoCbcr))) ||
        !cbcrRunning(out.gccAxi0) || (out.gccAxi0 & kCbcrAres))
        return;
    if (!irisBus.map(kIrisBasePa, kIrisSize)) return;
    out.irisMapped = true;
    out.irisHwVersion   = irisBus.read(kIrisRegHwVersion);
    if (!out.irisHwVersion || out.irisHwVersion == UINT32_MAX) return;
    out.irisIntrStatus  = irisBus.read(kIrisRegIntrStatus);
    out.irisSciacmdArg0 = irisBus.read(kIrisRegSciacmdArg0);
    out.irisCorePwrStat = irisBus.read(kIrisRegCorePwrStat);
    out.irisRead = true;
}

// Optional observation of one unrelated SID and prospective bank
// during the same read-only GR0/GR1 pass. This cannot reserve a context.
struct StreamSurvey {
    uint32_t sid, bank;
    uint32_t matches=0, index=kSmmuGroups, match=0, route=0;
    uint32_t users=0, nested=0, attr=0, attr2=0;
    bool complete=false;

    bool same(const StreamSurvey &s) const {
        return complete && s.complete && s.sid==sid && s.bank==bank && s.matches==matches &&
               s.index==index && s.match==match && s.route==route && s.users==users &&
               s.nested==nested && s.attr==attr && s.attr2==attr2;
    }
};

// Observers hold the media lease. A quarantined stream can outlive
// either sibling, but its SID, slot and CB (or FAULT) must still match.
inline constexpr uint32_t kFault = 2u << 16;
struct IrisSlots {
    unsigned first=kSmmuGroups,second=kSmmuGroups;
    unsigned arpFirst=kSmmuGroups,arpSecond=kSmmuGroups;
    bool videoRetained=false,arpRetained=false;
    bool active() const {return first<kSmmuGroups && second<kSmmuGroups && first!=second;}
    bool ownsArp(unsigned i,uint32_t smr,uint32_t route) const {
        return (arpRetained || active()) && arpFirst!=arpSecond &&
            (route==kArpBank || (arpRetained && route==kFault)) &&
            ((i==arpFirst && smr==(0x80000000u|kSmmuSidArp)) ||
             (i==arpSecond && smr==(0x80000000u|kSmmuSidArp|kSmmuSidMask)));
    }
    bool owns(unsigned i,uint32_t smr,uint32_t route) const {
        return first!=second && (route==kVideoBank || (videoRetained && route==kFault)) &&
            ((i==first && smr==(0x80000000u|kSmmuSidDma)) ||
             (i==second && smr==(0x80000000u|kSmmuSidDma|kSmmuSidMask)));
    }
    bool complete(const SmmuAudit &a) const {
        const unsigned dma=(first<kSmmuGroups?1u:0u)|(second<kSmmuGroups?2u:0u);
        const unsigned arp=(arpFirst<kSmmuGroups?1u:0u)|(arpSecond<kSmmuGroups?2u:0u);
        return (!dma || ((videoRetained || dma==3) && a.dma.hits==dma &&
                owns(a.dma.index,a.dma.smr,a.dma.s2cr))) &&
               (!arp || ((arpRetained || arp==3) && a.arp.hits==arp &&
                ownsArp(a.arp.index,a.arp.smr,a.arp.s2cr)));
    }
};

template<class Lease> inline IrisSlots mediaSlots(const Lease &lease) {
    const auto &r=lease.state;
    return {r.first,r.second,r.arpFirst,r.arpSecond,r.videoRetained,r.arpRetained};
}

// Called only for a failed close/attach under the media lease. Never
// release backing memory here. Count still-valid reserved SMRs
// and keep the bank quarantined. The next audit rechecks every route.
template<unsigned Bank,class Lease,class Bus>
inline void retainIrisSlots(Lease &lease,Bus &bus,unsigned first,unsigned second,bool counted) {
    static_assert(Bank==kArpBank || Bank==kVideoBank);
    constexpr bool arp=Bank==kArpBank;
    auto &r=lease.state;
    auto &a=arp?r.arpFirst:r.first;
    auto &b=arp?r.arpSecond:r.second;
    if (counted) {
        if (a!=first || b!=second) return;
        lease.releasePersistent(2);
    } else if (a!=~0u || b!=~0u) return;
    auto live=[&](unsigned slot) {
        if (slot>=kSmmuGroups) return ~0u;
        if (!(bus.read(0x800u+4*slot)>>31)) return ~0u;
        // Leave an unexpected valid slot in the expected set so that
        // complete() rejects a foreign SID, mask or context on recheck.
        return slot;
    };
    a=live(first);b=live(second);
    const unsigned n=(a!=~0u)+(b!=~0u);
    (arp?r.arpRetained:r.videoRetained)=n!=0;
    lease.claimPersistent(n);
}

template <class Bus>
inline void auditSmmu(Bus &smmuBus, SmmuAudit &out, StreamSurvey *extra=nullptr, IrisSlots iris={}) {
    out = {};
    if (extra) {
        *extra={extra->sid,extra->bank};
        if (extra->sid>0x7fff || extra->bank>=kSmmuBanks) return;
    }
    if (!smmuBus.map(kAppsSmmuBasePa, kAppsSmmuGrSize)) return;
    const uint32_t cr0 = smmuBus.read(0x000u);
    const uint32_t id0 = smmuBus.read(0x020u);
    const uint32_t id1 = smmuBus.read(0x024u);
    const uint32_t id2 = smmuBus.read(0x028u);
    const uint32_t gfsr = smmuBus.read(0x048u);
    out.cr0 = cr0;
    out.gfsr = gfsr;
    if (gfsr == UINT32_MAX || (cr0 & 9u) != 0u || id0 != 0x7c017ed4u || id1 != 0x6000007fu || id2 != 0x5111u) {
        return;
    }
    out.layoutOk = true;
    // Match both aliases and all three VPU2 streams. Account for direct
    // and nested users as in GaokunMpCheck. Never infer an idle context
    // from one empty SMR or the absence of a boot-time identity mapping.
    for (uint32_t i = 0; i < kSmmuGroups; ++i) {
        const uint32_t off = 0x800u + 4u * i;
        const uint32_t smr = smmuBus.read(off);
        if (smr == UINT32_MAX) return;
        if (!(smr >> 31)) {
            if (out.freeIndex == kSmmuGroups) out.freeIndex = i;
            ++out.freeSmrs;
            continue;
        }
        const uint32_t s2cr = smmuBus.read(0xc00u + 4u * i);
        if (s2cr == UINT32_MAX || smmuBus.read(off) != smr) return;
        if (extra && smrMatchesSid(smr,extra->sid)) {
            if (++extra->matches==1) {
                extra->index=i;extra->match=smr;extra->route=s2cr;
            }
        }
        if (((s2cr >> 16) & 3) == 0) {
            if (extra && (s2cr&255)==extra->bank) ++extra->users;
            out.videoUsed |= (s2cr & 255) == kVideoBank;
            out.arpUsed |= (s2cr & 255) == kArpBank;
            out.fwClients += (s2cr & 255) == kVideoFwBank;
            out.candidateUsed |= (s2cr & 255) == kVideoFwCandidate;
        }
        auto match = [&](Stream &stream, uint32_t sid) {
            uint32_t hits = unsigned(smrMatchesSid(smr, sid)) |
                            (unsigned(smrMatchesSid(smr, sid | kSmmuSidMask)) << 1);
            if (!hits) return;
            if (stream.hits) {
                const bool pair=extra && !(hits&stream.hits) &&
                    ((sid==kSmmuSidDma && iris.owns(stream.index,stream.smr,stream.s2cr) && iris.owns(i,smr,s2cr)) ||
                     (sid==kSmmuSidArp && iris.ownsArp(stream.index,stream.smr,stream.s2cr) && iris.ownsArp(i,smr,s2cr)));
                if (!pair) out.ambiguous=true;
            }
            stream = {stream.hits | hits, s2cr, smr, i};
        };
        match(out.dma, kSmmuSidDma);
        match(out.fw, kSmmuSidFw);
        match(out.arp, kSmmuSidArp);
    }
    for (uint32_t b = 0; b < kSmmuBanks; ++b) {
        const uint32_t attr = smmuBus.read(0x1000u + b*4);
        if (attr == UINT32_MAX) return;
        if (((attr >> 16) & 3) == 3) {
            if (extra && ((attr>>8)&255)==extra->bank) ++extra->nested;
            out.videoUsed |= ((attr >> 8) & 255) == kVideoBank;
            out.arpUsed |= ((attr >> 8) & 255) == kArpBank;
            out.fwNested |= ((attr >> 8) & 255) == kVideoFwBank;
            out.candidateUsed |= ((attr >> 8) & 255) == kVideoFwCandidate;
        }
        if (extra && b==extra->bank) extra->attr=attr;
        if (b == kArpBank) out.arpAttr = attr;
        if (b == kVideoBank) out.videoAttr = attr;
        if (b == kVideoFwBank) out.fwAttr = attr;
        if (b == kVideoFwCandidate) out.candidateAttr = attr;
    }
    if (extra) {
        extra->attr2=smmuBus.read(0x1800u+extra->bank*4);
        if (extra->attr2==UINT32_MAX) return;
    }
    out.videoAttr2 = smmuBus.read(0x1800u + kVideoBank*4);
    if (out.videoAttr2 == UINT32_MAX) return;
    if ((out.dma.hits && (out.dma.index == out.fw.index || out.dma.index == out.arp.index)) ||
        (out.arp.hits && out.arp.index == out.fw.index)) out.ambiguous = true;
    if (!iris.complete(out) || (!extra && (iris.videoRetained || iris.arpRetained))) out.ambiguous=true;
    out.ok = !out.ambiguous && !out.gfsr && smmuBus.read(0x000u) == cr0 &&
             smmuBus.read(0x048u) == 0u;
    if (extra) extra->complete=out.ok;
}

// ---------------------------------------------------------------------------
inline constexpr size_t kStatusBytes = 1792;
inline int formatStatus(const Snapshot &s, const SmmuAudit &sm, uint32_t stageReq, char *out, size_t cap) {
    if (!out || !cap) return 0;
    int n = snprintf(out, cap,
        "GK3VID st=%u gcc=%u ahb=%x axi0=%x axi1=%x xo=%x vcc=%u if=%x/%x pll=%x/%x "
        "cmd=%x m0c=%x/%x m0=%x/%x iris=%u ver=%x irq=%x scia=%x pwr=%x "
        "smmu=%u cr0=%x fsr=%x free=%u multi=%u dma=%x(%x) ds=%u/%x fw=%x(%x) fs=%u/%x "
        "arp=%x(%x) as=%u/%x b15=%u/%x b101=%u/%x/%x first=%u",
        stageReq, unsigned(s.gccMapped), s.gccAhb, s.gccAxi0, s.gccAxi1, s.gccXo,
        unsigned(s.videoccRead), s.vccAhbCbcr, s.vccXoCbcr, s.vccPll0Mode, s.vccPll0L,
        s.vccMvs0Cmd, s.vccMvs0cGdscr, s.vccMvs0cCbcr, s.vccMvs0Gdscr, s.vccMvs0Cbcr,
        unsigned(s.irisRead), s.irisHwVersion, s.irisIntrStatus, s.irisSciacmdArg0, s.irisCorePwrStat,
        unsigned(sm.ok), sm.cr0, sm.gfsr, sm.freeSmrs, unsigned(sm.ambiguous),
        sm.dma.hits, sm.dma.s2cr, sm.dma.index, sm.dma.smr, sm.fw.hits, sm.fw.s2cr, sm.fw.index, sm.fw.smr, sm.arp.hits, sm.arp.s2cr, sm.arp.index, sm.arp.smr,
        unsigned(sm.arpUsed), sm.arpAttr, unsigned(sm.videoUsed), sm.videoAttr, sm.videoAttr2, sm.freeIndex);
    if (n > 0 && size_t(n) < cap) return n;
    out[0] = 0;
    return 0;
}

} // namespace gaokun::video
