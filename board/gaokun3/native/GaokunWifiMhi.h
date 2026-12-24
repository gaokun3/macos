// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::wifi::mhi {

// Grounded in:
//   - .local/refs/WCN6855-macOS/wifi/qwz/if_qwz_pci.c (MHI/BHI registers & boot flow)
//   - .local/refs/gaokun3-linux/arch/arm64/boot/dts/qcom/sc8280xp-huawei-gaokun3.dts
//     (commit 4c1061502: WCN6855 reports qmi-chip-id=18, variant="HW_GK3";
//      commit e6ddf2faa: ath11k/MHI requires 32-bit DMA addresses < 4 GiB)
//   - .local/refs/gaokun3-linux/drivers/net/wireless/ath/ath11k/core.c (board-2.bin TLV)
//
// Pure header, zero dynamic allocation, zero STL, safe in XNU kernel and host tests.

// Standard MHI MMIO register offsets within WCN6855 BAR0.
constexpr uint32_t kRegMhiCfg = 0x10U;
constexpr uint32_t kRegChDbOff = 0x18U;
constexpr uint32_t kRegErDbOff = 0x20U;
constexpr uint32_t kRegBhiOffset = 0x28U;
constexpr uint32_t kRegBhieOffset = 0x2cU;
constexpr uint32_t kRegMhiCtrl = 0x38U;
constexpr uint32_t kRegMhiStatus = 0x48U;

// BHI register offsets relative to bhiOffset.
constexpr uint32_t kBhiImgAddrLow = 0x08U;
constexpr uint32_t kBhiImgAddrHigh = 0x0cU;
constexpr uint32_t kBhiImgSize = 0x10U;
constexpr uint32_t kBhiImgTxDb = 0x18U;
constexpr uint32_t kBhiIntVec = 0x20U;
constexpr uint32_t kBhiExecEnv = 0x28U;
constexpr uint32_t kBhiStatus = 0x2cU;
constexpr uint32_t kBhiSerialNum = 0x40U;

// BHIE register offsets relative to bhieOffset (if_qwz_pci.c).
constexpr uint32_t kBhieMsmSocId = 0x00U;
constexpr uint32_t kBhieTxVecAddrLow = 0x2cU;
constexpr uint32_t kBhieTxVecAddrHigh = 0x30U;
constexpr uint32_t kBhieTxVecSize = 0x34U;
constexpr uint32_t kBhieTxVecDb = 0x3cU;
constexpr uint32_t kBhieTxVecStatus = 0x44U;
constexpr uint32_t kBhieRxVecAddrLow = 0x60U;
constexpr uint32_t kBhieRxVecStatus = 0x78U;
constexpr uint32_t kBhieChunkBytes = 524288U; // 512 KiB per BHIe vector entry

// MHI_CTRL / MHI_STATUS bits & states.
constexpr uint32_t kMhiCtrlResetBit = 0x2U;
constexpr uint32_t kMhiCtrlStateShift = 8U;
constexpr uint32_t kMhiCtrlStateMask = 0xFFU;
constexpr uint32_t kMhiStateReset = 0x0U;
constexpr uint32_t kMhiStateReady = 0x1U;
constexpr uint32_t kMhiStateM0 = 0x2U;
constexpr uint32_t kMhiStatusReadyBit = 0x1U;
constexpr uint32_t kMhiStatusSysErrBit = 0x4U;
constexpr uint32_t kMhiStatusStateShift = 8U;
constexpr uint32_t kMhiStatusStateMask = 0xFFU;

// BHI_STATUS & BHIE_TXVECSTATUS bits [31:30].
constexpr uint32_t kBhiStatusShift = 30U;
constexpr uint32_t kBhiStatusMask = 0x3U;
constexpr uint32_t kBhiStatusReset = 0x0U;
constexpr uint32_t kBhiStatusSuccess = 0x2U;
constexpr uint32_t kBhiStatusError = 0x3U;

