// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (gaokun3) Phase L1 staged LLCC slice & Adreno 690 GBIF CX activation.
//
// Hardware single source of truth (gaokun3-linux + live Batch 77 silicon dump):
//   - arch/arm64/boot/dts/qcom/sc8280xp.dtsi:
//       system-cache-controller@9200000 ("qcom,sc8280xp-llcc"):
//         llcc0_base..llcc7_base = 0x09200000 + k * 0x80000 (size 0x58000)
//         llcc_broadcast_base    = 0x09600000 (size 0x58000; pre-v4.1, no bcast_and)
//       gpu_smmu: iommu@3da0000 ("arm,mmu-500" -> have_mmu500 == true)
//   - Live silicon identity verified on gaokun3:
//       LLCC_COMMON_HW_INFO (broadcast +0x30000) = 0x02010000 (LLCC v2.1)
//       LLCC_COMMON_STATUS0 (llcc0     +0x3000c) = 0x804004c1 (num_banks = 8)
//   - drivers/soc/qcom/llcc-qcom.c (sc8280xp_data, sc8280xp_cfg, llcc_v1_reg_offset):
//       LLCC_TRP_ACT_CTRLn(sid)    = sid * 0x1000 (broadcast_base; bit0=TRIG, [2:1]=opcode)
//       LLCC_TRP_STATUSn(sid)      = 0x0004 + sid * 0x1000 (broadcast_base; bit0=ACT, bit1=DEACT)
//       LLCC_TRP_ATTR0_CFGn(sid)   = 0x21000 + 8 * sid (broadcast_base; [31:16]=bonus, [15:0]=res)
//       LLCC_TRP_ATTR1_CFGn(sid)   = 0x21004 + 8 * sid (broadcast_base; [31:16]=lines/bank,
//                                                       [6:4]=prio, [3]=fixed, [2]=probe, [1:0]=mode)
//       LLCC_TRP_SCID_DIS_CAP_ALLOC= 0x21f00 (broadcast_base)
//       LLCC_TRP_PCB_ACT           = 0x21f04 (broadcast_base; version < 4.1.0.0)
//       LLCC_TRP_WRSC_EN           = 0x21f20 (broadcast_base; version >= 2.0.0.0)
//       LLCC_TRP_WRSC_CACHEABLE_EN = 0x21f2c (broadcast_base; version >= 2.1.0.0)
//   - drivers/gpu/drm/msm/adreno/a6xx_gpu.c (a6xx_llc_activate for A690 GEN4 + MMU-500):
//       REG_A6XX_UCHE_GBIF_GX_CONFIG = 0x0e3a (GX domain, read-only here; restored by pwrup_reglist)
//       REG_A6XX_GBIF_SCACHE_CNTL0   = 0x3c01 (GBIF CX; rmw mask 0x00007d00 val 0x00003100)
//       REG_A6XX_GBIF_SCACHE_CNTL1   = 0x3c02 (GBIF CX; rmw mask 0x01ffffff val 0x00c6318c,
//                                              preserving [29:25] for SMMU-500/XBL)
//
// Staged opt-in boot-arg `gk-llcc=<0|1|2|3>` (default 0 = 0 B daily boot-args delta):
//   - 0: off (zero MMIO maps, zero reads, zero writes; read-only sysctl status only).
//   - 1: CPU/MMU `activate_on_init` slices only (CPUSS=1 6M, CPUHWT=5 512K,
//        MMUHWT=13 1M, WRCACHE=31 1M); GPU GBIF read-only.
//   - 2: + GPU slices (GPUHTW=11 1M, GPU=12 4M wrsc=1) + A690 GBIF CX routing
//        (0x3c01/0x3c02 RMW, strictly gated on GPU slice active) + post-IFPC readback.
//   - 3: + DISP=16 (6M, retain=1) + CMPT=10 (6M, retain=0).
//
// Hard Safety Invariants:
//   - ZERO EDAC register maps, reads, or writes.
//   - ZERO TRP_ACT_CLEARn writes (pre-v4.1 hardware).
//   - Already-active slices are never overwritten or re-triggered.
//   - Every LLCC & GBIF write is readback-verified; first mismatch/timeout aborts fail-closed.
//   - GBIF_SCACHE_CNTL0/1 are NEVER written unless LLCC GPU slice (12) is verified ACTIVE.
#pragma once

#include <stddef.h>
#include <stdint.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace gaokun::llcc {

// Staged activation modes parsed from boot-arg "gk-llcc".
inline constexpr uint8_t kModeOff      = 0u;
inline constexpr uint8_t kModeCpuMmu   = 1u;
inline constexpr uint8_t kModeGpuGbif  = 2u;
inline constexpr uint8_t kModeDispCmpt = 3u;

inline constexpr uint8_t sanitizeMode(uint32_t raw) {
    return raw <= kModeDispCmpt ? uint8_t(raw) : kModeOff;
}

// Adreno 690 GPU dword register indices in the 0x03d00000 window.
inline constexpr uint32_t kRegUcheGbifGxConfig = 0x0e3au;
inline constexpr uint32_t kRegGbifScacheCntl0  = 0x3c01u;
inline constexpr uint32_t kRegGbifScacheCntl1  = 0x3c02u;

// SC8280XP A690 GBIF CX scache routing masks and values (SCID 12 = LLCC_GPU).
inline constexpr uint8_t  kScidCpuss     = 1u;
inline constexpr uint8_t  kScidCpuHtw    = 5u;
inline constexpr uint8_t  kScidCmpt      = 10u;
inline constexpr uint8_t  kScidGpuHtw    = 11u;
inline constexpr uint8_t  kScidGpu       = 12u;
inline constexpr uint8_t  kScidMmuHwt    = 13u;
inline constexpr uint8_t  kScidDisp      = 16u;
inline constexpr uint8_t  kScidWrCache   = 31u;

inline constexpr uint32_t kCntl0Mask     = (0x1fu << 10) | (1u << 8); // 0x00007d00
inline constexpr uint32_t kCntl0Expected = (uint32_t(kScidGpu) << 10) | (1u << 8); // 0x00003100
inline constexpr uint32_t kCntl1Mask     = 0x01ffffffu; // GENMASK(24, 0), preserving [29:25]
inline constexpr uint32_t kCntl1Expected =
    (uint32_t(kScidGpu) << 0)  | (uint32_t(kScidGpu) << 5)  |
    (uint32_t(kScidGpu) << 10) | (uint32_t(kScidGpu) << 15) |
    (uint32_t(kScidGpu) << 20); // 0x00c6318c

