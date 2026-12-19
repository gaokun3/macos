// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun::acd {

// Grounded in gaokun3/linux (dev @ fc0dc32e1):
//   - arch/arm64/boot/dts/qcom/sc8280xp.dtsi (gpu_opp_table, commits 17fe66e5f & 2cf28ed3c)
//   - drivers/gpu/drm/msm/adreno/a6xx_hfi.h & a6xx_hfi.c (HFI_FEATURE_ACD / HFI_H2F_MSG_ACD)
//
// Scope & safety contract:
//   - Pure data, HFI wire builder, and read-only telemetry verification helpers.
//   - Default disabled unless explicitly gated by `gaokun-gpu-acd=1` AND AOSS QMP
//     notification has succeeded (matches Linux a6xx_gmu_acd_probe() prerequisite).
//   - Never writes MMIO or HFI directly; caller owns HFI queue sequencing and ACKs.

constexpr uint32_t kHfiMsgCmd = 0;
constexpr uint32_t kHfiH2fMsgAcd = 7;
constexpr uint32_t kHfiH2fFeatureCtrl = 11;
constexpr uint32_t kHfiFeatureAcd = 12;

constexpr uint32_t kAcdTableVersion = 1;
constexpr uint32_t kAcdTableStride = 1;
constexpr uint32_t kMaxAcdLevels = 16;
constexpr uint32_t kMaxAcdStride = 2;

// GPU_CC ACD live status register observed on Huawei MateBook E Go (GMU 3.1.10).
// Reads 0 when ACD is inactive; reads the active corner's ACD word when engaged.
constexpr uint64_t kGpuCcAcdRegPhys = 0x03d99004ULL;

// Voltage-corner ACD values extracted from SC8280XP Windows qcdxkmbase8280.bin
// and verified on MateBook E Go in gaokun3/linux commit 2cf28ed3c.
constexpr uint32_t kAcdLowSvsOrSvs = 0x882f5ffdU;
constexpr uint32_t kAcdSvsL1ToNom = 0x882e5ffdU;
constexpr uint32_t kAcdNomL1Up = 0x882c5ffdU;

// SC8280XP GPU SMMU (0x03da0000) hardware context-fault GIC SPIs
// (corrected in gaokun3/linux commit aab37bede; excludes the 2 PMU interrupts).
constexpr uint32_t kGpuSmmuContextFaultSpis[10] = {
    680U, 681U, 682U, 683U, 684U, 685U, 686U, 687U, 688U, 703U,
};

enum VoltageCorner : uint32_t {
    CornerLowSvs = 64U,
    CornerSvs = 128U,
    CornerSvsL1 = 192U,
    CornerSvsL2 = 224U,
    CornerNom = 256U,
    CornerNomL1 = 320U,
    CornerTurbo = 384U,
    CornerTurboL1 = 416U,
};

struct OppEntry {
    uint32_t level;        // 1-based HFI perf index (level 0 is off and never requested)
    uint32_t freqKHz;      // Nominal GX frequency in kHz
    VoltageCorner corner;  // RPMh voltage corner
    uint32_t peakBwKBps;   // Full 4-byte DDR width peak bandwidth (commit 17fe66e5f)
    uint32_t acdLevel;     // qcom,opp-acd-level word (commit 2cf28ed3c)
};

constexpr size_t kSc8280xpOppCount = 8;

// Exact 8 active OPPs from sc8280xp.dtsi (indices 1..8; index 0 is off).
constexpr OppEntry kSc8280xpOpps[kSc8280xpOppCount] = {
    {1U, 270000U, CornerLowSvs, 1804000U, kAcdLowSvsOrSvs},
    {2U, 410000U, CornerSvs, 6220000U, kAcdLowSvsOrSvs},
    {3U, 500000U, CornerSvsL1, 6220000U, kAcdSvsL1ToNom},
    {4U, 547000U, CornerSvsL2, 6220000U, kAcdSvsL1ToNom},
    {5U, 606000U, CornerNom, 10944000U, kAcdSvsL1ToNom},
    {6U, 640000U, CornerNomL1, 10944000U, kAcdNomL1Up},
    {7U, 655000U, CornerTurbo, 10944000U, kAcdNomL1Up},
    {8U, 690000U, CornerTurboL1, 10944000U, kAcdNomL1Up},
};

struct __attribute__((packed)) HfiFeatureCtrlMsg {
    uint32_t header;
    uint32_t feature;
    uint32_t enable;
    uint32_t data;
};

struct __attribute__((packed)) HfiAcdTableMsg {
    uint32_t header;
    uint32_t version;
    uint32_t enable_by_level;
    uint32_t stride;
    uint32_t num_levels;
    uint32_t data[kMaxAcdLevels * kMaxAcdStride];
};

static_assert(sizeof(HfiFeatureCtrlMsg) == 16, "HfiFeatureCtrlMsg ABI size mismatch");
static_assert(sizeof(HfiAcdTableMsg) == 148, "HfiAcdTableMsg ABI size mismatch");