// MHI Execution Environments (BHI_EXECENV).
enum ExecEnv : uint32_t {
    EePbl = 0x0U,
    EeSbl = 0x1U,
    EeAmss = 0x2U,
    EeRddm = 0x3U,
    EeWfw = 0x4U,
    EePthru = 0x5U,
    EeEdl = 0x6U,
    EeFp = 0x7U,
    EeInvalid = 0xFFFFFFFFU,
};

// W2/W3 PCIe SMMUv3 SID 0x60100 32-bit IOVA window (must stay < 4 GiB).
constexpr uint64_t kWifiIovaBase = 0xA0000000ULL;
constexpr uint64_t kWifiIovaLimit = 0xA0A00000ULL; // 10 MiB mapped window

enum ProbeStatus : uint32_t {
    ProbeOk = 0,
    ProbeLinkDown = 1,
    ProbeBadBarSize = 2,
    ProbeBadOffsets = 3,
    ProbeSysErr = 4,
};

struct MhiSnapshot {
    uint32_t mhiCfg;
    uint32_t chDbOff;
    uint32_t erDbOff;
    uint32_t bhiOff;
    uint32_t bhieOff;
    uint32_t mhiStatus;
    uint32_t bhiExecEnv;
    uint32_t bhiStatus;
    uint32_t mappedBytes; // set only by a complete, successful probe
    uint32_t socId;

    uint32_t numChannels() const { return mhiCfg & 0xFFU; }
    uint32_t numHwChannels() const { return (mhiCfg >> 8) & 0xFFU; }
    uint32_t numEventRings() const { return (mhiCfg >> 16) & 0xFFU; }
    uint32_t numHwEventRings() const { return (mhiCfg >> 24) & 0xFFU; }
    uint32_t mhiState() const { return (mhiStatus >> kMhiStatusStateShift) & kMhiStatusStateMask; }
    bool isReady() const { return (mhiStatus & kMhiStatusReadyBit) != 0U; }
    bool isSysErr() const { return (mhiStatus & kMhiStatusSysErrBit) != 0U; }
    bool isInPbl() const { return bhiExecEnv == EePbl || bhiExecEnv == EePthru || bhiExecEnv == EeEdl; }
    bool isInMissionMode() const {
        return bhiExecEnv == EeAmss || bhiExecEnv == EeWfw || bhiExecEnv == EeFp;
    }
};

inline bool validRegOffset(uint32_t off, uint32_t neededBytes, uint32_t barSize) {
    if ((off & 0x3U) != 0U || off == 0U) {
        return false;
    }
    return off <= barSize && neededBytes <= (barSize - off);
}

// Strict read-only MHI/BHI BAR0 probe (zero MMIO writes).
template <typename Read32>
inline ProbeStatus probeMhiReadOnly(uint32_t barSize, Read32 read32, MhiSnapshot *out) {
    if (!out) {
        return ProbeBadBarSize;
    }
    *out = {};
    if (barSize < 0x1000U) {
        return ProbeBadBarSize;
    }
    const uint32_t cfg = read32(kRegMhiCfg);
    const uint32_t status = read32(kRegMhiStatus);
    if (cfg == 0xFFFFFFFFU || status == 0xFFFFFFFFU) {
        return ProbeLinkDown;
    }
    const uint32_t chDb = read32(kRegChDbOff);
    const uint32_t erDb = read32(kRegErDbOff);
    const uint32_t bhi = read32(kRegBhiOffset);
    const uint32_t bhie = read32(kRegBhieOffset);
    if (!validRegOffset(chDb, 8U, barSize) ||
        !validRegOffset(erDb, 8U, barSize) ||
        !validRegOffset(bhi, kBhiStatus + 4U, barSize) ||
        !validRegOffset(bhie, kBhieMsmSocId + 4U, barSize)) {
        return ProbeBadOffsets;
    }

    out->mhiCfg = cfg;
    out->chDbOff = chDb;
    out->erDbOff = erDb;
    out->bhiOff = bhi;
    out->bhieOff = bhie;
    out->mhiStatus = status;
    out->bhiExecEnv = read32(bhi + kBhiExecEnv);
    out->bhiStatus = read32(bhi + kBhiStatus);
    out->socId = read32(bhie + kBhieMsmSocId);

    if (out->bhiExecEnv == 0xFFFFFFFFU || out->bhiStatus == UINT32_MAX || out->socId == UINT32_MAX) {
        return ProbeLinkDown;
    }
    if (out->isSysErr()) {
        return ProbeSysErr;
    }
    out->mappedBytes = barSize;
    return ProbeOk;
}