static_assert(kCntl0Mask == 0x00007d00u, "A690 GBIF_SCACHE_CNTL0 mask");
static_assert(kCntl0Expected == 0x00003100u, "A690 GBIF_SCACHE_CNTL0 SCID 12 + enable");
static_assert(kCntl1Mask == 0x01ffffffu, "A690 GBIF_SCACHE_CNTL1 mask preserves [29:25]");
static_assert(kCntl1Expected == 0x00c6318cu, "A690 GBIF_SCACHE_CNTL1 SCID 12 x 5");

// SC8280XP LLCC physical bases and v1-table register offsets (zero EDAC offsets).
inline constexpr uint32_t kLlcc0BasePa     = 0x09200000u;
inline constexpr uint32_t kLlccBcastBasePa = 0x09600000u;
inline constexpr uint32_t kPageBytes       = 0x1000u;

inline constexpr uint32_t kOffCommonHwInfo    = 0x30000u; // broadcast_base (RO only)
inline constexpr uint32_t kOffCommonStatus0   = 0x3000cu; // llcc0_base (RO only)
inline constexpr uint32_t kOffTrpAttrBase     = 0x21000u; // broadcast_base
inline constexpr uint32_t kOffDisCapAlloc     = 0x21f00u; // broadcast_base
inline constexpr uint32_t kOffPcbAct          = 0x21f04u; // broadcast_base (< v4.1)
inline constexpr uint32_t kOffWrscEn          = 0x21f20u; // broadcast_base (>= v2.0)
inline constexpr uint32_t kOffWrscCacheableEn = 0x21f2cu; // broadcast_base (>= v2.1)

inline constexpr uint32_t kOffInPageActCtrl = 0x000u; // TRP_ACT_CTRLn (RW only when mode > 0)
inline constexpr uint32_t kOffInPageStatus  = 0x004u; // TRP_STATUSn (RO)
// TRP_ACT_CLEARn (+0x008) is v4.1+ only and is intentionally never touched on SC8280XP v2.1.

inline constexpr uint32_t kActCtrlTrig           = 1u << 0; // ACT_CTRL_ACT_TRIG
inline constexpr uint32_t kActCtrlOpcodeActivate = 1u << 1; // ACT_CTRL_OPCODE_ACTIVATE << 1
inline constexpr uint32_t kStatusActivate        = 1u << 0; // ACTIVATE
inline constexpr uint32_t kStatusDeactivate      = 1u << 1; // DEACTIVATE
inline constexpr uint32_t kPollMaxUs             = 200u;    // 2x Linux LLCC_STATUS_READ_DELAY (100 us)

inline constexpr uint32_t kVersion2_0    = 0x02000000u;
inline constexpr uint32_t kVersion2_1    = 0x02010000u;
inline constexpr uint32_t kVersion4_1    = 0x04010000u;
inline constexpr uint8_t  kExpectedBanks = 8u;

inline constexpr uint32_t kPageHwInfo  = kLlccBcastBasePa + (kOffCommonHwInfo & ~(kPageBytes - 1u));
inline constexpr uint32_t kPageStatus0 = kLlcc0BasePa + (kOffCommonStatus0 & ~(kPageBytes - 1u));
inline constexpr uint32_t kPageAttrs   = kLlccBcastBasePa + (kOffTrpAttrBase & ~(kPageBytes - 1u));

inline constexpr uint32_t slicePagePa(uint8_t sid) {
    return kLlccBcastBasePa + uint32_t(sid) * kPageBytes;
}
inline constexpr uint32_t sliceAttr0PageOff(uint8_t sid) { return uint32_t(sid) * 8u; }
inline constexpr uint32_t sliceAttr1PageOff(uint8_t sid) { return uint32_t(sid) * 8u + 4u; }

static_assert(kPageHwInfo == 0x09630000u, "HW_INFO lives on llcc_broadcast_base");
static_assert(kPageStatus0 == 0x09230000u, "COMMON_STATUS0 lives on llcc0_base");
static_assert(kPageAttrs == 0x09621000u, "ATTR0/1 and global bitmasks share page 0x09621000");

// Exact sc8280xp_data[] entries from gaokun3-linux drivers/soc/qcom/llcc-qcom.c:2051-2201.
struct SliceConfig {
    uint8_t  sid;
    uint8_t  minStage;         // 1 = CPU/MMU activate_on_init, 2 = +GPU, 3 = +DISP/CMPT
    uint16_t maxCapKiB;        // KiB (sc8280xp_data.max_cap)
    uint8_t  priority;         // [6:4]
    uint8_t  cacheMode;        // [1:0] (0 = normal cache)
    uint8_t  probeTargetWays;  // [2]   (0 = probe all ways for cross-SCID coherence)
    uint16_t bonusWays;        // ATTR0[31:16]
    uint16_t resWays;          // ATTR0[15:0]
    bool     fixedSize;        // [3]
    bool     disCapAlloc;      // DIS_CAP_ALLOC bit
    bool     retainOnPc;       // PCB_ACT bit
    bool     writeScidEn;      // WRSC_EN bit
    bool     writeScidCache;   // WRSC_CACHEABLE_EN bit
};

inline constexpr size_t kSliceCount = 8u;
inline constexpr SliceConfig kSliceConfigs[kSliceCount] = {
    // Stage 1: exact Linux sc8280xp_data[] activate_on_init=true CPU/MMU slices.
    {kScidCpuss,   kModeCpuMmu,   6144u, 1u, 0u, 0u, 0x0fffu, 0u, true, false, true,  false, false},
    {kScidCpuHtw,  kModeCpuMmu,    512u, 1u, 0u, 0u, 0x0fffu, 0u, true, false, false, false, false},
    // Stage 3: CMPT (activate_on_init=false, res_ways=0 shared bonus pool).
    {kScidCmpt,    kModeDispCmpt, 6144u, 1u, 0u, 0u, 0x0fffu, 0u, true, false, false, false, false},
    // Stage 2: GPU slices (activated by a6xx_llc_activate on Linux).
    {kScidGpuHtw,  kModeGpuGbif,  1024u, 1u, 0u, 0u, 0x0fffu, 0u, true, false, true,  false, false},
    {kScidGpu,     kModeGpuGbif,  4096u, 1u, 0u, 0u, 0x0fffu, 0u, true, false, true,  true,  false},
    // Stage 1 (continued): MMUHWT.
    {kScidMmuHwt,  kModeCpuMmu,   1024u, 1u, 0u, 0u, 0x0fffu, 0u, true, false, false, false, false},
    // Stage 3: DISP (activate_on_init=false, res_ways=0 shared bonus pool).
    {kScidDisp,    kModeDispCmpt, 6144u, 1u, 0u, 0u, 0x0fffu, 0u, true, false, true,  false, false},
    // Stage 1 (continued): WRCACHE.
    {kScidWrCache, kModeCpuMmu,   1024u, 1u, 0u, 0u, 0x0fffu, 0u, true, false, false, false, false},
};

