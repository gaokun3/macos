// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunWifiFw.h: Pure read-only FAT32 parser for loading WCN6855 firmware
// blobs (amss.bin, m3.bin, board-2.bin, regdb.bin) from this board's MAC27EFI
// partition (p5:/WIFI_FW/) without requiring macOS sudo or auto-mount.
// Zero XNU/IOKit dependencies; host-testable under ASan/UBSan.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::wifi::fw {

constexpr uint32_t kSectorBytes = 512U;
constexpr uint32_t kMaxClusterBytes = 32768U;
constexpr uint32_t kFatCacheBytes = 4096U;
constexpr uint32_t kMaxRunBytes = 262144U;
constexpr uint32_t kMaxDirClusters = 64U;
constexpr uint32_t kMaxNameLen = 63U;

// Matches GaokunBootLog.h and tools/_lib/device_install.py MAC27EFI BPB identity.
constexpr uint32_t kMac27EfiSerial = 0x9865fa98U;
constexpr char kMac27EfiLabel[19] = {
    'M','A','C','2','7','E','F','I',' ',' ',' ',
    'F','A','T','3','2',' ',' ',' '
};

enum Status : int {
    Ok = 0,
    ErrIo = -1,
    ErrBpb = -2,
    ErrNotFound = -3,
    ErrSize = -4,
    ErrAlloc = -5,
    ErrChain = -6,
    ErrParam = -7,
};

struct Bpb {
    uint32_t bytesPerSec;
    uint32_t secPerClus;
    uint32_t clusBytes;
    uint32_t reservedSec;
    uint32_t numFats;
    uint32_t fatSizeSec;
    uint32_t rootClus;
    uint32_t totalSec;
    uint64_t dataStartLba;
    uint32_t maxCluster;
};

struct DirEntry {
    uint32_t firstCluster;
    uint32_t size;
    bool isDir;
};

// Heap-allocatable scratchpad to keep kernel stack frames minimal.
struct Workspace {
    uint8_t fatCache[kFatCacheBytes];
    uint64_t fatCacheOff;
    bool fatCacheValid;
    uint8_t clusBuf[kMaxClusterBytes];
};