enum BhiResult : uint32_t {
    BhiOk = 0,
    BhiBlockedSmmuNotAttached = 1,
    BhiBlockedBmeOff = 2,
    BhiInvalidIovaWindow = 3,
    BhiNotInPbl = 4,
    BhiDeviceError = 5,
    BhiTimeout = 6,
    BhiInvalidProbe = 7,
};

struct BhiTransferGate {
    bool smmuAttached;   // W2 SID 0x60100 active & verified
    bool bmeEnabled;     // Bus Master explicitly enabled after W2
    uint64_t iovaBase;   // Mapped 32-bit IOVA window base (e.g. 0xA0000000)
    uint64_t iovaLimit;  // Mapped 32-bit IOVA window end (must be <= 4 GiB)
};

// Executes a single BHI image load (e.g. SBL stage of amss.bin) over BAR0 MMIO.
// Enforces W2 SMMU attach, BME gate, strict 32-bit IOVA bounds, and bounded polling.
template <typename Read32, typename Write32>
inline BhiResult loadBhiImage(const MhiSnapshot &snap,
                              const BhiTransferGate &gate,
                              uint64_t imageIova,
                              uint32_t imageBytes,
                              uint32_t seqNum,
                              uint32_t maxPolls,
                              Read32 read32,
                              Write32 write32,
                              uint32_t *outFinalBhiStatus = nullptr) {
    if (outFinalBhiStatus) {
        *outFinalBhiStatus = 0U;
    }
    if (!gate.smmuAttached) {
        return BhiBlockedSmmuNotAttached;
    }
    if (!gate.bmeEnabled) {
        return BhiBlockedBmeOff;
    }
    if (imageBytes == 0U ||
        gate.iovaBase < kWifiIovaBase || gate.iovaLimit > kWifiIovaLimit ||
        gate.iovaBase >= gate.iovaLimit ||
        imageIova < gate.iovaBase || imageIova >= gate.iovaLimit ||
        imageBytes > (gate.iovaLimit - imageIova)) {
        return BhiInvalidIovaWindow;
    }
    if (!maxPolls || snap.isSysErr() || snap.mappedBytes < 0x1000U ||
        !validRegOffset(snap.bhiOff,kBhiStatus+4U,snap.mappedBytes) ||
        read32(kRegBhiOffset) != snap.bhiOff ||
        (read32(kRegMhiStatus) & kMhiStatusSysErrBit) ||
        read32(snap.bhiOff+kBhiExecEnv) != snap.bhiExecEnv) {
        return BhiInvalidProbe;
    }
    // MHI_IN_PBL includes pass-through. This path is for normal PBL only.
    if (snap.bhiExecEnv != EePbl) {
        return BhiNotInPbl;
    }

    const uint32_t bhi = snap.bhiOff;
    const uint32_t maskedSeq = (seqNum & 0x3FFFFFFFU) ? (seqNum & 0x3FFFFFFFU) : 1U;

    write32(bhi + kBhiStatus, 0U);
    write32(bhi + kBhiImgAddrHigh, static_cast<uint32_t>(imageIova >> 32));
    write32(bhi + kBhiImgAddrLow, static_cast<uint32_t>(imageIova & 0xFFFFFFFFULL));
    write32(bhi + kBhiImgSize, imageBytes);
    write32(bhi + kBhiImgTxDb, maskedSeq);

    for (uint32_t i = 0; i < maxPolls; ++i) {
        const uint32_t raw = read32(bhi + kBhiStatus);
        if (outFinalBhiStatus) {
            *outFinalBhiStatus = raw;
        }
        const uint32_t st = (raw >> kBhiStatusShift) & kBhiStatusMask;
        if (st == kBhiStatusSuccess) {
            return BhiOk;
        }
        if (st == kBhiStatusError) {
            return BhiDeviceError;
        }
    }
    return BhiTimeout;
}