// Exact llcc-qcom.c v2.1 ATTR0 / ATTR1 bit encodings.
inline constexpr uint32_t encodeAttr0(const SliceConfig &c) {
    return (uint32_t(c.bonusWays) << 16) | uint32_t(c.resWays);
}

inline constexpr uint32_t encodeAttr1(const SliceConfig &c, uint8_t numBanks) {
    // llcc-qcom.c: max_cap_cacheline = (MAX_CAP_TO_BYTES(max_cap) / num_banks) >> 6.
    const uint32_t linesPerBank =
        numBanks ? uint32_t((uint64_t(c.maxCapKiB) * 1024ULL / numBanks) >> 6) : 0u;
    return uint32_t(c.cacheMode & 3u) |
           (uint32_t(c.probeTargetWays & 1u) << 2) |
           (uint32_t(c.fixedSize ? 1u : 0u) << 3) |
           (uint32_t(c.priority & 7u) << 4) |
           ((linesPerBank & 0xffffu) << 16);
}

inline constexpr uint32_t sliceCapKiB(uint32_t attr1, uint8_t numBanks) {
    return uint32_t((uint64_t(attr1 >> 16) * uint64_t(numBanks)) >> 4);
}

inline constexpr bool isSliceActiveStatus(uint32_t status) {
    return status != 0xffffffffu &&
           (status & (kStatusActivate | kStatusDeactivate)) == kStatusActivate;
}

inline constexpr bool isSliceDeactivatedStatus(uint32_t status) {
    return status != 0xffffffffu &&
           (status & (kStatusActivate | kStatusDeactivate)) == kStatusDeactivate;
}

static_assert(encodeAttr0(kSliceConfigs[0]) == 0x0fff0000u, "CPUSS ATTR0");
static_assert(encodeAttr1(kSliceConfigs[0], 8u) == 0x30000018u, "CPUSS ATTR1 (6144 KiB / 8 banks)");
static_assert(encodeAttr1(kSliceConfigs[1], 8u) == 0x04000018u, "CPUHWT ATTR1 (512 KiB / 8 banks)");
static_assert(encodeAttr1(kSliceConfigs[3], 8u) == 0x08000018u, "GPUHTW ATTR1 (1024 KiB / 8 banks)");
static_assert(encodeAttr1(kSliceConfigs[4], 8u) == 0x20000018u, "GPU ATTR1 (4096 KiB / 8 banks)");
static_assert(sliceCapKiB(encodeAttr1(kSliceConfigs[0], 8u), 8u) == 6144u, "CPUSS cap round-trip");
static_assert(sliceCapKiB(encodeAttr1(kSliceConfigs[1], 8u), 8u) == 512u,  "CPUHWT cap round-trip");
static_assert(sliceCapKiB(encodeAttr1(kSliceConfigs[4], 8u), 8u) == 4096u, "GPU cap round-trip");
static_assert(sliceAttr1PageOff(kScidWrCache) < (kOffDisCapAlloc & (kPageBytes - 1u)),
              "all slice ATTR0/1 fit before DIS_CAP_ALLOC on page 0x09621000");

// Defense-in-depth page & offset whitelists (RO + stage-gated RW; zero EDAC / ACT_CLEAR).
inline constexpr bool isAllowedLlccRoPage(uint32_t pagePa) {
    if (pagePa == kPageHwInfo || pagePa == kPageStatus0 || pagePa == kPageAttrs)
        return true;
    for (size_t i = 0; i < kSliceCount; ++i) {
        if (pagePa == slicePagePa(kSliceConfigs[i].sid))
            return true;
    }
    return false;
}

inline constexpr bool isAllowedLlccRoOffset(uint32_t pagePa, uint32_t offInPage) {
    if ((offInPage & 3u) != 0u || offInPage >= kPageBytes)
        return false;
    if (pagePa == kPageHwInfo)
        return offInPage == (kOffCommonHwInfo & (kPageBytes - 1u));
    if (pagePa == kPageStatus0)
        return offInPage == (kOffCommonStatus0 & (kPageBytes - 1u));
    if (pagePa == kPageAttrs) {
        if (offInPage == (kOffDisCapAlloc & (kPageBytes - 1u)) ||
            offInPage == (kOffPcbAct & (kPageBytes - 1u)) ||
            offInPage == (kOffWrscEn & (kPageBytes - 1u)) ||
            offInPage == (kOffWrscCacheableEn & (kPageBytes - 1u)))
            return true;
        for (size_t i = 0; i < kSliceCount; ++i) {
            if (offInPage == sliceAttr0PageOff(kSliceConfigs[i].sid) ||
                offInPage == sliceAttr1PageOff(kSliceConfigs[i].sid))
                return true;
        }
        return false;
    }
    for (size_t i = 0; i < kSliceCount; ++i) {
        if (pagePa == slicePagePa(kSliceConfigs[i].sid))
            return offInPage == kOffInPageStatus;
    }
    return false;
}

inline constexpr bool isAllowedLlccRwPage(uint8_t mode, uint32_t pagePa) {
    if (mode == kModeOff || mode > kModeDispCmpt)
        return false;
    if (pagePa == kPageAttrs)
        return true;
    for (size_t i = 0; i < kSliceCount; ++i) {
        if (kSliceConfigs[i].minStage <= mode && pagePa == slicePagePa(kSliceConfigs[i].sid))
            return true;
    }
    return false;
}

