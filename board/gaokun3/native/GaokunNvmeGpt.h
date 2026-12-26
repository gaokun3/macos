// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunNvme.h"
#include "GaokunImages.h"
#include "../storage/Apfs.h"

namespace GaokunNvme {
inline uint32_t crc32Update(uint32_t crc, const uint8_t *p, unsigned count) {
    while (count--) {
        crc ^= *p++;
        for (unsigned b = 0; b < 8; ++b)
            crc = (crc >> 1) ^ ((crc & 1U) ? 0xedb88320U : 0U);
    }
    return crc;
}

inline uint64_t wordPair(const uint32_t *p) {
    return p[0] | (uint64_t(p[1]) << 32);
}

// Apple_APFS GUID 7C3457EF-0000-11AA-AA11-00306543ECAC in GPT byte order.
inline bool appleApfsType(const uint32_t *entry) {
    return wordPair(entry) == 0x11aa00007c3457efULL &&
           wordPair(entry + 2) == 0xacec4365300011aaULL;
}

// Match exact UTF-16LE partition name "macOS-Data" (bytes 56..127 of GPT entry).
inline bool isMacosDataName(const uint8_t *entryBytes) {
#if GK3_SHARED_APFS
    static constexpr char kName[] = "macOS";
#else
    static constexpr char kName[] = "macOS-Data";
#endif
    for (unsigned i = 0; i < sizeof(kName) - 1; ++i) {
        const uint16_t ch = static_cast<uint16_t>(uint16_t(entryBytes[56 + i * 2]) |
                            (uint16_t(entryBytes[56 + i * 2 + 1]) << 8));
        if (ch != uint16_t(kName[i])) return false;
    }
    const uint16_t nul = static_cast<uint16_t>(uint16_t(entryBytes[56 + (sizeof(kName) - 1) * 2]) |
                         (uint16_t(entryBytes[56 + (sizeof(kName) - 1) * 2 + 1]) << 8));
    return nul == 0;
}

template <typename Bus>
const char *probeGpt(Bus &bus, Report &r, uint32_t *pages) {
    auto *data = pages + 2048;
    auto *bytes = reinterpret_cast<uint8_t *>(data);
    Queue<Bus> q{bus, r, pages};
    const char *err;
    if ((err = q.read(0))) return err;
    if (bytes[510] == 0x55 && bytes[511] == 0xaa) {
        for (unsigned i = 446; i < 510; i += 16)
            if (bytes[i + 4] == 0xee &&
                bytes[i + 8] == 1 && !bytes[i + 9] && !bytes[i + 10] && !bytes[i + 11]) r.protective = true;
    }
    if ((err = q.read(1))) return err;
    if (memcmp(bytes, "EFI PART", 8)) return "no-gpt";
    const unsigned size = data[3];
    if (size < 92 || size > r.sector || wordPair(data + 6) != 1 ||
        wordPair(data + 8) != r.blocks - 1) return "header";
    const uint32_t expected = data[4];
    data[4] = 0;
    if (~crc32Update(UINT32_MAX, bytes, size) != expected) return "header-crc";
    const uint64_t first = wordPair(data + 10), last = wordPair(data + 12), table = wordPair(data + 18);
    const uint32_t count = data[20], stride = data[21], arrayCrc = data[22];
    if (stride != 128 || !count || count > 1024) return "entry-format";
    const unsigned entryBytes = count * stride;
    unsigned remaining = entryBytes;
    const unsigned sectors = (remaining + r.sector - 1) / r.sector;
    if (r.blocks<68 || first > last || last >= r.blocks - 1 || table < 2 || table >= first ||
        sectors > first - table || sectors > r.blocks - 2 - last) return "layout";
    uint8_t diskGuid[16];
    memcpy(diskGuid, bytes + 56, sizeof(diskGuid));
    r.headerOk = true;

    uint64_t rwLo = 0, rwBlocks = 0;
    uint32_t rwSlot = 0;
    r.rwMatches = 0;
    r.espStart = r.espSlot = r.logCluster = r.logFile = 0;
    r.espWritable = false;
    r.logEsp = false;
    r.systemMask = 0;
    r.writeEnable = false;
    r.writeStart = 0;
    r.writeBlocks = 0;
    r.writeSlot = 0;

    uint32_t crc = UINT32_MAX;
    for (unsigned i = 0; i < sectors; ++i) {
        if ((err = q.read(table + i))) return err;
        const unsigned used = remaining < r.sector ? remaining : r.sector;
        crc = crc32Update(crc, bytes, used);
        for (unsigned j = 0; j < used / 4; j += stride / 4) {
            if (!(wordPair(data + j) | wordPair(data + j + 2))) continue;
            const uint64_t lo = wordPair(data + j + 8), hi = wordPair(data + j + 10);
            if (lo < first || hi > last || lo > hi) return "entry-range";
            const unsigned slot = (i * r.sector + j * 4) / stride + 1;
            const uint8_t *eb = reinterpret_cast<const uint8_t *>(data + j);
            if (wordPair(data + j) == 0x11d2f81fc12a7328ULL &&
                wordPair(data + j + 2) == 0x3bc93ec9a0004bbaULL &&
                wordPair(data + j + 4) == 0x422d031c2064b796ULL &&
                wordPair(data + j + 6) == 0x5c2d83e531a3fcbaULL) {
                if (r.logEsp || hi-lo+1!=Log::espSize) return "invalid-esp";
                r.logEsp=true;
                r.espStart=lo;
                r.espSlot=slot;
            }
            if (r.partitions < kMaxParts)
                r.parts[r.partitions] = {lo, hi - lo + 1, slot, nullptr};
            ++r.partitions;
#if GK3_SHARED_APFS
            if (appleApfsType(data+j) && isMacosDataName(eb) && !memcmp(eb+16,GkImages::storeGuid,16)) {
#else
            if (slot>=6 && slot<=8) {
                const auto &im=GkImages::volumes[slot-6];
                if (im.index!=slot || im.first!=lo || hi-lo+1!=im.sectors ||
                    !appleApfsType(data+j) || memcmp(eb+16,im.guid,16)) return "wrong-system";
                r.systemMask |= 1u << (slot-6);
            }
            if (slot == 9 && lo == kDataLba && dataSizeAllowed(hi - lo + 1) &&
                appleApfsType(data+j) && isMacosDataName(eb) &&
                wordPair(data+j+4) == 0x487c7c5d6aea14ceULL &&
                wordPair(data+j+6) == 0x8a7250683e1f08a6ULL) {
#endif
                ++r.rwMatches;
                rwSlot = slot;
                rwLo = lo;
                rwBlocks = hi - lo + 1;
            }
        }
        remaining -= used;
    }
    r.arrayOk = (~crc == arrayCrc);
    if (!r.arrayOk) return "array-crc";

    // Verify the backup GPT before allowing any write capability. The primary
    // header's BackupLBA/last-usable checks alone do not authenticate the copy
    // that firmware may fall back to after an interrupted metadata update.
    const uint64_t backupHeaderLba = r.blocks - 1;
    const uint64_t backupTableLba = backupHeaderLba - sectors;
    if ((err = q.read(backupHeaderLba))) return err;
    const uint32_t backupExpected = data[4];
    if (memcmp(bytes, "EFI PART", 8) || data[3] != size ||
        wordPair(data + 6) != backupHeaderLba || wordPair(data + 8) != 1 ||
        wordPair(data + 10) != first || wordPair(data + 12) != last ||
        memcmp(bytes + 56, diskGuid, sizeof(diskGuid)) ||
        wordPair(data + 18) != backupTableLba || data[20] != count ||
        data[21] != stride || data[22] != arrayCrc) return "backup-header-fields";
    data[4] = 0;
    if (~crc32Update(UINT32_MAX, bytes, size) != backupExpected) return "backup-header-crc";
    uint32_t backupCrc = UINT32_MAX;
    unsigned backupRemaining = entryBytes;
    for (unsigned i = 0; i < sectors; ++i) {
        if ((err = q.read(backupTableLba + i))) return err;
        const unsigned used = backupRemaining < r.sector ? backupRemaining : r.sector;
        backupCrc = crc32Update(backupCrc, bytes, used);
        backupRemaining -= used;
    }
    if (~backupCrc != arrayCrc) {
        r.arrayOk = false;
        return "backup-array-crc";
    }
    if (!r.protective) return "gpt-ok";

    #if !GK3_SHARED_APFS
    if (r.systemMask != 7) return "layout-mismatch";
#endif
    if (r.partitions>kMaxParts || !r.logEsp ||
        !rwSlot || r.rwMatches!=1) return "layout-mismatch";
    for (unsigned i=0;i<r.partitions;++i) {
        const auto &a=r.parts[i];
        for (unsigned j=0;j<i;++j) {
            const auto &b=r.parts[j];
            if (a.start<b.start+b.blocks && b.start<a.start+a.blocks) return "overlap";
        }
    }
    // Enable writes ONLY on the unique, non-overlapping Apple_APFS "macOS-Data" container
    // when explicitly requested by gaokun-nvme-rw=1 and verified to hold NXSB superblock.
    if (!r.rwRequested) return "shared-store-disabled";
    if (rwBlocks!=kSharedImageSectors) return "store-size";
    if (r.rwRequested && r.partitions <= kMaxParts && r.rwMatches == 1 && rwSlot && rwBlocks==kSharedImageSectors) {
        bool overlap = false;
        for (uint32_t i = 0; i < r.partitions; ++i) {
            const auto &p = r.parts[i];
            if (p.index == rwSlot) continue;
            if (p.start < rwLo + rwBlocks && rwLo < p.start + p.blocks) {
                overlap = true;
                break;
            }
        }
        if (!overlap) {
            // A failed command may leave an outstanding CQE. Never publish
            // the live queue after a timeout or a mismatched completion.
            if ((err = q.read(rwLo, 8))) return err;
#if GK3_SHARED_APFS
            if (!GkApfs::valid(data,rwBlocks) || wordPair(data+10)!=rwBlocks/8 ||
                memcmp(bytes+72,GkImages::storeId,16)) return "wrong-shared-store";
            // The three volume UUIDs are authenticated separately at mount.
            r.systemMask=7;
            {
#else
            static constexpr uint8_t dataId[]={0x65,0xab,0x08,0x94,0x3a,0xb2,0x44,0x74,0x97,0x25,0x82,0x26,0x68,0xb4,0x73,0xd9};
            // Reject a GPT-only expansion with the old 32 GiB APFS store.
            if (GkApfs::valid(data, rwBlocks) && !memcmp(bytes+72,dataId,16) &&
                (rwBlocks == kDataSectors || wordPair(data+10) == rwBlocks/8)) {
#endif
                r.writeStart = rwLo;
                r.writeBlocks = rwBlocks;
                r.writeSlot = rwSlot;
                r.writeEnable = true;
            }
        }
    }
    return r.serve ? r.serve(r, pages) : "gpt-ok";
}
} // namespace GaokunNvme