struct __attribute__((packed)) BhieVecEntry {
    uint64_t paddr;
    uint64_t size;
};
static_assert(sizeof(BhieVecEntry) == 16, "BhieVecEntry ABI size mismatch");

// Splits a contiguous IOVA firmware image into <=512 KiB BHIe TX vector entries.
inline unsigned buildBhieVectors(uint64_t dataIova, uint32_t dataBytes,
                                 BhieVecEntry *out, unsigned maxEntries) {
    if (!out || !dataBytes || !maxEntries || dataIova >= 0x100000000ULL ||
        dataBytes > (0x100000000ULL - dataIova)) {
        return 0U;
    }
    unsigned n = 0U;
    uint32_t remain = dataBytes;
    uint64_t addr = dataIova;
    while (remain > 0U) {
        if (n >= maxEntries) return 0U;
        const uint32_t chunk = remain > kBhieChunkBytes ? kBhieChunkBytes : remain;
        out[n].paddr = addr;
        out[n].size = chunk;
        addr += chunk;
        remain -= chunk;
        ++n;
    }
    return n;
}

// Executes a BHIe TX vector load (full amss.bin while in SBL/M0) over BAR0 MMIO.
template <typename Read32, typename Write32, typename DelayFn>
inline BhiResult loadBhieImage(const MhiSnapshot &snap,
                               const BhiTransferGate &gate,
                               uint64_t vecIova,
                               uint32_t vecBytes,
                               uint32_t seqNum,
                               uint32_t maxPolls,
                               Read32 read32,
                               Write32 write32,
                               DelayFn delayFn,
                               uint32_t *outFinalStatus = nullptr) {
    if (outFinalStatus) *outFinalStatus = 0U;
    if (!gate.smmuAttached) return BhiBlockedSmmuNotAttached;
    if (!gate.bmeEnabled) return BhiBlockedBmeOff;
    if (!vecBytes || (vecBytes % sizeof(BhieVecEntry)) != 0U ||
        gate.iovaBase < kWifiIovaBase || gate.iovaLimit > kWifiIovaLimit ||
        gate.iovaBase >= gate.iovaLimit ||
        vecIova < gate.iovaBase || vecIova >= gate.iovaLimit ||
        vecBytes > (gate.iovaLimit - vecIova)) {
        return BhiInvalidIovaWindow;
    }
    if (!maxPolls || snap.isSysErr() || snap.mappedBytes < 0x1000U ||
        !validRegOffset(snap.bhieOff, kBhieTxVecStatus + 4U, snap.mappedBytes) ||
        read32(kRegBhieOffset) != snap.bhieOff ||
        (read32(kRegMhiStatus) & kMhiStatusSysErrBit)) {
        return BhiInvalidProbe;
    }

    const uint32_t bhie = snap.bhieOff;
    const uint32_t maskedSeq = (seqNum & 0x3FFFFFFFU) ? (seqNum & 0x3FFFFFFFU) : 1U;

    write32(bhie + kBhieTxVecAddrHigh, static_cast<uint32_t>(vecIova >> 32));
    write32(bhie + kBhieTxVecAddrLow, static_cast<uint32_t>(vecIova & 0xFFFFFFFFULL));
    write32(bhie + kBhieTxVecSize, vecBytes);
    const uint32_t oldDb = read32(bhie + kBhieTxVecDb);
    write32(bhie + kBhieTxVecDb, (oldDb & ~0x3FFFFFFFU) | maskedSeq);

    for (uint32_t i = 0; i < maxPolls; ++i) {
        const uint32_t raw = read32(bhie + kBhieTxVecStatus);
        if (outFinalStatus) *outFinalStatus = raw;
        const uint32_t st = (raw >> kBhiStatusShift) & kBhiStatusMask;
        if (st == kBhiStatusSuccess) return BhiOk;
        if (st == kBhiStatusError) return BhiDeviceError;
        delayFn();
    }
    return BhiTimeout;
}

// ============================================================================
// ath11k board-2.bin TLV parser + Gaokun3 qmi-chip-id=18 (HW_GK3) resolver
// ============================================================================

