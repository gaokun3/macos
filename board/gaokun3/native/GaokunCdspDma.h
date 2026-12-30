// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding SC8280XP CDSP0 (remoteproc_nsp0) hardware contract,
// IPCC/SMEM/SMP2P constants, and apps_smmu@15000000 masked-SMR (0x0420) +
// Context Bank collision-avoidance policy.
//
// Grounded in:
//   - gaokun3-linux sc8280xp.dtsi:654-715, 6207-6375
//   - gaokun3-linux include/dt-bindings/mailbox/qcom-ipcc.h
//   - board/gaokun3/native/GaokunIpcc.h (merged PR #120)
//   - board/gaokun3/native/GaokunVideoBoard.h & GaokunUsbStoreCore.h
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "GaokunCdspAbi.h"
#include "GaokunIpcc.h"

namespace gaokun::cdsp {

// -----------------------------------------------------------------------------
// 1. SC8280XP remoteproc_nsp0 / PIL / SMEM / SMP2P / IPCC hardware constants
// -----------------------------------------------------------------------------
constexpr uint64_t kNsp0RegBase     = 0x1b300000ULL;
constexpr uint32_t kNsp0RegSize     = 0x00010000U;

constexpr uint64_t kPilAdspBase     = 0x86c00000ULL;
constexpr uint32_t kPilAdspSize     = 0x02000000U; // 32 MiB
constexpr uint64_t kPilSlpiBase     = 0x88c00000ULL;
constexpr uint32_t kPilSlpiSize     = 0x01500000U; // 21 MiB
constexpr uint64_t kPilNsp0Base     = 0x8a100000ULL;
constexpr uint32_t kPilNsp0Size     = 0x01e00000U; // 30 MiB (qccdsp8280.mbn relocated span)
constexpr uint64_t kPilGpuBase      = 0x8bf00000ULL;
constexpr uint8_t  kPilNsp0PasId    = 18U;         // qcom,sc8280xp-nsp0-pas

static_assert(kPilAdspBase + kPilAdspSize == kPilSlpiBase);
static_assert(kPilSlpiBase + kPilSlpiSize == kPilNsp0Base);
static_assert(kPilNsp0Base + kPilNsp0Size == kPilGpuBase);

// SMP2P, SMEM, GLINK & Watchdog (sc8280xp.dtsi:704-715, 6211; qcom_q6v5_pas.c)
constexpr uint64_t kSmemBase        = 0x80900000ULL;
constexpr uint32_t kSmemSize        = 0x00200000U;
constexpr uint16_t kHostApps        = 0U;
constexpr uint16_t kSmemLocalPid    = 0U;
constexpr uint16_t kSmemRemotePid   = 5U;
constexpr uint16_t kSmemItemIn      = 94U;  // smp2p-nsp0 slave-kernel
constexpr uint16_t kSmemItemOut     = 432U; // smp2p-nsp0 master-kernel
constexpr uint16_t kSmemItemCrash   = 601U; // sc8280xp_nsp0_resource crash_reason_smem
constexpr uint16_t kSmemItemGDesc   = 478U; // SMEM_GLINK_NATIVE_XPRT_DESCRIPTOR
constexpr uint16_t kSmemItemGTx     = 479U; // SMEM_GLINK_NATIVE_XPRT_FIFO_0
constexpr uint16_t kSmemItemGRx     = 480U; // SMEM_GLINK_NATIVE_XPRT_FIFO_1
constexpr uint32_t kGlinkFifoSize   = 0x4000U;
constexpr uint32_t kWdogSpi         = 578U;
constexpr uint32_t kWdogIntId       = 32U + kWdogSpi; // 610 (EDGE_RISING)
constexpr const char kGlinkChannel[] = "fastrpcglink-apps-dsp";

// IPCC MPROC routing — explicitly reuses merged GaokunIpcc constants:
//   - IPCC_CLIENT_CDSP = 6
//   - IPCC_MPROC_SIGNAL_GLINK_QMP = 0 (NOT 1! 1 is TZ)
//   - IPCC_MPROC_SIGNAL_SMP2P     = 2 (NOT 0!)
constexpr uint16_t kIpccClient      = gaokun::ipcc::kClientCdsp;
constexpr uint16_t kIpccSignalGlink = gaokun::ipcc::kSignalGlinkQmp;
constexpr uint16_t kIpccSignalSmp2p = gaokun::ipcc::kSignalSmp2p;

static_assert(kIpccClient == 6U);
static_assert(kIpccSignalGlink == 0U);
static_assert(kIpccSignalSmp2p == 2U);

// -----------------------------------------------------------------------------
// 2. apps_smmu@15000000 Context Bank Partition & Masked-SMR (0x0420) Policy
// -----------------------------------------------------------------------------
// SC8280XP apps_smmu (127 banks, 212 SMRGs) active bank map:
//   - CB0..CB99   : platform / UEFI / GPU (0,1,7) / Cover (6) / Iris ARP (15)
//   - CB100       : GaokunCover / GaokunMpCheck
//   - CB101       : GaokunIris DMA (SID 0x2a00, mask 0x0400)
//   - CB102       : GaokunIris FW candidate (SID 0x2a02, mask 0x0400)
//   - CB103       : GaokunAdsp Q6APM (SID 0x0c01)
//   - CB104       : GaokunSlpi FastRPC (SID 0x0521) — NEVER touch!
//   - CB105..112  : GaokunCdsp candidate pool (up to 8 non-secure dma-coherent
//                   compute CBs, dynamically skipping any bank claimed live by
//                   GaokunUsbStore or firmware; CB113..119 remain free for USB)
//   - CB120..126  : UEFI firmware-active high banks (CB120 Iris FW, CB126 MP)
constexpr uint64_t kAppsSmmuBase       = 0x15000000ULL;
constexpr uint32_t kSmmuGroups         = 212U;
constexpr uint32_t kSmmuBanks          = 127U;
constexpr uint32_t kSmmuFaultAttr      = 2U << 16;      // CBAR TYPE=2 (S1-fault)
constexpr uint32_t kSmmuFaultBits      = 0xc00001feU;   // ArmSmmu4K FSR_FAULT
constexpr uint32_t kSmrValidBit        = 0x80000000U;

constexpr uint32_t kReservedCoverBank  = 100U;
constexpr uint32_t kReservedIrisBank   = 101U;
constexpr uint32_t kReservedIrisFwBank = 102U;
constexpr uint32_t kReservedAdspBank   = 103U;
constexpr uint32_t kReservedSlpiBank   = 104U;
constexpr uint32_t kCdspBankFirst      = 105U;
constexpr uint32_t kCdspBankLast       = 112U;
constexpr uint32_t kCdspPrimaryBank    = kCdspBankFirst;
constexpr uint32_t kFirmwareHighFirst  = 120U;

static_assert(kCdspBankFirst > kReservedSlpiBank);
static_assert(kCdspBankLast < kFirmwareHighFirst);
static_assert(kCdspBankLast < kSmmuBanks);
static_assert((kCdspBankLast - kCdspBankFirst + 1U) == 8U);

// Stage-1 PTE attributes (matching ArmSmmu4K MAIR = 0xff44ULL):
//   - Normal dma-coherent mode: attr_index=1 (0xff WB-WA), Inner-Shareable (3)
//   - Debug non-coherent mode (gk-npu-nocoh=1): attr_index=0 (0x44 NC), Outer-Shareable (2)
constexpr uint32_t kPteCoherentAttrIdx     = 1U;
constexpr uint32_t kPteCoherentShare       = 3U;
constexpr uint32_t kPteNonCoherentAttrIdx  = 0U;
constexpr uint32_t kPteNonCoherentShare    = 2U;

constexpr bool isCdspCandidateBank(uint32_t bank) {
    return bank >= kCdspBankFirst && bank <= kCdspBankLast;
}

// Encode SMMU-500 legacy 15-bit SMR for nsp0 compute-cb@<cbReg> with mask 0x0420:
//   SMR[31]    = VALID (1)
//   SMR[30:16] = MASK  (0x0420)
//   SMR[14:0]  = ID    (0x3180 | cbReg)
// Returns 0 for any invalid or forbidden (secure cb@9/10) cb_reg.
constexpr uint32_t encodeMaskedSmr(uint32_t cbReg) {
    if (!((cbReg >= 1U && cbReg <= 8U) || (cbReg >= 11U && cbReg <= 15U))) return 0U;
    return kSmrValidBit | (GAOKUN_CDSP_SID_MASK << 16) | (GAOKUN_CDSP_SID_BASE | cbReg);
}

// Exact SMMU-500 Stream Match Register set-intersection check.
// Returns true iff valid SMR A and valid SMR B match at least one common 15-bit SID
// (which would trigger an SMMU global MULTI-match fault if both were programmed).
constexpr bool smrSetsOverlap(uint32_t smrA, uint32_t smrB) {
    if (!(smrA & kSmrValidBit) || !(smrB & kSmrValidBit)) return false;
    const uint32_t idA   = smrA & 0x7fffU;
    const uint32_t maskA = (smrA >> 16) & 0x7fffU;
    const uint32_t idB   = smrB & 0x7fffU;
    const uint32_t maskB = (smrB >> 16) & 0x7fffU;
    return (((idA ^ idB) & ~(maskA | maskB)) & 0x7fffU) == 0U;
}

// Narrow write-gate policy for programming/tearing down one CDSP SMR/S2CR slot
// (mirrors GaokunAdspDma::allows / GaokunSlpiDma::allows for masked SIDs).
constexpr bool allowsSmrWrite(uint32_t slot, uint32_t oldS2cr,
                              uint32_t cbReg, uint32_t bank,
                              size_t off, uint32_t value) {
    const uint32_t wantSmr = encodeMaskedSmr(cbReg);
    if (!wantSmr || !isCdspCandidateBank(bank) || slot >= kSmmuGroups) return false;
    if (oldS2cr != 0U && oldS2cr != kSmmuFaultAttr) return false;
    if (off == 0x800U + 4U * slot) return value == 0U || value == wantSmr;
    if (off == 0xc00U + 4U * slot) return value == kSmmuFaultAttr || value == bank || value == oldS2cr;
    return false;
}

enum class SmmuAuditStatus : uint32_t {
    Ok              = 0U,
    BadArgs         = 1U,
    ForbiddenCbReg  = 2U,
    BusReadFault    = 3U,
    StreamOverlap   = 4U,
    NoFreeSmrSlot   = 5U,
    NoFreeBank      = 6U,
};

struct CdspSmmuSelection {
    SmmuAuditStatus status   = SmmuAuditStatus::BadArgs;
    uint32_t cbReg           = 0U;
    uint32_t sid             = 0U;
    uint32_t smrValue        = 0U;
    uint32_t smrSlot         = kSmmuGroups;
    uint32_t bank            = kSmmuBanks;
    uint32_t overlapSlot     = kSmmuGroups;
    uint32_t overlapSmr      = 0U;
    uint32_t freeSmrCount    = 0U;
    uint32_t freeBankCount   = 0U;
};

// Pure read-only SMMU-500 stream & bank audit for one nsp0 compute-cb@<cbReg>.
// Verifies zero SMR set overlap against all 212 active SMRGs (including masked
// aliases {0x318x, 0x31ax, 0x358x, 0x35ax}), finds an unused SMRG slot, and
// selects an idle, non-nested, non-RAZ/WI, non-faulted Stage-1 bank inside
// [kCdspBankFirst, kCdspBankLast] while dynamically avoiding any bank already
// claimed by GaokunUsbStore or firmware.
inline CdspSmmuSelection auditCdspStream(uint32_t numCb,
                                         uint32_t numSmrg,
                                         const uint32_t *smr,
                                         const uint32_t *s2cr,
                                         const uint32_t *cbar,
                                         const uint32_t *cbSctlr,
                                         const uint32_t *cbFsr,
                                         uint32_t cbReg,
                                         uint32_t preferredBank = kCdspPrimaryBank) {
    CdspSmmuSelection out{};
    out.cbReg = cbReg;
    if (!smr || !s2cr || !cbar || !cbSctlr || !cbFsr ||
        numCb == 0U || numCb > kSmmuBanks || numSmrg == 0U || numSmrg > kSmmuGroups) {
        out.status = SmmuAuditStatus::BadArgs;
        return out;
    }
    const uint32_t wantSmr = encodeMaskedSmr(cbReg);
    if (wantSmr == 0U) {
        out.status = SmmuAuditStatus::ForbiddenCbReg;
        return out;
    }
    out.sid = gaokun_cdsp_cb_reg_sid(cbReg);
    out.smrValue = wantSmr;

    bool bankUsed[128]{};
    for (uint32_t i = 0U; i < numSmrg; ++i) {
        const uint32_t m = smr[i];
        if (m == UINT32_MAX) {
            out.status = SmmuAuditStatus::BusReadFault;
            return out;
        }
        if (!(m & kSmrValidBit)) {
            if (out.smrSlot == kSmmuGroups) out.smrSlot = i;
            ++out.freeSmrCount;
            continue;
        }
        const uint32_t r = s2cr[i];
        if (r == UINT32_MAX) {
            out.status = SmmuAuditStatus::BusReadFault;
            return out;
        }
        if (smrSetsOverlap(m, wantSmr)) {
            out.status = SmmuAuditStatus::StreamOverlap;
            out.overlapSlot = i;
            out.overlapSmr = m;
            return out;
        }
        const uint32_t type = (r >> 16) & 3U;
        const uint32_t idx = r & 0xffU;
        if (type == 0U && idx < 128U) bankUsed[idx] = true;
    }

    for (uint32_t b = 0U; b < numCb; ++b) {
        const uint32_t c = cbar[b];
        if (c == UINT32_MAX) {
            out.status = SmmuAuditStatus::BusReadFault;
            return out;
        }
        if (((c >> 16) & 3U) == 3U) {
            const uint32_t nested = (c >> 8) & 0xffU;
            if (nested < 128U) bankUsed[nested] = true;
        }
    }

    if (out.smrSlot == kSmmuGroups) {
        out.status = SmmuAuditStatus::NoFreeSmrSlot;
        return out;
    }

    auto bankIdle = [&](uint32_t b) -> bool {
        if (b >= numCb || !isCdspCandidateBank(b) || bankUsed[b]) return false;
        const uint32_t c = cbar[b];
        if (((c >> 16) & 3U) != 2U) return false; // Idle Stage-1 fault bank only
        if ((c & 0xffU) != 0U) return false;      // VMID must be 0
        const uint32_t sctlr = cbSctlr[b];
        const uint32_t fsr = cbFsr[b];
        if (sctlr == UINT32_MAX || fsr == UINT32_MAX) return false;
        if (sctlr == 0U && fsr == 0U) return false; // XPU-masked RAZ/WI bank
        if ((sctlr & 1U) != 0U) return false;       // Translation already enabled
        if ((fsr & kSmmuFaultBits) != 0U) return false;
        return true;
    };

    uint32_t chosen = kSmmuBanks;
    for (uint32_t b = kCdspBankFirst; b <= kCdspBankLast && b < numCb; ++b) {
        if (!bankIdle(b)) continue;
        ++out.freeBankCount;
        if (b == preferredBank) {
            chosen = b;
        } else if (chosen == kSmmuBanks) {
            chosen = b;
        }
    }
    if (chosen == kSmmuBanks) {
        out.status = SmmuAuditStatus::NoFreeBank;
        return out;
    }

    out.bank = chosen;
    out.status = SmmuAuditStatus::Ok;
    return out;
}

} // namespace gaokun::cdsp