inline constexpr bool isAllowedLlccRwWriteOffset(uint8_t mode, uint32_t pagePa, uint32_t offInPage) {
    if (mode == kModeOff || mode > kModeDispCmpt || (offInPage & 3u) != 0u || offInPage >= kPageBytes)
        return false;
    if (pagePa == kPageAttrs) {
        if (offInPage == (kOffDisCapAlloc & (kPageBytes - 1u)) ||
            offInPage == (kOffPcbAct & (kPageBytes - 1u)) ||
            offInPage == (kOffWrscEn & (kPageBytes - 1u)) ||
            offInPage == (kOffWrscCacheableEn & (kPageBytes - 1u)))
            return true;
        for (size_t i = 0; i < kSliceCount; ++i) {
            if (kSliceConfigs[i].minStage <= mode &&
                (offInPage == sliceAttr0PageOff(kSliceConfigs[i].sid) ||
                 offInPage == sliceAttr1PageOff(kSliceConfigs[i].sid)))
                return true;
        }
        return false;
    }
    for (size_t i = 0; i < kSliceCount; ++i) {
        if (kSliceConfigs[i].minStage <= mode && pagePa == slicePagePa(kSliceConfigs[i].sid))
            return offInPage == kOffInPageActCtrl;
    }
    return false;
}

inline constexpr bool isAllowedGpuWriteReg(uint32_t reg) {
    return reg == kRegGbifScacheCntl0 || reg == kRegGbifScacheCntl1;
}

struct DecodedCntl0 {
    uint8_t ucheScid;
    bool    en;
    bool    matchesA690;
};

struct DecodedCntl1 {
    uint8_t clientScid[5];
    uint8_t htwBits;
    bool    allClientsMatchA690;
};

inline constexpr DecodedCntl0 decodeCntl0(uint32_t raw) {
    const uint8_t scid = uint8_t((raw >> 10) & 0x1fu);
    const bool en = ((raw >> 8) & 1u) != 0u;
    return {scid, en, (raw & kCntl0Mask) == kCntl0Expected};
}

inline constexpr DecodedCntl1 decodeCntl1(uint32_t raw) {
    DecodedCntl1 d{};
    bool match = true;
    for (unsigned i = 0; i < 5u; ++i) {
        d.clientScid[i] = uint8_t((raw >> (i * 5u)) & 0x1fu);
        if (d.clientScid[i] != kScidGpu)
            match = false;
    }
    d.htwBits = uint8_t((raw >> 25) & 0x1fu);
    d.allClientsMatchA690 = match && ((raw & kCntl1Mask) == kCntl1Expected);
    return d;
}

enum class FailStep : uint8_t {
    None        = 0,
    HwInfo      = 1,
    Status0     = 2,
    PreRead     = 3,
    Attr1Write  = 4,
    Attr1Verify = 5,
    Attr0Write  = 6,
    Attr0Verify = 7,
    BitRmw      = 8,
    BitVerify   = 9,
    ActTrig     = 10,
    ActTimeout  = 11,
    PostRead    = 12,
    PostVerify  = 13,
    PreStatus   = 14,
};

struct LlccGlobalRegs {
    uint32_t disCapAlloc;
    uint32_t pcbAct;
    bool     hasWrsc;
    uint32_t wrscEn;
    bool     hasWrscCacheable;
    uint32_t wrscCacheableEn;
};

struct SliceState {
    uint8_t  sid;
    uint32_t preStatus;
    uint32_t postStatus;
    uint32_t postAttr0;
    uint32_t postAttr1;
};

struct LlccState {
    bool           attempted;
    bool           accessible;
    bool           mapErr;
    uint32_t       hwInfo;
    uint32_t       status0;
    uint8_t        numBanks;
    LlccGlobalRegs preGlobals;
    LlccGlobalRegs postGlobals;
    uint32_t       activeMask; // bit(sid) for slices verified ACTIVE
    uint32_t       keptMask;   // bit(sid) for slices already active before init
    uint32_t       errCount;
    FailStep       failStep;
    uint8_t        failSid;
    uint32_t       failReg;
    uint32_t       failGot;
    uint32_t       failWant;
    SliceState     slices[kSliceCount];
};

struct GpuGbifState {
    bool     valid;
    bool     ioErr;
    bool     written;
    bool     skippedNoSlice;
    bool     verifyOk;
    bool     postKnown;
    bool     partialWrite;
    bool     rollbackAttempted;
    bool     rollbackOk;
    uint32_t preCntl0;
    uint32_t preCntl1;
    uint32_t postCntl0;
    uint32_t postCntl1;
    uint32_t ucheGx;
};

inline constexpr bool isSliceVerifiedActive(const LlccState &st, uint8_t sid) {
    if (!st.accessible || st.mapErr || st.errCount != 0u)
        return false;
    if ((st.activeMask & (1u << sid)) == 0u)
        return false;
    for (size_t i = 0; i < kSliceCount; ++i) {
        if (st.slices[i].sid == sid)
            return isSliceActiveStatus(st.slices[i].postStatus);
    }
    return false;
}

struct GpuIfpcSample {
    bool     valid;
    bool     ioErr;
    uint32_t cntl0;
    uint32_t cntl1;
    uint32_t ucheGx;
    uint32_t gxOffAtSample;
};

struct Snapshot {
    uint8_t       mode;
    LlccState     llcc;
    GpuGbifState  gpu;
    GpuIfpcSample ifpc;
};

using LlccReadRoFn  = bool (*)(void *cookie, uint32_t pagePa, uint32_t offInPage, uint32_t *val);
using LlccWriteRwFn = bool (*)(void *cookie, uint8_t mode, uint32_t pagePa, uint32_t offInPage, uint32_t val);
using LlccDelayUsFn = void (*)(void *cookie, uint32_t us);

struct LlccIo {
    void         *cookie;
    LlccReadRoFn  readRo;
    LlccWriteRwFn writeRw;
    LlccDelayUsFn delayUs;
};

using GpuReadFn  = int (*)(void *cookie, uint32_t reg, uint32_t *value);
using GpuWriteFn = int (*)(void *cookie, uint32_t reg, uint32_t value);

struct GpuIo {
    void      *cookie;
    GpuReadFn  read32;
    GpuWriteFn write32;
};

