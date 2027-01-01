// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Gaokun3 macOS Contributors.
// Pure, host-testable policy, SMMU Stage-1 arena page-table, exFAT validation,
// SCSI SYNCHRONIZE CACHE(10) sense evaluation, virtual GPT, and DMA teardown
// invariants shared by GaokunUsbStore.h and tests/gaokun_usb_store_host.cpp.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace GaokunUsbStoreCore {

constexpr uint32_t kNumExternalPorts = 2;
constexpr uint32_t kDmaArenaPages = 64; // 256 KiB
constexpr uint32_t kDmaArenaBytes = kDmaArenaPages * 4096U;
constexpr uint32_t kArenaPtPages = 5;   // L1 + up to 2 L2 + up to 2 L3
constexpr uint32_t kArenaPtBytes = kArenaPtPages * 4096U;

// -----------------------------------------------------------------------------
// 1. Mutually exclusive external USB-C port ownership (usb0-c0=0, usb1-c1=1)
// -----------------------------------------------------------------------------
enum class ExternalPortOwner : uint32_t {
    Free = 0,
    UsbStore = 1,
    Cover = 2,
    Quarantined = 3,
    // DP0/DP1 video path owns the combo PHY and SBU lanes. The existing
    // Cover/Store CAS users treat unknown owners as "busy" and therefore
    // cannot start a USB3 host on this port while DP holds it.
    Dp = 4,
};

struct ExternalPortTable {
    uint32_t state[kNumExternalPorts] = {
        static_cast<uint32_t>(ExternalPortOwner::Free),
        static_cast<uint32_t>(ExternalPortOwner::Free),
    };