// Standard Adreno HFI header word:
//   bits [7:0]   = msgId
//   bits [15:8]  = size in 32-bit dwords
//   bits [19:16] = msgType (0 = HFI_MSG_CMD)
//   bits [31:20] = seqNum
constexpr uint32_t makeHfiHeader(uint32_t msgId, uint32_t sizeBytes,
                                 uint32_t seqNum, uint32_t msgType = kHfiMsgCmd) {
    return (msgId & 0xFFU) |
           (((sizeBytes / 4U) & 0xFFU) << 8) |
           ((msgType & 0xFU) << 16) |
           ((seqNum & 0xFFFU) << 20);
}

inline const OppEntry *findOppByLevel(uint32_t level) {
    if (level == 0U || level > kSc8280xpOppCount) {
        return nullptr;
    }
    return &kSc8280xpOpps[level - 1U];
}

inline const OppEntry *findOppByFreqKHz(uint32_t freqKHz) {
    for (size_t i = 0; i < kSc8280xpOppCount; ++i) {
        if (kSc8280xpOpps[i].freqKHz == freqKHz) {
            return &kSc8280xpOpps[i];
        }
    }
    return nullptr;
}

enum BuildStatus : uint32_t {
    BuildOk = 0,
    BuildDisabledByFlag = 1,
    BuildBlockedNoAossQmp = 2,
    BuildInvalidLevelRange = 3,
    BuildNullOutput = 4,
};

struct AcdPolicyConfig {
    bool bootArgEnabled;   // gaokun-gpu-acd=1 (default false)
    bool aossQmpReady;     // AOSS QMP "acd" acked (mandatory before GMU HFI)
    uint32_t maxLevel;     // Highest OPP level to enable (1..8, e.g. 6 for D39 trial cap)
};

// Builds the paired HFI_H2F_FEATURE_CTRL(HFI_FEATURE_ACD) and HFI_H2F_MSG_ACD
// payloads for levels [1 .. cfg.maxLevel]. Level 0 (off) is always skipped.
inline BuildStatus buildHfiAcdPayload(const AcdPolicyConfig &cfg,
                                      uint32_t featureSeqNum,
                                      uint32_t tableSeqNum,
                                      HfiFeatureCtrlMsg *outFeature,
                                      HfiAcdTableMsg *outTable) {
    if (!outFeature || !outTable) {
        return BuildNullOutput;
    }
    if (!cfg.bootArgEnabled) {
        return BuildDisabledByFlag;
    }
    if (!cfg.aossQmpReady) {
        return BuildBlockedNoAossQmp;
    }
    if (cfg.maxLevel == 0U || cfg.maxLevel > kSc8280xpOppCount) {
        return BuildInvalidLevelRange;
    }

    outFeature->header = makeHfiHeader(kHfiH2fFeatureCtrl, sizeof(HfiFeatureCtrlMsg), featureSeqNum);
    outFeature->feature = kHfiFeatureAcd;
    outFeature->enable = 1U;
    outFeature->data = 0U;

    outTable->header = makeHfiHeader(kHfiH2fMsgAcd, sizeof(HfiAcdTableMsg), tableSeqNum);
    outTable->version = kAcdTableVersion;
    outTable->enable_by_level = 0U;
    outTable->stride = kAcdTableStride;
    outTable->num_levels = cfg.maxLevel;
    for (size_t i = 0; i < kMaxAcdLevels * kMaxAcdStride; ++i) {
        outTable->data[i] = 0U;
    }

    for (uint32_t i = 0; i < cfg.maxLevel; ++i) {
        const OppEntry &opp = kSc8280xpOpps[i];
        outTable->enable_by_level |= (1U << opp.level);  // BIT(1)..BIT(maxLevel)
        outTable->data[i] = opp.acdLevel;
    }
    return BuildOk;
}

enum ObserveStatus : uint32_t {
    ObserveMatch = 0,
    ObserveInactiveZero = 1,
    ObserveMismatch = 2,
    ObserveInvalidLevel = 3,
};

// Pure read-only verification helper for telemetry against kGpuCcAcdRegPhys (0x03d99004).
inline ObserveStatus verifyObservedAcd(uint32_t activeLevel, uint32_t observedRegValue) {
    const OppEntry *opp = findOppByLevel(activeLevel);
    if (!opp) {
        return ObserveInvalidLevel;
    }
    if (observedRegValue == 0U) {
        return ObserveInactiveZero;
    }
    return (observedRegValue == opp->acdLevel) ? ObserveMatch : ObserveMismatch;
}

enum BwAuditStatus : uint32_t {
    BwOk = 0,
    BwLegacyQuarterBug = 1,  // Matches old pre-17fe66e5f vote (missing 4x DDR bus width)
    BwUnderProvisioned = 2,
    BwInvalidLevel = 3,
};

// Audits an interconnect peak-bandwidth vote against the 4-byte DDR width truth.
inline BwAuditStatus auditPeakBandwidthVote(uint32_t level, uint32_t votedKBps) {
    const OppEntry *opp = findOppByLevel(level);
    if (!opp) {
        return BwInvalidLevel;
    }
    if (votedKBps >= opp->peakBwKBps) {
        return BwOk;
    }
    if (votedKBps * 4U == opp->peakBwKBps) {
        return BwLegacyQuarterBug;
    }
    return BwUnderProvisioned;
}

} // namespace gaokun::acd