namespace detail {

inline void recordFail(LlccState &out, FailStep step, uint8_t sid,
                       uint32_t reg, uint32_t got, uint32_t want) {
    if (out.errCount == 0u) {
        out.failStep = step;
        out.failSid  = sid;
        out.failReg  = reg;
        out.failGot  = got;
        out.failWant = want;
    }
    ++out.errCount;
}

inline bool readGlobalsRo(const LlccIo &io, uint32_t hwInfo, LlccGlobalRegs &g) {
    g = {};
    if (!io.readRo(io.cookie, kPageAttrs, kOffDisCapAlloc & (kPageBytes - 1u), &g.disCapAlloc) ||
        !io.readRo(io.cookie, kPageAttrs, kOffPcbAct & (kPageBytes - 1u), &g.pcbAct))
        return false;
    if (hwInfo >= kVersion2_0) {
        if (!io.readRo(io.cookie, kPageAttrs, kOffWrscEn & (kPageBytes - 1u), &g.wrscEn))
            return false;
        g.hasWrsc = true;
    }
    if (hwInfo >= kVersion2_1) {
        if (!io.readRo(io.cookie, kPageAttrs, kOffWrscCacheableEn & (kPageBytes - 1u), &g.wrscCacheableEn))
            return false;
        g.hasWrscCacheable = true;
    }
    return true;
}

inline bool rmwGlobalBit(uint8_t mode, const LlccIo &io, LlccState &out,
                         uint8_t sid, uint32_t regOff, bool setBit) {
    const uint32_t pageOff = regOff & (kPageBytes - 1u);
    const uint32_t bit = 1u << sid;
    uint32_t cur = 0u;
    if (!io.readRo(io.cookie, kPageAttrs, pageOff, &cur)) {
        recordFail(out, FailStep::BitRmw, sid, regOff, 0xffffffffu, setBit ? bit : 0u);
        return false;
    }
    const uint32_t want = setBit ? (cur | bit) : (cur & ~bit);
    if (want == cur)
        return true; // regmap_update_bits skips redundant writes
    if (!io.writeRw(io.cookie, mode, kPageAttrs, pageOff, want)) {
        recordFail(out, FailStep::BitRmw, sid, regOff, cur, want);
        return false;
    }
    uint32_t rb = 0u;
    if (!io.readRo(io.cookie, kPageAttrs, pageOff, &rb) || (rb & bit) != (want & bit)) {
        recordFail(out, FailStep::BitVerify, sid, regOff, rb, want);
        return false;
    }
    return true;
}

inline bool programAndActivateSlice(uint8_t mode, const LlccIo &io,
                                    const SliceConfig &c, LlccState &out,
                                    uint32_t preStatus) {
    const uint32_t bit = 1u << c.sid;
    if (isSliceActiveStatus(preStatus)) {
        out.activeMask |= bit;
        out.keptMask   |= bit;
        return true;
    }
    if (!isSliceDeactivatedStatus(preStatus)) {
        recordFail(out, FailStep::PreStatus, c.sid,
                   uint32_t(c.sid) * kPageBytes + kOffInPageStatus,
                   preStatus, kStatusDeactivate);
        return false;
    }

    // 1. Write ATTR1_CFGn(sid) and verify exact readback.
    const uint32_t attr1Off = sliceAttr1PageOff(c.sid);
    const uint32_t attr1Val = encodeAttr1(c, out.numBanks);
    if (!io.writeRw(io.cookie, mode, kPageAttrs, attr1Off, attr1Val)) {
        recordFail(out, FailStep::Attr1Write, c.sid, kOffTrpAttrBase + attr1Off, 0u, attr1Val);
        return false;
    }
    uint32_t rb = 0u;
    if (!io.readRo(io.cookie, kPageAttrs, attr1Off, &rb) || rb != attr1Val) {
        recordFail(out, FailStep::Attr1Verify, c.sid, kOffTrpAttrBase + attr1Off, rb, attr1Val);
        return false;
    }

    // 2. Write ATTR0_CFGn(sid) and verify exact readback.
    const uint32_t attr0Off = sliceAttr0PageOff(c.sid);
    const uint32_t attr0Val = encodeAttr0(c);
    if (!io.writeRw(io.cookie, mode, kPageAttrs, attr0Off, attr0Val)) {
        recordFail(out, FailStep::Attr0Write, c.sid, kOffTrpAttrBase + attr0Off, 0u, attr0Val);
        return false;
    }
    if (!io.readRo(io.cookie, kPageAttrs, attr0Off, &rb) || rb != attr0Val) {
        recordFail(out, FailStep::Attr0Verify, c.sid, kOffTrpAttrBase + attr0Off, rb, attr0Val);
        return false;
    }

    // 3. Per-SCID bit updates (matching llcc-qcom.c _qcom_llcc_cfg_program for v2.1).
    if (!rmwGlobalBit(mode, io, out, c.sid, kOffDisCapAlloc, c.disCapAlloc))
        return false;
    if (!rmwGlobalBit(mode, io, out, c.sid, kOffPcbAct, c.retainOnPc))
        return false;
    if (out.hwInfo >= kVersion2_0 &&
        !rmwGlobalBit(mode, io, out, c.sid, kOffWrscEn, c.writeScidEn))
        return false;
    if (out.hwInfo >= kVersion2_1 &&
        !rmwGlobalBit(mode, io, out, c.sid, kOffWrscCacheableEn, c.writeScidCache))
        return false;

    // 4. llcc_update_act_ctrl (v2.1): write ACTIVATE|TRIG (0x3), clear TRIG (0x2),
    //    then poll TRP_STATUSn until DEACTIVATE clears and ACTIVATE sets.
    const uint32_t page = slicePagePa(c.sid);
    if (!io.writeRw(io.cookie, mode, page, kOffInPageActCtrl, kActCtrlOpcodeActivate | kActCtrlTrig) ||
        !io.writeRw(io.cookie, mode, page, kOffInPageActCtrl, kActCtrlOpcodeActivate)) {
        recordFail(out, FailStep::ActTrig, c.sid, uint32_t(c.sid) * kPageBytes, 0u,
                   kActCtrlOpcodeActivate | kActCtrlTrig);
        return false;
    }

    uint32_t st = 0xffffffffu;
    for (uint32_t us = 0u; ; ++us) {
        if (!io.readRo(io.cookie, page, kOffInPageStatus, &st)) {
            recordFail(out, FailStep::ActTimeout, c.sid, uint32_t(c.sid) * kPageBytes + kOffInPageStatus,
                       0xffffffffu, kStatusActivate);
            return false;
        }
        if (isSliceActiveStatus(st)) {
            out.activeMask |= bit;
            return true;
        }
        if (us >= kPollMaxUs) {
            recordFail(out, FailStep::ActTimeout, c.sid, uint32_t(c.sid) * kPageBytes + kOffInPageStatus,
                       st, kStatusActivate);
            return false;
        }
        if (io.delayUs)
            io.delayUs(io.cookie, 1u);
    }
}

} // namespace detail