    bool tryClaim(uint32_t idx, ExternalPortOwner desired) {
        if (idx >= kNumExternalPorts ||
            desired == ExternalPortOwner::Free ||
            desired == ExternalPortOwner::Quarantined) {
            return false;
        }
        uint32_t expected = static_cast<uint32_t>(ExternalPortOwner::Free);
        return __atomic_compare_exchange_n(
            &state[idx], &expected, static_cast<uint32_t>(desired),
            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    bool release(uint32_t idx, ExternalPortOwner expectedOwner) {
        if (idx >= kNumExternalPorts ||
            expectedOwner == ExternalPortOwner::Free ||
            expectedOwner == ExternalPortOwner::Quarantined) {
            return false;
        }
        uint32_t expected = static_cast<uint32_t>(expectedOwner);
        return __atomic_compare_exchange_n(
            &state[idx], &expected, static_cast<uint32_t>(ExternalPortOwner::Free),
            false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
    }

    void quarantine(uint32_t idx) {
        if (idx >= kNumExternalPorts) return;
        __atomic_store_n(
            &state[idx], static_cast<uint32_t>(ExternalPortOwner::Quarantined),
            __ATOMIC_RELEASE);
    }

    ExternalPortOwner owner(uint32_t idx) const {
        if (idx >= kNumExternalPorts) return ExternalPortOwner::Quarantined;
        return static_cast<ExternalPortOwner>(
            __atomic_load_n(&state[idx], __ATOMIC_ACQUIRE));
    }
};


// The external EFI must never start the internal OS, even if its APFS UUID
// matches the trial image. Only a clean, empty GPT qualifies for mode 1.
enum class RootPath { Internal, UsbOnly, Reject };

inline RootPath rootPath(unsigned mode, bool writableShared) {
    if (mode == 0U) return RootPath::Internal;
    if (!writableShared || mode > 2U) return RootPath::Reject;
    return mode == 2U ? RootPath::UsbOnly : RootPath::Internal;
}

inline bool shouldAttemptUsbFallback(unsigned mode, bool writableShared,
                                     bool internalPublished, const char *stage) {
    return mode == 1U && writableShared && !internalPublished && stage &&
           strcmp(stage, "no-shared-store") == 0;
}

// -----------------------------------------------------------------------------
// 2. Hardware teardown & DMA quarantine safety policy
// -----------------------------------------------------------------------------
struct TeardownDecision {
    bool freeDma = false;
    bool freePageTables = false;
    bool releasePort = false;
    bool quarantinePort = false;
};

inline bool shouldReleaseSmmu(bool xhciQuiesced, bool smmuHadGrant) {
    return xhciQuiesced && smmuHadGrant;
}

inline TeardownDecision evaluateTeardown(bool xhciQuiesced,
                                         bool smmuHadGrant,
                                         bool smmuReleased) {
    TeardownDecision d{};
    const bool safe = xhciQuiesced && (!smmuHadGrant || smmuReleased);
    if (safe) {
        d.freeDma = true;
        d.freePageTables = true;
        d.releasePort = true;
        d.quarantinePort = false;
    } else {
        d.freeDma = false;
        d.freePageTables = false;
        d.releasePort = false;
        d.quarantinePort = true;
    }
    return d;
}

// -----------------------------------------------------------------------------
// 3. SCSI SYNCHRONIZE CACHE(10) + REQUEST SENSE durability policy
// -----------------------------------------------------------------------------
enum class MscSyncOutcome : uint8_t {
    Ok = 0,
    RetryOnce = 2,
    Fail = 3,
};

struct SenseInfo {
    bool valid = false;
    uint8_t senseKey = 0;
    uint8_t asc = 0;
    uint8_t ascq = 0;
};

inline SenseInfo parseScsiSense(const uint8_t *sense, size_t len) {
    SenseInfo out{};
    if (!sense || len < 8) return out;
    const uint8_t resp = sense[0] & 0x7FU;
    if (resp == 0x70U && len >= 14U && sense[7] >= 6U) {
        out.valid = true;
        out.senseKey = sense[2] & 0x0FU;
        out.asc = sense[12];
        out.ascq = sense[13];
    } else if (resp == 0x72U) {
        out.valid = true;
        out.senseKey = sense[1] & 0x0FU;
        out.asc = sense[2];
        out.ascq = sense[3];
    }
    return out;
}

// Only during discovery, before the drive has been published. A medium
// change on a live root is never a retryable event.
inline bool initialMediaRetry(const SenseInfo &s) {
    return s.valid && ((s.senseKey == 6U && (s.asc == 0x28U || s.asc == 0x29U)) ||
                       (s.senseKey == 2U && s.asc == 4U && s.ascq == 1U));
}

// Linux drivers/usb/storage/usb.c delays the initial SCSI scan by 1 s.
// Give a bridge explicitly reporting 02/04/01 time to become ready.
// An empty peer port's enumeration timeout must not be our settling delay.
constexpr unsigned kMediaSettleMs = 1000;
inline unsigned initialRetryMs(const SenseInfo &s) {
    if (!initialMediaRetry(s)) return 0;
    return s.senseKey == 2U ? kMediaSettleMs : 150U;
}

// Match usb_stor_Bulk_transport() in drivers/usb/storage/transport.c.
// Only consume the extra status packet. Never repeat a CBW, data or write.
template<class Read>
inline int readBulkStatus(Read read) {
    bool stalled = false;
    int n = read(&stalled);
    if (n == 0) {
        stalled = false;
        n = read(&stalled);
    }
    if (n < 0 && stalled) n = read(&stalled);
    return n;
}

inline MscSyncOutcome evaluateMscSync(int scsiRc,
                                      bool senseOk,
                                      const uint8_t *sense,
                                      size_t senseLen,
                                      bool alreadyRetried) {
    if (scsiRc == 0) return MscSyncOutcome::Ok;
    if (scsiRc != 1 || !senseOk) return MscSyncOutcome::Fail;
    const SenseInfo s = parseScsiSense(sense, senseLen);
    if (!s.valid) return MscSyncOutcome::Fail;
    // Neither ILLEGAL REQUEST nor a medium change proves durable completion.
    // Retry only a current power-on / reset notification once.
    if (s.senseKey == 0x06U && s.asc == 0x29U && !alreadyRetried) {
        return MscSyncOutcome::RetryOnce;
    }
    return MscSyncOutcome::Fail;
}

// Shared SYNCHRONIZE CACHE(10) retry + durability counter driver used by both
// GaokunUsbStore.h and host failure-path tests. Increments flushSuccessCount
// only for a successful command.
template <typename SyncCmdFn, typename SenseCmdFn>
inline bool executeMscSync(SyncCmdFn &&runSync,
                           SenseCmdFn &&readSense,
                           uint32_t *flushSuccessCount = nullptr) {
    for (unsigned attempt = 0U; attempt < 2U; ++attempt) {
        const int rc = runSync();
        if (rc == 0) {
            if (flushSuccessCount) ++(*flushSuccessCount);
            return true;
        }
        uint8_t senseBuf[18] = {};
        bool senseOk = false;
        if (rc == 1) {
            senseOk = readSense(senseBuf, sizeof(senseBuf));
        }
        const MscSyncOutcome decision = evaluateMscSync(
            rc, senseOk, senseBuf, sizeof(senseBuf), attempt > 0U);
        if (decision == MscSyncOutcome::RetryOnce) {
            continue;
        }
        return false;
    }
    return false;
}

// -----------------------------------------------------------------------------
// 4. APPS_SMMU Context Bank selection & narrow 3-level 4 KiB Stage-1 tables
// -----------------------------------------------------------------------------
// SC8280XP APPS_SMMU reservations:
//   - CB0..CB99   : firmware/legacy platform banks
//   - CB100       : GaokunCover / usb2-mp + PR #9 external USB-C
//   - CB101..103  : Iris data, Iris firmware and ADSP
//   - CB104       : GaokunSlpi FastRPC (compute-cb@1, SID 0x0521)
//   - CB120..127  : firmware-active high banks (CB121..123, CB126 display/MP)
constexpr uint32_t kCbCover = 100;
constexpr uint32_t kCbIris = 101;
constexpr uint32_t kUsbStoreCbFirst = 105;
constexpr uint32_t kUsbStoreCbLast = 119;
constexpr uint32_t kAppsSmmuFaultBits = 0xC00001FEU;

inline bool isReservedAppsSmmuCb(uint32_t cb) {
    return cb < kUsbStoreCbFirst || cb > kUsbStoreCbLast;
}

// Both external ports arrive on CB6. Only move their exact, unique rule.
// Never inherit BYPASS or manufacture a new SMR for a missing stream ID.
inline int usbRoute(uint32_t sid, uint32_t count, const uint32_t *smr, const uint32_t *s2cr) {
    const unsigned slot = sid == 0x820U ? 6U : 7U;
    if (!smr || !s2cr || (sid != 0x820U && sid != 0x860U) || count <= slot || count > 256U ||
        smr[slot] != (0x80000000U | sid) || s2cr[slot] != 6U) return -1;
    for (unsigned i = 0; i < count; ++i) {
        const uint32_t m = smr[i];
        if (m == UINT32_MAX) return -1;
        if (i == slot || !(m >> 31)) continue;
        if (s2cr[i] == UINT32_MAX || !((m ^ sid) & ~(m >> 16) & 0x7fffU)) return -1;
    }
    return int(slot);
}

// Select an unused non-secure Stage-1 fault bank in [105, 119] on SC8280XP
// APPS_SMMU. Matches the real hardware idle bank signature (CBAR TYPE==2,
// VMID==0, SCTLR.M==0, non-RAZ/WI bank registers, zero pending faults) while
// excluding any bank targeted by an active S2CR or nested CBAR (TYPE==3).
inline int32_t selectFreeAppsSmmuCb(uint32_t numCb,
                                    uint32_t numSmrg,
                                    const uint32_t *smr,
                                    const uint32_t *s2cr,
                                    const uint32_t *cbar,
                                    const uint32_t *cbSctlr,
                                    const uint32_t *cbFsr) {
    if (!smr || !s2cr || !cbar || !cbSctlr || !cbFsr || numCb <= kUsbStoreCbFirst) {
        return -1;
    }
    if (numCb > 128U || !numSmrg || numSmrg > 256U) return -1;

    bool used[128] = {};
    for (uint32_t s = 0; s < numSmrg; ++s) {
        if (smr[s] == UINT32_MAX) return -1;
        if ((smr[s] & (1U << 31)) == 0U) continue;
        if (s2cr[s] == UINT32_MAX) return -1;
        const uint32_t type = (s2cr[s] >> 16) & 3U;
        const uint32_t idx = s2cr[s] & 0xFFU;
        if (type == 0U && idx < 128U) used[idx] = true;
    }
    for (uint32_t b = 0; b < numCb; ++b) {
        const uint32_t c = cbar[b];
        if (c == UINT32_MAX) return -1;
        if (((c >> 16) & 3U) == 3U) {
            const uint32_t nested = (c >> 8) & 0xFFU;
            if (nested < 128U) used[nested] = true;
        }
    }

    const uint32_t limit = (numCb - 1U < kUsbStoreCbLast) ? (numCb - 1U) : kUsbStoreCbLast;
    for (uint32_t cb = kUsbStoreCbFirst; cb <= limit; ++cb) {
        if (isReservedAppsSmmuCb(cb) || used[cb]) continue;
        const uint32_t c = cbar[cb];
        if (((c >> 16) & 3U) != 2U) continue;   // Idle S1-fault bank only
        if ((c & 0xFFU) != 0U) continue;        // VMID must be 0
        const uint32_t sctlr = cbSctlr[cb];
        const uint32_t fsr = cbFsr[cb];
        if (sctlr == 0U && fsr == 0U) continue; // XPU-masked RAZ/WI bank
        if ((sctlr & 1U) != 0U) continue;       // Translation already enabled
        if ((fsr & kAppsSmmuFaultBits) != 0U) continue;
        return static_cast<int32_t>(cb);
    }
    return -1;
}

// 4 KiB granule, T0SZ=28 (36-bit IA, 64 GiB VA space):
//   L1[5:0] = iova[35:30] (1 GiB each)
//   L2[8:0] = iova[29:21] (2 MiB each)
//   L3[8:0] = iova[20:12] (4 KiB leaf page)
// Page table buffer holds 5 contiguous 4 KiB pages:
//   page 0 = L1, pages 1..2 = L2 pool, pages 3..4 = L3 pool.
constexpr uint64_t kPtDescTable = 0x3ULL;
constexpr uint64_t kPtL3PageAttrs =
    (1ULL << 54) | // UXN
    (1ULL << 53) | // PXN
    (1ULL << 10) | // AF
    (3ULL << 8)  | // SH = Inner Shareable
    (1ULL << 6)  | // AP[2:1] = 01 (RW)
    0x3ULL;        // Valid L3 page descriptor (AttrIndx=0 -> MAIR0[7:0]=0xFF WB-RW)

inline bool buildArenaStage1Tables(uint64_t dmaPhys,
                                   uint64_t dmaBytes,
                                   uint64_t ptBasePhys,
                                   uint64_t *ptBaseVirt,
                                   uint32_t ptPages) {
    constexpr uint64_t kMaxIova = 1ULL << 36;
    if (!ptBaseVirt || ptPages < kArenaPtPages) return false;
    if ((dmaPhys & 0xFFFULL) != 0ULL || (dmaBytes & 0xFFFULL) != 0ULL || dmaBytes == 0ULL) {
        return false;
    }
    if ((ptBasePhys & 0xFFFULL) != 0ULL || ptBasePhys >= kMaxIova ||
        ptBasePhys + uint64_t(ptPages) * 4096ULL > kMaxIova) {
        return false;
    }
    if (dmaPhys >= kMaxIova || dmaBytes > kMaxIova - dmaPhys) return false;
    if (!dmaPhys || !ptBasePhys || dmaBytes > kDmaArenaBytes ||
        (dmaPhys < ptBasePhys + kArenaPtBytes && ptBasePhys < dmaPhys + dmaBytes)) return false;

    memset(ptBaseVirt, 0, size_t(kArenaPtBytes));

    uint64_t *l1 = ptBaseVirt;
    uint32_t nextL2Page = 1; // pages 1..2
    uint32_t nextL3Page = 3; // pages 3..4

    const uint64_t numPages = dmaBytes / 4096ULL;
    for (uint64_t p = 0; p < numPages; ++p) {
        const uint64_t pa = dmaPhys + p * 4096ULL;
        const uint32_t l1Idx = static_cast<uint32_t>((pa >> 30) & 0x3FULL);
        const uint32_t l2Idx = static_cast<uint32_t>((pa >> 21) & 0x1FFULL);
        const uint32_t l3Idx = static_cast<uint32_t>((pa >> 12) & 0x1FFULL);

        uint64_t l1Entry = l1[l1Idx];
        uint64_t *l2 = nullptr;
        if ((l1Entry & 0x3ULL) != kPtDescTable) {
            if (nextL2Page > 2U) return false;
            const uint64_t l2Phys = ptBasePhys + uint64_t(nextL2Page) * 4096ULL;
            l1[l1Idx] = l2Phys | kPtDescTable;
            l2 = ptBaseVirt + size_t(nextL2Page) * 512U;
            ++nextL2Page;
        } else {
            const uint64_t l2Phys = l1Entry & ~0xFFFULL;
            if (l2Phys < ptBasePhys) return false;
            const uint64_t pageOff = (l2Phys - ptBasePhys) / 4096ULL;
            if (pageOff < 1ULL || pageOff > 2ULL) return false;
            l2 = ptBaseVirt + size_t(pageOff) * 512U;
        }

        uint64_t l2Entry = l2[l2Idx];
        uint64_t *l3 = nullptr;
        if ((l2Entry & 0x3ULL) != kPtDescTable) {
            if (nextL3Page > 4U) return false;
            const uint64_t l3Phys = ptBasePhys + uint64_t(nextL3Page) * 4096ULL;
            l2[l2Idx] = l3Phys | kPtDescTable;
            l3 = ptBaseVirt + size_t(nextL3Page) * 512U;
            ++nextL3Page;
        } else {
            const uint64_t l3Phys = l2Entry & ~0xFFFULL;
            if (l3Phys < ptBasePhys) return false;
            const uint64_t pageOff = (l3Phys - ptBasePhys) / 4096ULL;
            if (pageOff < 3ULL || pageOff > 4ULL) return false;
            l3 = ptBaseVirt + size_t(pageOff) * 512U;
        }

        l3[l3Idx] = (pa & ~0xFFFULL) | kPtL3PageAttrs;
    }
    return true;
}

inline bool walkArenaStage1(const uint64_t *ptBaseVirt,
                            uint64_t ptBasePhys,
                            uint64_t iova,
                            uint64_t *outPa,
                            uint64_t *outDesc) {
    constexpr uint64_t kMaxIova = 1ULL << 36;
    if (!ptBaseVirt || iova >= kMaxIova) return false;
    const uint32_t l1Idx = static_cast<uint32_t>((iova >> 30) & 0x3FULL);
    const uint32_t l2Idx = static_cast<uint32_t>((iova >> 21) & 0x1FFULL);
    const uint32_t l3Idx = static_cast<uint32_t>((iova >> 12) & 0x1FFULL);

    const uint64_t l1Entry = ptBaseVirt[l1Idx];
    if ((l1Entry & 0x3ULL) != kPtDescTable) return false;
    const uint64_t l2Phys = l1Entry & ~0xFFFULL;
    if (l2Phys < ptBasePhys || (l2Phys - ptBasePhys) % 4096ULL != 0ULL) return false;
    const uint64_t l2Page = (l2Phys - ptBasePhys) / 4096ULL;
    if (l2Page < 1ULL || l2Page > 2ULL) return false;

    const uint64_t *l2 = ptBaseVirt + size_t(l2Page) * 512U;
    const uint64_t l2Entry = l2[l2Idx];
    if ((l2Entry & 0x3ULL) != kPtDescTable) return false;
    const uint64_t l3Phys = l2Entry & ~0xFFFULL;
    if (l3Phys < ptBasePhys || (l3Phys - ptBasePhys) % 4096ULL != 0ULL) return false;
    const uint64_t l3Page = (l3Phys - ptBasePhys) / 4096ULL;
    if (l3Page < 3ULL || l3Page > 4ULL) return false;

    const uint64_t *l3 = ptBaseVirt + size_t(l3Page) * 512U;
    const uint64_t l3Entry = l3[l3Idx];
    if ((l3Entry & 0x3ULL) != 0x3ULL) return false;
    if (outPa) *outPa = (l3Entry & 0x0000FFFFFFFFF000ULL) | (iova & 0xFFFULL);
    if (outDesc) *outDesc = l3Entry;
    return true;
}

// -----------------------------------------------------------------------------
// 5. exFAT directory entry-set checksum, validation & cyclic/overlap chain check
// -----------------------------------------------------------------------------
inline uint16_t readLe16(const uint8_t *p) {
    return static_cast<uint16_t>(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

inline uint32_t readLe32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline uint64_t readLe64(const uint8_t *p) {
    return uint64_t(readLe32(p)) | (uint64_t(readLe32(p + 4)) << 32);
}

inline void writeLe16(uint8_t *p, uint16_t v) {
    p[0] = uint8_t(v & 0xFFU);
    p[1] = uint8_t((v >> 8) & 0xFFU);
}

inline void writeLe32(uint8_t *p, uint32_t v) {
    p[0] = uint8_t(v & 0xFFU);
    p[1] = uint8_t((v >> 8) & 0xFFU);
    p[2] = uint8_t((v >> 16) & 0xFFU);
    p[3] = uint8_t((v >> 24) & 0xFFU);
}

inline void writeLe64(uint8_t *p, uint64_t v) {
    writeLe32(p, uint32_t(v & 0xFFFFFFFFULL));
    writeLe32(p + 4, uint32_t((v >> 32) & 0xFFFFFFFFULL));
}

// Microsoft exFAT Specification section 6.3.3.3 entry-set checksum.
inline uint16_t exfatEntrySetChecksum(const uint8_t *entries, uint32_t entryCount) {
    uint16_t sum = 0;
    const uint32_t bytes = entryCount * 32U;
    for (uint32_t i = 0; i < bytes; ++i) {
        if (i == 2U || i == 3U) continue; // SetChecksum field itself
        sum = static_cast<uint16_t>(((sum & 1U) ? 0x8000U : 0U) + (sum >> 1) + entries[i]);
    }
    return sum;
}

struct ExfatFileMatch {
    bool valid = false;
    bool noFatChain = false;
    uint32_t firstCluster = 0;
    uint64_t dataLength = 0;
};

inline bool matchAsciiUpperUtf16(const uint8_t *entrySet,
                                 uint32_t secondaryCount,
                                 uint8_t nameLength,
                                 const char *targetUpper) {
    const size_t targetLen = strlen(targetUpper);
    if (nameLength != targetLen || nameLength == 0) return false;
    uint32_t pos = 0;
    for (uint32_t s = 2; s <= secondaryCount && pos < nameLength; ++s) {
        const uint8_t *e = entrySet + size_t(s) * 32U;
        if (e[0] != 0xC1U) return false;
        for (uint32_t j = 0; j < 15U && pos < nameLength; ++j) {
            uint16_t ch = readLe16(e + 2U + j * 2U);
            if (ch >= 'a' && ch <= 'z') ch = static_cast<uint16_t>(ch - ('a' - 'A'));
            if (ch != static_cast<uint16_t>(static_cast<uint8_t>(targetUpper[pos]))) {
                return false;
            }
            ++pos;
        }
    }
    return pos == nameLength;
}

// Validates a complete exFAT File/Stream/Name entry set beginning at entrySet[0].
// Checks: 0x85 primary, SecondaryCount >= 2, exact SetChecksum, non-directory
// attributes, 0xC0 stream extension, valid cluster/length bounds, and filename.
inline ExfatFileMatch validateExfatFileEntrySet(const uint8_t *entrySet,
                                                uint32_t availableEntries,
                                                uint32_t clusterCount,
                                                uint64_t bytesPerCluster,
                                                const char *targetUpper) {
    ExfatFileMatch out{};
    if (!entrySet || availableEntries < 3U || !targetUpper || bytesPerCluster == 0ULL) {
        return out;
    }
    if (entrySet[0] != 0x85U) return out;
    const uint32_t secondaryCount = entrySet[1];
    if (secondaryCount < 2U || secondaryCount > 18U ||
        secondaryCount + 1U > availableEntries) {
        return out;
    }
    const uint16_t storedChecksum = readLe16(entrySet + 2);
    const uint16_t calcChecksum = exfatEntrySetChecksum(entrySet, secondaryCount + 1U);
    if (storedChecksum != calcChecksum) return out;

    const uint16_t fileAttrs = readLe16(entrySet + 4);
    if ((fileAttrs & 0x0011U) != 0U) return out; // Reject read-only files and directories

    const uint8_t *stream = entrySet + 32;
    if (stream[0] != 0xC0U) return out;
    const uint8_t generalFlags = stream[1];
    if (generalFlags != 1U && generalFlags != 3U) return out; // AllocationPossible must be set
    const bool noFatChain = (generalFlags & 0x02U) != 0U;
    const uint8_t nameLength = stream[3];
    const uint32_t expectedNameEntries = (uint32_t(nameLength) + 14U) / 15U;
    if (nameLength == 0U || secondaryCount < 1U + expectedNameEntries) return out;

    const uint64_t validDataLen = readLe64(stream + 8);
    const uint32_t firstCluster = readLe32(stream + 20);
    const uint64_t dataLen = readLe64(stream + 24);
    if (dataLen == 0ULL || validDataLen != dataLen) return out;
    if (firstCluster < 2U || uint64_t(firstCluster) >= 2ULL + uint64_t(clusterCount)) {
        return out;
    }
    const uint64_t maxVolumeBytes = uint64_t(clusterCount) * bytesPerCluster;
    if (dataLen > maxVolumeBytes) return out;

    if (!matchAsciiUpperUtf16(entrySet, secondaryCount, nameLength, targetUpper)) {
        return out;
    }

    out.valid = true;
    out.noFatChain = noFatChain;
    out.firstCluster = firstCluster;
    out.dataLength = dataLen;
    return out;
}

struct ClusterExtent {
    uint32_t startCluster = 0;
    uint32_t clusterCount = 0;
};

inline bool clusterAlreadySeen(const ClusterExtent *extents,
                               uint32_t extentCount,
                               uint32_t cluster) {
    for (uint32_t i = 0; i < extentCount; ++i) {
        const uint64_t lo = extents[i].startCluster;
        const uint64_t hi = lo + extents[i].clusterCount;
        if (uint64_t(cluster) >= lo && uint64_t(cluster) < hi) return true;
    }
    return false;
}

// Builds coalesced cluster extents while rejecting out-of-range clusters,
// bad-cluster markers, premature EOF, overflowed extent arrays, and overlapping
// or cyclic cluster chains.
template <typename ReadFatFn>
inline bool buildValidatedExfatChain(uint32_t firstCluster,
                                     bool noFatChain,
                                     uint64_t dataLength,
                                     uint64_t bytesPerCluster,
                                     uint32_t clusterCount,
                                     ClusterExtent *extents,
                                     uint32_t maxExtents,
                                     uint32_t *outExtentCount,
                                     ReadFatFn &&readFat) {
    if (!extents || maxExtents == 0U || !outExtentCount ||
        bytesPerCluster == 0ULL || dataLength == 0ULL || clusterCount == 0U) {
        return false;
    }
    const uint64_t neededClusters = 1ULL + (dataLength - 1ULL) / bytesPerCluster;
    if (neededClusters == 0ULL || neededClusters > uint64_t(clusterCount)) return false;

    const uint64_t maxCluster = 2ULL + uint64_t(clusterCount);
    if (firstCluster < 2U || uint64_t(firstCluster) >= maxCluster) return false;

    if (noFatChain) {
        if (uint64_t(firstCluster) + neededClusters > maxCluster) return false;
        extents[0].startCluster = firstCluster;
        extents[0].clusterCount = static_cast<uint32_t>(neededClusters);
        *outExtentCount = 1U;
        return true;
    }

    uint32_t count = 0;
    uint32_t cur = firstCluster;
    uint64_t collected = 0;

    while (collected < neededClusters) {
        if (cur < 2U || uint64_t(cur) >= maxCluster) return false;
        if (clusterAlreadySeen(extents, count, cur)) return false; // cycle/overlap

        if (count > 0U &&
            uint64_t(extents[count - 1U].startCluster) + extents[count - 1U].clusterCount == cur) {
            ++extents[count - 1U].clusterCount;
        } else {
            if (count >= maxExtents) return false;
            extents[count].startCluster = cur;
            extents[count].clusterCount = 1U;
            ++count;
        }
        ++collected;

        uint32_t next = 0;
        if (!readFat(cur, &next)) return false;
        if (collected == neededClusters) {
            if (next < 0xFFFFFFF8U) return false;
            break;
        }
        if (next == 0xFFFFFFF7U || next >= 0xFFFFFFF8U || next < 2U || uint64_t(next) >= maxCluster) {
            return false; // bad cluster or premature EOF
        }
        cur = next;
    }

    *outExtentCount = count;
    return true;
}

struct PhysicalExtent {
    uint64_t physLba512 = 0;
    uint64_t count512 = 0;
};

// Converts validated exFAT cluster extents into physical 512-byte LBA extents
// strictly bounded within [heapStart512, partEnd512) and covering exactly
// want512 sectors.
inline bool clustersToPhysicalExtents(const ClusterExtent *clusters,
                                      uint32_t clusterExtentCount,
                                      uint64_t want512,
                                      uint64_t clusterSec512,
                                      uint64_t heapStart512,
                                      uint64_t partEnd512,
                                      PhysicalExtent *outExtents,
                                      uint32_t maxOut,
                                      uint32_t *outCount) {
    if (!clusters || !outExtents || !outCount || clusterExtentCount == 0U ||
        clusterExtentCount > maxOut || want512 == 0ULL || clusterSec512 == 0ULL ||
        heapStart512 >= partEnd512) {
        return false;
    }
    uint64_t remaining = want512;
    uint32_t produced = 0U;
    for (uint32_t i = 0U; i < clusterExtentCount && remaining > 0ULL; ++i) {
        const uint32_t sc = clusters[i].startCluster;
        const uint32_t cc = clusters[i].clusterCount;
        if (sc < 2U || cc == 0U) return false;
        const uint64_t relClusters = uint64_t(sc - 2U);
        if (relClusters > (UINT64_MAX - heapStart512) / clusterSec512) return false;
        const uint64_t physLba = heapStart512 + relClusters * clusterSec512;
        if (uint64_t(cc) > UINT64_MAX / clusterSec512) return false;
        const uint64_t fullSec = uint64_t(cc) * clusterSec512;
        if (physLba >= partEnd512 || fullSec > partEnd512 - physLba) return false;
        const uint64_t take = fullSec < remaining ? fullSec : remaining;
        outExtents[produced].physLba512 = physLba;
        outExtents[produced].count512 = take;
        ++produced;
        remaining -= take;
    }
    if (remaining != 0ULL) return false;
    *outCount = produced;
    return true;
}

// -----------------------------------------------------------------------------
// 6. Virtual GPT synthesis & dual-header CRC32 verification
// -----------------------------------------------------------------------------
constexpr uint64_t kVgptDataLba = 2048ULL;
constexpr uint64_t kVgptTailSectors = 64ULL;

inline uint32_t crc32Ieee(const uint8_t *data, size_t len) {
    uint32_t crc = 0xFFFFFFFFU;
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
        }
    }
    return crc ^ 0xFFFFFFFFU;
}

inline uint32_t crc32Update(uint32_t crc, const uint8_t *data, size_t len) {
    for (size_t i = 0; i < len; ++i) {
        crc ^= data[i];
        for (int b = 0; b < 8; ++b) {
            crc = (crc & 1U) ? ((crc >> 1) ^ 0xEDB88320U) : (crc >> 1);
        }
    }
    return crc;
}

struct VirtualGpt {
    bool hasEsp = false;
    uint64_t totalBlocks = 0;
    uint64_t espVirtStart512 = 0;
    uint8_t mbr[512] = {};
    uint8_t priHdr[512] = {};
    uint8_t bakHdr[512] = {};
    uint8_t entry0[512] = {};
};

inline bool buildVirtualGpt(uint64_t rawSectors,
                            const uint8_t storeGuidLe[16],
                            uint64_t espCount512,
                            VirtualGpt *out) {
    if (!out || !storeGuidLe || rawSectors == 0ULL) return false;
    if (rawSectors > UINT64_MAX - kVgptDataLba - kVgptTailSectors - 8ULL) return false;
    memset(out, 0, sizeof(*out));

    const uint64_t dataEnd = kVgptDataLba + rawSectors;
    if (espCount512 >= 64ULL) {
        const uint64_t espVirt = (dataEnd + 7ULL) & ~7ULL;
        if (espCount512 > UINT64_MAX - espVirt - kVgptTailSectors) return false;
        out->hasEsp = true;
        out->espVirtStart512 = espVirt;
        out->totalBlocks = espVirt + espCount512 + kVgptTailSectors;
    } else {
        out->hasEsp = false;
        out->espVirtStart512 = 0ULL;
        out->totalBlocks = dataEnd + kVgptTailSectors;
    }

    // Protective MBR at LBA 0.
    out->mbr[446 + 4] = 0xEEU;
    writeLe32(out->mbr + 446 + 8, 1U);
    const uint64_t mbrSpan = out->totalBlocks - 1ULL;
    writeLe32(out->mbr + 446 + 12, mbrSpan > 0xFFFFFFFFULL ? 0xFFFFFFFFU : uint32_t(mbrSpan));
    out->mbr[510] = 0x55U;
    out->mbr[511] = 0xAAU;

    // Entry 0: Apple APFS container ("macOS") matching storeGuidLe.
    static constexpr uint8_t kApfsTypeLe[16] = {
        0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
        0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC,
    };
    memcpy(out->entry0 + 0, kApfsTypeLe, 16);
    memcpy(out->entry0 + 16, storeGuidLe, 16);
    writeLe64(out->entry0 + 32, kVgptDataLba);
    writeLe64(out->entry0 + 40, dataEnd - 1ULL);
    static constexpr char kPartName[] = "macOS";
    for (size_t i = 0; i < 5; ++i) {
        writeLe16(out->entry0 + 56 + i * 2, static_cast<uint16_t>(kPartName[i]));
    }

    // Optional Entry 1: read-only companion FAT32 MAC27EFI (Microsoft Basic Data GUID
    // so diskarbitrationd can mount it and Wi-Fi firmware loads from rdisk0s2).
    if (out->hasEsp) {
        static constexpr uint8_t kBasicDataTypeLe[16] = {
            0xA2, 0xA0, 0xD0, 0xEB, 0xE5, 0xB9, 0x33, 0x44,
            0x87, 0xC0, 0x68, 0xB6, 0xB7, 0x26, 0x99, 0xC7,
        };
        uint8_t *e1 = out->entry0 + 128;
        memcpy(e1 + 0, kBasicDataTypeLe, 16);
        memcpy(e1 + 16, storeGuidLe, 16);
        e1[16] ^= 0xA5U;
        writeLe64(e1 + 32, out->espVirtStart512);
        writeLe64(e1 + 40, out->espVirtStart512 + espCount512 - 1ULL);
        static constexpr char kEspName[] = "MAC27EFI";
        for (size_t i = 0; i < 8; ++i) {
            writeLe16(e1 + 56 + i * 2, static_cast<uint16_t>(kEspName[i]));
        }
    }

    uint32_t crc = 0xFFFFFFFFU;
    crc = crc32Update(crc, out->entry0, 512);
    static constexpr uint8_t kZero64[64] = {};
    for (unsigned i = 0; i < (31U * 512U) / sizeof(kZero64); ++i) {
        crc = crc32Update(crc, kZero64, sizeof(kZero64));
    }
    const uint32_t arrayCrc = ~crc;

    // Primary GPT header at LBA 1.
    memcpy(out->priHdr + 0, "EFI PART", 8);
    writeLe32(out->priHdr + 8, 0x00010000U);
    writeLe32(out->priHdr + 12, 92U);
    writeLe64(out->priHdr + 24, 1ULL);
    writeLe64(out->priHdr + 32, out->totalBlocks - 1ULL);
    writeLe64(out->priHdr + 40, kVgptDataLba);
    writeLe64(out->priHdr + 48, out->totalBlocks - 34ULL);
    memcpy(out->priHdr + 56, storeGuidLe, 16);
    out->priHdr[56] ^= 0x5AU;
    writeLe64(out->priHdr + 72, 2ULL);
    writeLe32(out->priHdr + 80, 128U);
    writeLe32(out->priHdr + 84, 128U);
    writeLe32(out->priHdr + 88, arrayCrc);
    writeLe32(out->priHdr + 16, crc32Ieee(out->priHdr, 92));

    // Backup GPT header at LBA totalBlocks - 1.
    memcpy(out->bakHdr, out->priHdr, 512);
    writeLe32(out->bakHdr + 16, 0U);
    writeLe64(out->bakHdr + 24, out->totalBlocks - 1ULL);
    writeLe64(out->bakHdr + 32, 1ULL);
    writeLe64(out->bakHdr + 72, out->totalBlocks - 33ULL);
    writeLe32(out->bakHdr + 16, crc32Ieee(out->bakHdr, 92));
    return true;
}

inline bool readVirtualGptSector(const VirtualGpt &g, uint64_t lba, uint8_t out[512]) {
    if (!out || g.totalBlocks < 68ULL || lba >= g.totalBlocks) return false;
    if (lba == 0ULL) {
        memcpy(out, g.mbr, 512);
        return true;
    }
    if (lba == 1ULL) {
        memcpy(out, g.priHdr, 512);
        return true;
    }
    if (lba == 2ULL || lba == g.totalBlocks - 33ULL) {
        memcpy(out, g.entry0, 512);
        return true;
    }
    if ((lba > 2ULL && lba < 34ULL) ||
        (lba > g.totalBlocks - 33ULL && lba < g.totalBlocks - 1ULL)) {
        memset(out, 0, 512);
        return true;
    }
    if (lba == g.totalBlocks - 1ULL) {
        memcpy(out, g.bakHdr, 512);
        return true;
    }
    return false;
}

inline bool verifyGptHeaderCrc(const uint8_t hdr[512]) {
    if (!hdr || memcmp(hdr, "EFI PART", 8) != 0) return false;
    const uint32_t hdrSize = readLe32(hdr + 12);
    if (hdrSize < 92U || hdrSize > 512U) return false;
    uint8_t copy[512];
    memcpy(copy, hdr, hdrSize);
    writeLe32(copy + 16, 0U);
    return crc32Ieee(copy, hdrSize) == readLe32(hdr + 16);
}

inline bool verifyVirtualGpt(const VirtualGpt &g,
                             uint64_t expectedRawSectors,
                             const uint8_t expectedStoreGuidLe[16],
                             uint64_t expectedEspCount512 = 0ULL) {
    if (!expectedStoreGuidLe || expectedRawSectors == 0ULL || g.totalBlocks < 68ULL) return false;
    if (g.mbr[510] != 0x55U || g.mbr[511] != 0xAAU || g.mbr[446 + 4] != 0xEEU ||
        readLe32(g.mbr + 446 + 8) != 1U) {
        return false;
    }
    if (!verifyGptHeaderCrc(g.priHdr) || !verifyGptHeaderCrc(g.bakHdr)) return false;

    const uint64_t backupHdrLba = g.totalBlocks - 1ULL;
    const uint64_t backupEntLba = g.totalBlocks - 33ULL;
    const uint64_t firstUsable = kVgptDataLba;
    const uint64_t lastUsable = g.totalBlocks - 34ULL;

    if (readLe32(g.priHdr + 12) != 92U || readLe32(g.bakHdr + 12) != 92U) return false;
    if (readLe64(g.priHdr + 24) != 1ULL || readLe64(g.priHdr + 32) != backupHdrLba) return false;
    if (readLe64(g.bakHdr + 24) != backupHdrLba || readLe64(g.bakHdr + 32) != 1ULL) return false;
    if (readLe64(g.priHdr + 40) != firstUsable || readLe64(g.priHdr + 48) != lastUsable) return false;
    if (readLe64(g.bakHdr + 40) != firstUsable || readLe64(g.bakHdr + 48) != lastUsable) return false;
    if (memcmp(g.priHdr + 56, g.bakHdr + 56, 16) != 0) return false;
    if (readLe64(g.priHdr + 72) != 2ULL || readLe64(g.bakHdr + 72) != backupEntLba) return false;
    if (readLe32(g.priHdr + 80) != 128U || readLe32(g.priHdr + 84) != 128U) return false;
    if (readLe32(g.bakHdr + 80) != 128U || readLe32(g.bakHdr + 84) != 128U) return false;

    // Verify both primary and backup 32-sector entry arrays match header ArrayCRC.
    uint32_t priCrc = 0xFFFFFFFFU;
    uint32_t bakCrc = 0xFFFFFFFFU;
    uint8_t sec[512];
    for (uint64_t i = 0; i < 32ULL; ++i) {
        if (!readVirtualGptSector(g, 2ULL + i, sec)) return false;
        priCrc = crc32Update(priCrc, sec, 512);
        if (!readVirtualGptSector(g, backupEntLba + i, sec)) return false;
        bakCrc = crc32Update(bakCrc, sec, 512);
    }
    const uint32_t wantArrayCrc = readLe32(g.priHdr + 88);
    if (~priCrc != wantArrayCrc || ~bakCrc != wantArrayCrc ||
        readLe32(g.bakHdr + 88) != wantArrayCrc) {
        return false;
    }

    // Verify entry 0 matches Apple APFS "macOS" with expectedStoreGuidLe & bounds.
    static constexpr uint8_t kApfsTypeLe[16] = {
        0xEF, 0x57, 0x34, 0x7C, 0x00, 0x00, 0xAA, 0x11,
        0xAA, 0x11, 0x00, 0x30, 0x65, 0x43, 0xEC, 0xAC,
    };
    const uint64_t e0Start = readLe64(g.entry0 + 32);
    const uint64_t e0End = readLe64(g.entry0 + 40);
    if (memcmp(g.entry0 + 0, kApfsTypeLe, 16) != 0 ||
        memcmp(g.entry0 + 16, expectedStoreGuidLe, 16) != 0 ||
        e0Start != kVgptDataLba || e0End != kVgptDataLba + expectedRawSectors - 1ULL ||
        e0End > lastUsable) {
        return false;
    }

    const uint8_t *e1 = g.entry0 + 128;
    if (expectedEspCount512 >= 64ULL) {
        if (!g.hasEsp) return false;
        const uint64_t e1Start = readLe64(e1 + 32);
        const uint64_t e1End = readLe64(e1 + 40);
        if (e1Start <= e0End || e1End != e1Start + expectedEspCount512 - 1ULL ||
            e1End > lastUsable) {
            return false;
        }
    } else {
        for (size_t i = 0; i < 128; ++i) {
            if (e1[i] != 0U) return false;
        }
    }
    return true;
}

} // namespace GaokunUsbStoreCore