// ath11k/core.c: strlen(ATH11K_BOARD_MAGIC) + 1, then ALIGN(...,4).
constexpr char kBoard2Magic[] = "QCA-ATH11K-BOARD";
static_assert(sizeof(kBoard2Magic)==17);
constexpr uint32_t kBdIeBoard = 0U;
constexpr uint32_t kBdIeBoardName = 0U;
constexpr uint32_t kBdIeBoardData = 1U;

struct __attribute__((packed)) BdIeHeader {
    uint32_t id;
    uint32_t len;
};

static_assert(sizeof(BdIeHeader) == 8, "BdIeHeader size mismatch");

enum BdfMatchKind : uint32_t {
    BdfNotFound = 0,
    BdfExactMatch = 1,          // Exact qmi-chip-id (e.g. 18) + variant=HW_GK3
    BdfFallbackChipId2 = 2,     // Upstream linux-firmware entry under qmi-chip-id=2
    BdfBadContainer = 3,
};

struct BdfSlice {
    BdfMatchKind kind;
    const uint8_t *data;
    size_t size;
};

inline uint32_t readLe32(const uint8_t *p) {
    return static_cast<uint32_t>(p[0]) |
           (static_cast<uint32_t>(p[1]) << 8) |
           (static_cast<uint32_t>(p[2]) << 16) |
           (static_cast<uint32_t>(p[3]) << 24);
}

constexpr size_t alignUp4(size_t n) {
    return (n + 3U) & ~static_cast<size_t>(3U);
}

inline bool nameEquals(const uint8_t *entry, size_t entryLen, const char *target) {
    const size_t targetLen = strlen(target);
    if (!targetLen || entryLen != targetLen) return false;
    return memcmp(entry, target, targetLen) == 0;
}

// Searches a board-2.bin blob for `primaryName` (e.g. qmi-chip-id=18,variant=HW_GK3)
// A chip-id=2 entry can be reported for diagnosis, but must not supply
// data to a device requesting chip-id=18. Only an exact match returns bytes.
inline BdfSlice findBoardDataInBlob(const uint8_t *blob, size_t blobLen,
                                    const char *primaryName,
                                    const char *fallbackName = nullptr) {
    constexpr BdfSlice bad{BdfBadContainer,nullptr,0};
    size_t pos=alignUp4(sizeof(kBoard2Magic));
    if (!blob || !primaryName || !*primaryName || blobLen<=pos ||
        memcmp(blob,kBoard2Magic,sizeof(kBoard2Magic))) return bad;
    BdfSlice found{BdfNotFound,nullptr,0};
    while(pos<blobLen) {
        if(blobLen-pos<sizeof(BdIeHeader))return bad;
        const uint32_t outerId=readLe32(blob+pos);
        const size_t outerLen=readLe32(blob+pos+4);
        pos+=sizeof(BdIeHeader);
        if(outerLen>blobLen-pos || alignUp4(outerLen)>blobLen-pos)return bad;
        const size_t end=pos+outerLen;
        if(outerId==kBdIeBoard) {
            bool primary=false, fallback=false;
            for(size_t i=pos;i<end;) {
                if(end-i<sizeof(BdIeHeader))return bad;
                const uint32_t id=readLe32(blob+i);
                const size_t len=readLe32(blob+i+4);
                i+=sizeof(BdIeHeader);
                if(len>end-i || alignUp4(len)>end-i)return bad;
                if(id==kBdIeBoardName) {
                    // Multiple aliases may precede one board payload.
                    primary |= nameEquals(blob+i,len,primaryName);
                    fallback |= fallbackName && nameEquals(blob+i,len,fallbackName);
                } else if(id==kBdIeBoardData) {
                    if(!len)return bad;
                    if(primary && found.kind!=BdfExactMatch)
                        found={BdfExactMatch,blob+i,len};
                    else if(fallback && found.kind==BdfNotFound)
                        found={BdfFallbackChipId2,nullptr,0};
                    primary=fallback=false;
                }
                i+=alignUp4(len);
            }
        }
        pos+=alignUp4(outerLen);
    }
    return found;
}

} // namespace gaokun::wifi::mhi