inline bool activateLlcc(uint8_t mode, const LlccIo &io, LlccState &out) {
    out = {};
    for (size_t i = 0; i < kSliceCount; ++i)
        out.slices[i].sid = kSliceConfigs[i].sid;
    if (mode == kModeOff || mode > kModeDispCmpt)
        return true; // Default off: zero MMIO reads or writes.

    out.attempted = true;
    if (!io.readRo || !io.writeRw) {
        out.mapErr = true;
        detail::recordFail(out, FailStep::HwInfo, 0u, kOffCommonHwInfo, 0u, kVersion2_1);
        return false;
    }

    // 1. Read-only hardware identity & bank count pre-check (zero writes before this passes).
    if (!io.readRo(io.cookie, kPageHwInfo, kOffCommonHwInfo & (kPageBytes - 1u), &out.hwInfo)) {
        out.mapErr = true;
        detail::recordFail(out, FailStep::HwInfo, 0u, kOffCommonHwInfo, 0xffffffffu, kVersion2_1);
        return false;
    }
    if (out.hwInfo < kVersion2_0 || out.hwInfo >= kVersion4_1 || out.hwInfo == 0xffffffffu) {
        out.accessible = false;
        detail::recordFail(out, FailStep::HwInfo, 0u, kOffCommonHwInfo, out.hwInfo, kVersion2_1);
        return false;
    }

    if (!io.readRo(io.cookie, kPageStatus0, kOffCommonStatus0 & (kPageBytes - 1u), &out.status0)) {
        out.mapErr = true;
        detail::recordFail(out, FailStep::Status0, 0u, kOffCommonStatus0, 0xffffffffu, kExpectedBanks);
        return false;
    }
    out.numBanks = uint8_t((out.status0 >> 28) & 0xfu);
    if (out.numBanks != kExpectedBanks) {
        out.accessible = false;
        detail::recordFail(out, FailStep::Status0, 0u, kOffCommonStatus0, out.status0, kExpectedBanks);
        return false;
    }
    out.accessible = true;

    // 2. Capture read-only pre-activation globals & TRP_STATUSn for all tracked slices.
    if (!detail::readGlobalsRo(io, out.hwInfo, out.preGlobals)) {
        out.mapErr = true;
        detail::recordFail(out, FailStep::PreRead, 0u, kOffDisCapAlloc, 0xffffffffu, 0u);
        return false;
    }
    for (size_t i = 0; i < kSliceCount; ++i) {
        const uint8_t sid = kSliceConfigs[i].sid;
        if (!io.readRo(io.cookie, slicePagePa(sid), kOffInPageStatus, &out.slices[i].preStatus)) {
            out.mapErr = true;
            detail::recordFail(out, FailStep::PreRead, sid,
                               uint32_t(sid) * kPageBytes + kOffInPageStatus, 0xffffffffu, 0u);
            return false;
        }
    }

    // 2b. Validate initial TRP_STATUSn low 2 bits for ALL stage-eligible slices BEFORE any write.
    //     Only explicit ACTIVE (0x1) or DEACTIVATED (0x2) is accepted (never applied to PCB_ACT).
    bool failed = false;
    for (uint8_t stage = kModeCpuMmu; stage <= mode && !failed; ++stage) {
        for (size_t i = 0; i < kSliceCount; ++i) {
            if (kSliceConfigs[i].minStage != stage)
                continue;
            const uint8_t sid = kSliceConfigs[i].sid;
            uint32_t st = out.slices[i].preStatus;
            if (isSliceActiveStatus(st) || isSliceDeactivatedStatus(st))
                continue;
            if (st == 0xffffffffu) {
                detail::recordFail(out, FailStep::PreStatus, sid,
                                   uint32_t(sid) * kPageBytes + kOffInPageStatus,
                                   st, kStatusDeactivate);
                failed = true;
                break;
            }
            // Transient ambiguous low bits (0x0 or 0x3): bounded-poll until settled.
            bool settled = false;
            const uint32_t page = slicePagePa(sid);
            for (uint32_t us = 0u; us < kPollMaxUs; ++us) {
                if (io.delayUs)
                    io.delayUs(io.cookie, 1u);
                if (!io.readRo(io.cookie, page, kOffInPageStatus, &st)) {
                    out.mapErr = true;
                    st = 0xffffffffu;
                    break;
                }
                if (isSliceActiveStatus(st) || isSliceDeactivatedStatus(st)) {
                    out.slices[i].preStatus = st;
                    settled = true;
                    break;
                }
                if (st == 0xffffffffu)
                    break;
            }
            if (!settled) {
                detail::recordFail(out, FailStep::PreStatus, sid,
                                   uint32_t(sid) * kPageBytes + kOffInPageStatus,
                                   st, kStatusDeactivate);
                failed = true;
                break;
            }
        }
    }

    // 3. Program and activate stage-eligible slices in strict stage order (1 -> 2 -> 3);
    //    fail fast on first hardware error.
    for (uint8_t stage = kModeCpuMmu; stage <= mode && !failed; ++stage) {
        for (size_t i = 0; i < kSliceCount; ++i) {
            if (kSliceConfigs[i].minStage != stage)
                continue;
            if (!detail::programAndActivateSlice(mode, io, kSliceConfigs[i], out, out.slices[i].preStatus)) {
                failed = true;
                break;
            }
        }
    }

    // 4. Read-only post-activation snapshot of globals + every tracked slice's status & ATTR0/1,
    //    re-verifying that every selected/active slice still reports ACTIVE in final postStatus.
    if (!detail::readGlobalsRo(io, out.hwInfo, out.postGlobals)) {
        out.mapErr = true;
        detail::recordFail(out, FailStep::PostRead, 0u, kOffDisCapAlloc, 0xffffffffu, 0u);
        return false;
    }
    for (size_t i = 0; i < kSliceCount; ++i) {
        const uint8_t sid = kSliceConfigs[i].sid;
        if (!io.readRo(io.cookie, slicePagePa(sid), kOffInPageStatus, &out.slices[i].postStatus) ||
            !io.readRo(io.cookie, kPageAttrs, sliceAttr0PageOff(sid), &out.slices[i].postAttr0) ||
            !io.readRo(io.cookie, kPageAttrs, sliceAttr1PageOff(sid), &out.slices[i].postAttr1)) {
            out.mapErr = true;
            detail::recordFail(out, FailStep::PostRead, sid,
                               uint32_t(sid) * kPageBytes + kOffInPageStatus, 0xffffffffu, 0u);
            return false;
        }
        const uint32_t bit = 1u << sid;
        const bool wasActive = (out.activeMask & bit) != 0u;
        if (!isSliceActiveStatus(out.slices[i].postStatus)) {
            out.activeMask &= ~bit;
            if (wasActive || (!failed && kSliceConfigs[i].minStage <= mode)) {
                detail::recordFail(out, FailStep::PostVerify, sid,
                                   uint32_t(sid) * kPageBytes + kOffInPageStatus,
                                   out.slices[i].postStatus, kStatusActivate);
            }
        }
    }
    return out.errCount == 0u;
}