inline uint16_t rd16(const uint8_t *p) {
    return static_cast<uint16_t>(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

inline uint32_t rd32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline char asciiLower(char c) {
    return (c >= 'A' && c <= 'Z') ? static_cast<char>(c - 'A' + 'a') : c;
}

inline bool asciiEqCase(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (asciiLower(*a) != asciiLower(*b)) return false;
        ++a;
        ++b;
    }
    return *a == '\0' && *b == '\0';
}

inline uint8_t shortNameChecksum(const uint8_t shortName[11]) {
    uint8_t sum = 0U;
    for (unsigned i = 0; i < 11U; ++i) {
        sum = static_cast<uint8_t>(((sum & 1U) ? 0x80U : 0U) + (sum >> 1) + shortName[i]);
    }
    return sum;
}

inline void formatShortName(const uint8_t raw[11], char out[13]) {
    unsigned len = 0U;
    unsigned baseEnd = 8U;
    while (baseEnd > 0U && raw[baseEnd - 1U] == ' ') --baseEnd;
    for (unsigned i = 0U; i < baseEnd; ++i) out[len++] = static_cast<char>(raw[i]);
    unsigned extEnd = 3U;
    while (extEnd > 0U && raw[8U + extEnd - 1U] == ' ') --extEnd;
    if (extEnd > 0U) {
        out[len++] = '.';
        for (unsigned i = 0U; i < extEnd; ++i) out[len++] = static_cast<char>(raw[8U + i]);
    }
    out[len] = '\0';
}

inline bool parseBpb(const uint8_t sec[kSectorBytes], Bpb &out, bool requireMac27Efi = true) {
    if (!sec) return false;
    if (sec[510] != 0x55U || sec[511] != 0xAAU) return false;
    const uint32_t bps = rd16(sec + 11);
    const uint32_t spc = sec[13];
    const uint32_t rsvd = rd16(sec + 14);
    const uint32_t nfats = sec[16];
    const uint32_t rootEnt = rd16(sec + 17);
    const uint32_t tot16 = rd16(sec + 19);
    const uint32_t fsz16 = rd16(sec + 22);
    const uint32_t tot32 = rd32(sec + 32);
    const uint32_t fsz32 = rd32(sec + 36);
    const uint32_t rootClus = rd32(sec + 44);
    const uint32_t serial = rd32(sec + 67);

    if (bps != kSectorBytes) return false;
    if (spc == 0U || spc > 64U || (spc & (spc - 1U)) != 0U) return false;
    const uint32_t clusBytes = bps * spc;
    if (clusBytes > kMaxClusterBytes) return false;
    if (rsvd == 0U || nfats != 2U || rootEnt != 0U || tot16 != 0U || fsz16 != 0U) return false;
    if (fsz32 == 0U || rootClus < 2U) return false;
    if (requireMac27Efi) {
        if (serial != kMac27EfiSerial) return false;
        if (memcmp(sec + 71, kMac27EfiLabel, sizeof(kMac27EfiLabel)) != 0) return false;
    }

    const uint64_t dataStart = uint64_t(rsvd) + uint64_t(nfats) * uint64_t(fsz32);
    if (tot32 <= dataStart) return false;
    const uint64_t dataSecs = uint64_t(tot32) - dataStart;
    const uint64_t clusCount = dataSecs / spc;
    if (clusCount < 2ULL) return false;
    const uint64_t fatMaxEntries = (uint64_t(fsz32) * bps) / 4ULL;
    const uint64_t dataMaxClus = 1ULL + clusCount;
    const uint64_t fatMaxClus = (fatMaxEntries > 0ULL) ? (fatMaxEntries - 1ULL) : 0ULL;
    const uint64_t maxClus64 = (dataMaxClus < fatMaxClus) ? dataMaxClus : fatMaxClus;
    if (maxClus64 < 2ULL || maxClus64 > 0x0FFFFFF6ULL) return false;
    if (rootClus > static_cast<uint32_t>(maxClus64)) return false;

    out.bytesPerSec = bps;
    out.secPerClus = spc;
    out.clusBytes = clusBytes;
    out.reservedSec = rsvd;
    out.numFats = nfats;
    out.fatSizeSec = fsz32;
    out.rootClus = rootClus;
    out.totalSec = tot32;
    out.dataStartLba = dataStart;
    out.maxCluster = static_cast<uint32_t>(maxClus64);
    return true;
}

inline uint64_t clusterByteOffset(const Bpb &bpb, uint32_t cluster) {
    const uint64_t lba = bpb.dataStartLba + uint64_t(cluster - 2U) * uint64_t(bpb.secPerClus);
    return lba * uint64_t(bpb.bytesPerSec);
}

inline bool isEofCluster(uint32_t next) {
    return next >= 0x0FFFFFF8U && next <= 0x0FFFFFFFU;
}

// ReadFn signature: bool readBytes(uint64_t byteOffset, uint8_t *dst, uint32_t len)
// All offsets and lengths passed to readBytes are multiples of 512 bytes.
template <typename ReadFn>
int nextCluster(const Bpb &bpb, Workspace &ws, ReadFn &&readBytes,
                uint32_t cluster, uint32_t &outNext) {
    if (cluster < 2U || cluster > bpb.maxCluster) return ErrChain;
    const uint64_t fatStart = uint64_t(bpb.reservedSec) * uint64_t(bpb.bytesPerSec);
    const uint64_t fatEnd = fatStart + uint64_t(bpb.fatSizeSec) * uint64_t(bpb.bytesPerSec);
    const uint64_t entryOff = fatStart + uint64_t(cluster) * 4ULL;
    if (entryOff + 4ULL > fatEnd) return ErrChain;

    uint64_t winOff = (entryOff / kFatCacheBytes) * kFatCacheBytes;
    uint32_t winLen = kFatCacheBytes;
    if (winOff < fatStart) {
        winOff = (entryOff / kSectorBytes) * kSectorBytes;
        winLen = kSectorBytes;
    } else if (winOff + winLen > fatEnd) {
        winLen = static_cast<uint32_t>(fatEnd - winOff);
        if (winLen < kSectorBytes || (winLen % kSectorBytes) != 0U) return ErrChain;
    }

    if (!ws.fatCacheValid || ws.fatCacheOff != winOff) {
        if (!readBytes(winOff, ws.fatCache, winLen)) return ErrIo;
        ws.fatCacheOff = winOff;
        ws.fatCacheValid = true;
    }
    const uint32_t idx = static_cast<uint32_t>(entryOff - winOff);
    outNext = rd32(ws.fatCache + idx) & 0x0FFFFFFFU;
    return Ok;
}

template <typename ReadFn>
int findEntry(const Bpb &bpb, Workspace &ws, ReadFn &&readBytes,
              uint32_t dirCluster, const char *targetName, bool wantDir,
              DirEntry &outEntry) {
    if (!targetName || !targetName[0]) return ErrParam;

    char lfnBuf[kMaxNameLen + 1U];
    bool lfnActive = false;
    bool lfnValid = false;
    uint8_t lfnChecksum = 0U;
    uint8_t lfnExpectSeq = 0U;

    uint32_t cur = dirCluster;
    for (unsigned step = 0U; step < kMaxDirClusters; ++step) {
        if (cur < 2U || cur > bpb.maxCluster) return ErrChain;
        const uint64_t off = clusterByteOffset(bpb, cur);
        if (!readBytes(off, ws.clusBuf, bpb.clusBytes)) return ErrIo;

        for (uint32_t pos = 0U; pos + 32U <= bpb.clusBytes; pos += 32U) {
            const uint8_t *ent = ws.clusBuf + pos;
            const uint8_t first = ent[0];
            if (first == 0x00U) return ErrNotFound; // End of directory
            if (first == 0xE5U) {
                lfnActive = false;
                lfnValid = false;
                continue;
            }
            const uint8_t attr = ent[11];
            if (attr == 0x0FU) {
                // VFAT Long File Name entry.
                const uint8_t seq = first & 0x1FU;
                const bool isLast = (first & 0x40U) != 0U;
                if (seq == 0U || seq > 20U) {
                    lfnActive = false;
                    lfnValid = false;
                    continue;
                }
                if (isLast) {
                    memset(lfnBuf, 0, sizeof(lfnBuf));
                    lfnActive = true;
                    lfnValid = true;
                    lfnChecksum = ent[13];
                    lfnExpectSeq = seq;
                } else if (!lfnActive || seq != lfnExpectSeq || ent[13] != lfnChecksum) {
                    lfnActive = false;
                    lfnValid = false;
                    continue;
                }
                static constexpr uint8_t kLfnOffs[13] = {
                    1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30
                };
                const unsigned baseIdx = unsigned(seq - 1U) * 13U;
                for (unsigned k = 0U; k < 13U; ++k) {
                    const uint16_t ch = rd16(ent + kLfnOffs[k]);
                    const unsigned idx = baseIdx + k;
                    if (ch == 0x0000U || ch == 0xFFFFU) {
                        if (idx <= kMaxNameLen) lfnBuf[idx] = '\0';
                        break;
                    }
                    if (idx >= kMaxNameLen || ch > 0x007FU) {
                        lfnValid = false;
                    } else {
                        lfnBuf[idx] = static_cast<char>(ch);
                    }
                }
                if (lfnExpectSeq > 0U) --lfnExpectSeq;
                continue;
            }

            if ((attr & 0x08U) != 0U) {
                // Volume label entry.
                lfnActive = false;
                lfnValid = false;
                continue;
            }

            const bool matchedLfn = lfnActive && lfnValid && lfnExpectSeq == 0U &&
                                    shortNameChecksum(ent) == lfnChecksum &&
                                    asciiEqCase(lfnBuf, targetName);
            lfnActive = false;
            lfnValid = false;

            char shortBuf[13];
            formatShortName(ent, shortBuf);
            const bool matchedShort = asciiEqCase(shortBuf, targetName);
            if (!matchedLfn && !matchedShort) continue;

            const bool isDir = (attr & 0x10U) != 0U;
            if (isDir != wantDir) continue;

            const uint32_t hi = rd16(ent + 20);
            const uint32_t lo = rd16(ent + 26);
            outEntry.firstCluster = (hi << 16) | lo;
            outEntry.size = rd32(ent + 28);
            outEntry.isDir = isDir;
            return Ok;
        }

        uint32_t nxt = 0U;
        const int rc = nextCluster(bpb, ws, readBytes, cur, nxt);
        if (rc != Ok) return rc;
        if (isEofCluster(nxt)) return ErrNotFound;
        cur = nxt;
    }
    return ErrChain;
}

// Read /<dirName>/<fileName> from MAC27EFI into a buffer supplied by allocFn(uint32_t size).
// allocFn(uint32_t fileBytes) -> uint8_t * (must hold at least fileBytes, nullptr on failure).
template <typename ReadFn, typename AllocFn>
int readFile(Workspace &ws, ReadFn &&readBytes, AllocFn &&allocFn,
             const char *dirName, const char *fileName,
             uint32_t minBytes, uint32_t maxBytes,
             uint32_t &outSize, bool requireMac27Efi = true) {
    outSize = 0U;
    ws.fatCacheValid = false;
    ws.fatCacheOff = 0ULL;

    if (!dirName || !dirName[0] || !fileName || !fileName[0] || maxBytes < minBytes) {
        return ErrParam;
    }

    // Read BPB (sector 0). Read 4096 bytes when possible so 4 KiB-aligned block
    // devices are always satisfied; only sector 0 is inspected.
    if (!readBytes(0ULL, ws.clusBuf, kFatCacheBytes)) return ErrIo;
    Bpb bpb{};
    if (!parseBpb(ws.clusBuf, bpb, requireMac27Efi)) return ErrBpb;

    DirEntry dirEnt{};
    int rc = findEntry(bpb, ws, readBytes, bpb.rootClus, dirName, true, dirEnt);
    if (rc != Ok) return rc;

    DirEntry fileEnt{};
    rc = findEntry(bpb, ws, readBytes, dirEnt.firstCluster, fileName, false, fileEnt);
    if (rc != Ok) return rc;

    if (fileEnt.size < minBytes || fileEnt.size > maxBytes) return ErrSize;
    if (fileEnt.firstCluster < 2U || fileEnt.firstCluster > bpb.maxCluster) return ErrChain;

    uint8_t *dst = allocFn(fileEnt.size);
    if (!dst) return ErrAlloc;

    const uint32_t needClusters = (fileEnt.size + bpb.clusBytes - 1U) / bpb.clusBytes;
    uint32_t cur = fileEnt.firstCluster;
    uint32_t copied = 0U;
    uint32_t visited = 0U;

    while (copied < fileEnt.size) {
        if (visited >= needClusters || cur < 2U || cur > bpb.maxCluster) return ErrChain;
        const uint32_t remaining = fileEnt.size - copied;

        if (remaining < bpb.clusBytes) {
            // Final partial cluster: read full cluster into scratch, copy tail.
            if (!readBytes(clusterByteOffset(bpb, cur), ws.clusBuf, bpb.clusBytes)) return ErrIo;
            memcpy(dst + copied, ws.clusBuf, remaining);
            copied += remaining;
            ++visited;
            break;
        }

        // Coalesce contiguous full clusters up to kMaxRunBytes.
        const uint32_t runStart = cur;
        uint32_t runClusters = 1U;
        uint32_t runBytes = bpb.clusBytes;
        uint32_t tail = cur;
        uint32_t afterRun = 0U;
        bool reachedEof = false;

        while (true) {
            uint32_t nxt = 0U;
            rc = nextCluster(bpb, ws, readBytes, tail, nxt);
            if (rc != Ok) return rc;
            if (isEofCluster(nxt)) {
                reachedEof = true;
                break;
            }
            if (nxt < 2U || nxt > bpb.maxCluster) return ErrChain;
            const bool canExtend =
                (nxt == tail + 1U) &&
                (runBytes + bpb.clusBytes <= remaining) &&
                (runBytes + bpb.clusBytes <= kMaxRunBytes) &&
                (visited + runClusters < needClusters);
            if (!canExtend) {
                afterRun = nxt;
                break;
            }
            tail = nxt;
            ++runClusters;
            runBytes += bpb.clusBytes;
        }

        if (!readBytes(clusterByteOffset(bpb, runStart), dst + copied, runBytes)) return ErrIo;
        copied += runBytes;
        visited += runClusters;

        if (copied < fileEnt.size) {
            if (reachedEof || afterRun < 2U || afterRun > bpb.maxCluster) return ErrChain;
            cur = afterRun;
        }
    }

    outSize = fileEnt.size;
    return Ok;
}

} // namespace gaokun::wifi::fw