inline bool configureGpuGbif(uint8_t mode, bool gpuSliceActive, const GpuIo &io, GpuGbifState &out) {
    out = {};
    if (mode == kModeOff || mode > kModeDispCmpt)
        return true;
    if (!io.read32) {
        out.ioErr = true;
        return false;
    }
    if (io.read32(io.cookie, kRegGbifScacheCntl0, &out.preCntl0) ||
        io.read32(io.cookie, kRegGbifScacheCntl1, &out.preCntl1) ||
        io.read32(io.cookie, kRegUcheGbifGxConfig, &out.ucheGx)) {
        out.ioErr = true;
        return false;
    }
    out.valid     = true;
    out.postCntl0 = out.preCntl0;
    out.postCntl1 = out.preCntl1;
    out.postKnown = true;

    if (mode < kModeGpuGbif) {
        out.verifyOk = true; // Stage 1: GPU GBIF strictly read-only.
        return true;
    }
    if (!gpuSliceActive) {
        out.skippedNoSlice = true; // Fail closed: never route GPU to an inactive SCID 12.
        return false;
    }
    if (!io.write32) {
        out.ioErr = true;
        return false;
    }

    auto readbackPost = [&]() -> bool {
        uint32_t r0 = 0u, r1 = 0u;
        if (io.read32(io.cookie, kRegGbifScacheCntl0, &r0) == 0 &&
            io.read32(io.cookie, kRegGbifScacheCntl1, &r1) == 0) {
            out.postCntl0 = r0;
            out.postCntl1 = r1;
            out.postKnown = true;
            return true;
        }
        out.postCntl0 = 0u;
        out.postCntl1 = 0u;
        out.postKnown = false;
        return false;
    };

    // A callback can fail after a posted write, or a register can take only
    // some fields. Restore every attempted mask from a fresh read, in reverse
    // order. Do not touch the other clients' fields or write on a failed read.
    auto restore = [&](uint32_t reg, uint32_t mask, uint32_t before) -> bool {
        uint32_t current = 0u;
        if (io.read32(io.cookie, reg, &current) != 0) {
            out.ioErr = true;
            return false;
        }
        const uint32_t value = (current & ~mask) | (before & mask);
        if (value == current) return true;
        out.partialWrite = true;
        out.written = true;
        if (io.write32(io.cookie, reg, value) == 0) return true;
        out.ioErr = true;
        return false;
    };
    auto rollback = [&](bool triedCntl1) {
        out.rollbackAttempted = true;
        const bool rb1 = !triedCntl1 || restore(kRegGbifScacheCntl1, kCntl1Mask, out.preCntl1);
        const bool rb0 = restore(kRegGbifScacheCntl0, kCntl0Mask, out.preCntl0);
        if (!readbackPost()) out.ioErr = true;
        out.rollbackOk = rb0 && rb1 && out.postKnown &&
                         ((out.postCntl0 ^ out.preCntl0) & kCntl0Mask) == 0u &&
                         (!triedCntl1 || ((out.postCntl1 ^ out.preCntl1) & kCntl1Mask) == 0u);
        return false;
    };

    // Exact Linux a6xx_llc_activate() for A690 (ADRENO_6XX_GEN4 + have_mmu500 == true):
    //   CNTL0: rmw(0x00007d00, 0x00003100)
    //   CNTL1: rmw(0x01ffffff, 0x00c6318c) -- strictly preserves bits [31:25] (including HTW [29:25])
    const uint32_t want0 = (out.preCntl0 & ~kCntl0Mask) | kCntl0Expected;
    const uint32_t want1 = (out.preCntl1 & ~kCntl1Mask) | kCntl1Expected;
    out.postCntl0 = 0u;
    out.postCntl1 = 0u;
    out.postKnown = false;
    if (io.write32(io.cookie, kRegGbifScacheCntl0, want0) != 0) {
        out.ioErr = true;
        return rollback(false);
    }
    out.written = true;
    if (io.write32(io.cookie, kRegGbifScacheCntl1, want1) != 0) {
        out.ioErr = true;
        out.partialWrite = true;
        return rollback(true);
    }
    if (!readbackPost()) {
        out.ioErr = true;
        // A transient read failure must not strand a new route. If the bus
        // is still unavailable, report unknown without attempting more writes.
        if (!readbackPost()) return false;
    } else if (out.postCntl0 == want0 && out.postCntl1 == want1) {
        out.verifyOk = true;
        return true;
    }
    return rollback(true);
}

inline bool sampleGpuPostIfpc(GpuReadFn read32, void *cookie, uint32_t gxOff, GpuIfpcSample &out) {
    out = {};
    out.gxOffAtSample = gxOff;
    if (!read32) {
        out.ioErr = true;
        return false;
    }
    uint32_t c0 = 0xffffffffu, c1 = 0xffffffffu, gx = 0xffffffffu;
    if (read32(cookie, kRegGbifScacheCntl0, &c0) ||
        read32(cookie, kRegGbifScacheCntl1, &c1) ||
        read32(cookie, kRegUcheGbifGxConfig, &gx)) {
        out.ioErr = true;
        return false;
    }
    out.valid  = true;
    out.cntl0  = c0;
    out.cntl1  = c1;
    out.ucheGx = gx;
    return true;
}

inline constexpr size_t kFormatBufBytes = 1024u;

inline int formatStatus(char *out, size_t cap, const Snapshot &s) {
    if (!out || cap < 64u) return 0;
    if (s.mode == kModeOff) {
        const int n = snprintf(out, cap,
                               "mode=0 (off; set gk-llcc=1 for CPU/MMU, =2 +GPU/GBIF, =3 +DISP/CMPT)");
        return (n > 0 && size_t(n) < cap) ? (n + 1) : 0;
    }

    size_t pos = 0u;
    auto append = [&](int n) -> bool {
        if (n < 0) return false;
        if (size_t(n) >= cap - pos) {
            pos = cap - 1u;
            return false;
        }
        pos += size_t(n);
        return true;
    };

    if (!append(snprintf(out + pos, cap - pos, "mode=%u", unsigned(s.mode)))) return 0;

    const LlccState &l = s.llcc;
    if (!l.attempted) {
        if (!append(snprintf(out + pos, cap - pos, " llcc=pending"))) return 0;
    } else if (!l.accessible) {
        if (!append(snprintf(out + pos, cap - pos, " llcc=inaccessible(hw=0x%x st0=0x%x banks=%u err=%u)",
                             l.hwInfo, l.status0, unsigned(l.numBanks), l.errCount)))
            return 0;
    } else if (l.mapErr) {
        if (!append(snprintf(out + pos, cap - pos, " llcc=maperr(hw=0x%x st0=0x%x step=%u sid=%u)",
                             l.hwInfo, l.status0, unsigned(l.failStep), unsigned(l.failSid))))
            return 0;
    } else {
        if (!append(snprintf(out + pos, cap - pos,
                             " llcc=%s(hw=0x%x st0=0x%x banks=%u"
                             " pre:dis=0x%x,pcb=0x%x,wrsc=0x%x,wrscc=0x%x"
                             " post:dis=0x%x,pcb=0x%x,wrsc=0x%x,wrscc=0x%x"
                             " act=0x%x err=%u)",
                             l.errCount == 0u ? "ok" : "err",
                             l.hwInfo, l.status0, unsigned(l.numBanks),
                             l.preGlobals.disCapAlloc, l.preGlobals.pcbAct,
                             l.preGlobals.wrscEn, l.preGlobals.wrscCacheableEn,
                             l.postGlobals.disCapAlloc, l.postGlobals.pcbAct,
                             l.postGlobals.wrscEn, l.postGlobals.wrscCacheableEn,
                             l.activeMask, l.errCount)))
            return 0;
        if (l.errCount != 0u) {
            if (!append(snprintf(out + pos, cap - pos,
                                 " fail(step=%u sid=%u reg=0x%x got=0x%x want=0x%x)",
                                 unsigned(l.failStep), unsigned(l.failSid),
                                 l.failReg, l.failGot, l.failWant)))
                return 0;
        }
        for (size_t i = 0; i < kSliceCount; ++i) {
            const SliceState &sl = l.slices[i];
            const uint32_t capKiB = sliceCapKiB(sl.postAttr1, l.numBanks);
            if (!append(snprintf(out + pos, cap - pos, " s%u=%x->%x:%x:%x(%uK)",
                                 unsigned(sl.sid), sl.preStatus, sl.postStatus,
                                 sl.postAttr0, sl.postAttr1, capKiB)))
                return 0;
        }
    }

    const GpuGbifState &g = s.gpu;
    if (g.valid) {
        const char *tag = g.skippedNoSlice ? "skip" : (g.verifyOk ? (g.written ? "ok" : "ro") : "err");
        if (g.postKnown) {
            const DecodedCntl0 d0 = decodeCntl0(g.postCntl0);
            const DecodedCntl1 d1 = decodeCntl1(g.postCntl1);
            if (g.partialWrite || g.rollbackAttempted) {
                if (!append(snprintf(out + pos, cap - pos,
                                     " gpu=%s(pre=0x%x/0x%x post=0x%x/0x%x ok=%u/%u partial=%u rb=%u uche=0x%x)",
                                     tag, g.preCntl0, g.preCntl1, g.postCntl0, g.postCntl1,
                                     unsigned(d0.matchesA690), unsigned(d1.allClientsMatchA690),
                                     unsigned(g.partialWrite), unsigned(g.rollbackOk), g.ucheGx)))
                    return 0;
            } else {
                if (!append(snprintf(out + pos, cap - pos,
                                     " gpu=%s(pre=0x%x/0x%x post=0x%x/0x%x ok=%u/%u uche=0x%x)",
                                     tag, g.preCntl0, g.preCntl1, g.postCntl0, g.postCntl1,
                                     unsigned(d0.matchesA690), unsigned(d1.allClientsMatchA690),
                                     g.ucheGx)))
                    return 0;
            }
        } else if (g.partialWrite || g.rollbackAttempted) {
            if (!append(snprintf(out + pos, cap - pos,
                                 " gpu=%s(pre=0x%x/0x%x post=unknown partial=%u rb=%u uche=0x%x)",
                                 tag, g.preCntl0, g.preCntl1,
                                 unsigned(g.partialWrite), unsigned(g.rollbackOk), g.ucheGx)))
                return 0;
        } else {
            if (!append(snprintf(out + pos, cap - pos,
                                 " gpu=%s(pre=0x%x/0x%x post=unknown uche=0x%x)",
                                 tag, g.preCntl0, g.preCntl1, g.ucheGx)))
                return 0;
        }
    } else if (g.ioErr) {
        if (!append(snprintf(out + pos, cap - pos, " gpu=err"))) return 0;
    } else {
        if (!append(snprintf(out + pos, cap - pos, " gpu=pending"))) return 0;
    }

    const GpuIfpcSample &f = s.ifpc;
    if (f.valid) {
        const bool same = g.valid && g.postKnown && f.cntl0 == g.postCntl0 && f.cntl1 == g.postCntl1;
        if (!append(snprintf(out + pos, cap - pos,
                             " ifpc=ok(gxOff=%u same=%u cntl0=0x%x cntl1=0x%x uche=0x%x)",
                             f.gxOffAtSample, unsigned(same), f.cntl0, f.cntl1, f.ucheGx)))
            return 0;
    } else if (f.ioErr) {
        if (!append(snprintf(out + pos, cap - pos, " ifpc=err(gxOff=%u)", f.gxOffAtSample)))
            return 0;
    } else {
        if (!append(snprintf(out + pos, cap - pos, " ifpc=pending"))) return 0;
    }

    return int(pos + 1u);
}

} // namespace gaokun::llcc
