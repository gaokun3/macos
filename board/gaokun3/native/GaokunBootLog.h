// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dedicated polled log queue for the preallocated file on this board's MAC27EFI.
// No filesystem metadata writes. No caller-supplied LBA, PRP, length or opcode.
#pragma once
#include "GaokunNvmeGpt.h"

namespace GaokunNvme::Log {
constexpr uint8_t marker[32] = {
    'G','K','3','L','O','G','0','1', 0,16,0,0, 0,4,0,0,
    0x96,0xb7,0x64,0x20,0x1c,0x03,0x2d,0x42,0xba,0xfc,0xa3,0x31,0xe5,0x83,0x2d,0x5c
};

enum Kind : uint32_t { Start = 1, Console, Panic, Reset, Hud };
struct Record {
    char magic[8];
    uint64_t seq, boot, ms, offset;
    uint32_t kind, length;
    char text[4044];
    uint32_t crc;
};
static_assert(sizeof(Record) == 4096);
inline uint32_t checksum(const Record &r) {
    return ~crc32Update(UINT32_MAX, reinterpret_cast<const uint8_t *>(&r), 4092);
}
inline bool valid(const Record &r, unsigned slot) {
    return !memcmp(r.magic, "GK3REC01", 8) && r.seq && (r.seq - 1) % records == slot &&
           r.boot && r.boot <= r.seq && r.kind >= Start && r.kind <= Hud &&
           r.length <= sizeof(r.text) && checksum(r) == r.crc;
}

inline bool layout(const Report &r) {
    const auto esp=r.espStart;
    if (!r.logRequested || !r.logQueues || !r.logEsp || !r.fast || !r.nsid ||
        !r.protective || !r.headerOk || !r.arrayOk || r.sector != 512 ||
        r.blocks < esp + espSize || r.partitions > kMaxParts) return false;
    unsigned matches = 0;
    for (unsigned i = 0; i < r.partitions; ++i) {
        const auto &p = r.parts[i];
        if (!p.blocks || p.start >= r.blocks || p.blocks > r.blocks - p.start) return false;
        if (p.index == r.espSlot && p.start == esp && p.blocks == espSize) ++matches;
        else if (p.start < esp + espSize && esp < p.start + p.blocks) return false;
    }
    return matches == 1;
}

// A null return means the system queue is usable. Missing or moved logs
// simply leave recording off. A real Q1 timeout must stop the normal handoff.
template<class Q>
const char *checkFile(Q &q, uint64_t &next, const char *&state) {
    const auto esp=q.r.espStart;
    unsigned cluster=0;
    q.r.logFile=0;
    q.r.espWritable=false;
    next = 0;
    state = "layout";
    if (!layout(q.r)) return nullptr;
    const auto *d = reinterpret_cast<const uint8_t *>(q.pages + 2048);
    auto word = [d](unsigned at) -> uint32_t {
        uint32_t n;
        memcpy(&n, d + at, 4);
        return n;
    };
    state = "bpb";
    if (auto e = q.read(esp)) return e;
    const uint32_t fatSectors = word(36);
    const uint32_t dataStart = 32u + 2u * fatSectors;
    // Require each FAT to cover all addressable clusters on the 1 GiB ESP:
    // fatSectors * 128 >= 2 + (espSize - dataStart) / 8 (2043 -> 261504 < 261631, 2044 -> 261632 >= 261631).
    if (d[510] != 85 || d[511] != 170 || word(11) != 0x20080200 || d[15] || d[16] != 2 ||
        word(17) || word(32) != espSize || fatSectors < 2044u || fatSectors > 2056u ||
        uint64_t(fatSectors) * 128ULL < 2ULL + (espSize - dataStart) / 8ULL ||
        word(40) || word(44) != 2 ||
        word(67) != 0x9865fa98 || memcmp(d + 71, "MAC27EFI   FAT32   ", 19)) return nullptr;
#if GK3_SHARED_APFS
    memcpy(q.r.espBoot,d,512);
    q.r.espFatSectors = 0;
#endif
    state = "directory";
    if (auto e = q.read(esp + dataStart, 8)) return e;
    unsigned found = 0;
    for (unsigned i = 0; i < 4096 && d[i]; i += 32) {
        if (memcmp(d + i, "GK3LOG  BIN", 11)) continue;
        const unsigned start = ((word(i + 20) & 65535U) << 16) | (word(i + 26) & 65535U);
        if (d[i + 11] != 32 || start<3 || start>2+(espSize-dataStart)/8-clusters || word(i + 28) != clusters * 4096) return nullptr;
#if GK3_SHARED_APFS
        cluster=start; q.r.logDirOffset=i;
#endif
        ++found;
    }
    if (found != 1) return nullptr;
    const auto file=esp+dataStart+(cluster-2)*8ULL;
    state = "chain";
    for (unsigned fat = 0; fat < 2; ++fat) {
        const uint64_t start = esp + 32 + fat * fatSectors;
        if (auto e = q.read(start)) return e;
        if ((word(4) & 0x0c000000U) != 0x0c000000U || word(8) < 0xffffff8U) return nullptr;
#if GK3_SHARED_APFS
        q.r.rootEnd[fat]=word(8);
#endif
        for (unsigned c = cluster; c < cluster + clusters; ++c) {
            if (c == cluster || c % 128 == 0) {
                if (auto e = q.read(start + c / 128)) return e;
            }
            const unsigned link = word((c % 128) * 4);
#if GK3_SHARED_APFS
            if (c==cluster+clusters-1) q.r.logTail[fat]=link;
#endif
            if (c == cluster + clusters - 1 ? (link < 0xffffff8U || link > 0xfffffffU) : link != c + 1)
                return nullptr;
        }
    }
    state = "marker";
    if (auto e = q.read(file, 8)) return e;
    if (memcmp(d, marker, sizeof marker)) return nullptr;

    q.r.logFile=file;
#if GK3_SHARED_APFS
    q.r.espFatSectors = fatSectors;
#endif
    q.r.logCluster=cluster;
    uint64_t last = 0;
    for (unsigned i = 0; i < clusters; i += 8) {
        if (auto e = q.batchRead(file + i * 8, 64)) return e;
        const auto *batch = reinterpret_cast<const Record *>(q.pages + 5120);
        for (unsigned j = 0; j < 8; ++j) {
            if (i + j && valid(batch[j], i + j - 1) && last < batch[j].seq) last = batch[j].seq;
        }
    }
    if (last >= (1ULL << 62)) return nullptr;
    next = last + 1;
    state = "ready";
    return nullptr;
}

struct Stream {
    static constexpr unsigned capacity = 256 * 1024;
    char memory[capacity];
    uint64_t end, saved;
    // The console serializes normal output. Never block a nested panic.
    void put(char c) {
        if (!c || c == '\r') return;
        const uint64_t pos = __atomic_fetch_add(&end, 1ULL, __ATOMIC_RELAXED);
        __atomic_store_n(&memory[pos % capacity], c, __ATOMIC_RELEASE);
    }
};

struct Journal {
    uint64_t seq, boot, dma;
    uint32_t nsid, submitted;
    uint32_t *sq, *cq;
    Record *out;
    uint64_t file;
    // Memory only. The on-disk Record and queue protocol stay unchanged.
    enum Failure : uint32_t { None, BadInput, Budget, Range, Identity, Status, Timeout };
    uint32_t lastFailure = None;
    uint32_t queueBase = 0;

    // Caller must exclude all log writers, stop DMA, and re-create Q2 on
    // the same pinned, zeroed, CPU-synchronized pages. This checks memory
    // only. Never revive a failed journal or reset its on-disk position.
    bool rebaseEmptyQueue() {
        if (!boot || seq < boot || lastFailure != None || !sq || !cq) return false;
        for (unsigned i=0; i<16*16; ++i) if (sq[i]) return false;
        for (unsigned i=0; i<16*4; ++i) if (cq[i]) return false;
        queueBase = submitted;
        return true;
    }
    bool fail(Failure reason) {
        __atomic_store_n(&lastFailure,uint32_t(reason),__ATOMIC_RELEASE);
        return false;
    }

    template<class IO>
    bool commit(IO &io, Kind kind, unsigned n, uint64_t offset = 0) {
        if (!file || !boot || seq < boot || seq >= (1ULL << 62) || !nsid || !dma ||
            n > sizeof(out->text)) return fail(BadInput);
        if (!io.live()) return fail(Budget);
        const uint64_t lba = file + 8 * (1 + (seq - 1) % records);
        if (lba <= file || lba > file + 8 * (clusters - 1)) return fail(Range);
        memcpy(out->magic, "GK3REC01", 8);
        out->seq = seq;
        out->boot = boot;
        out->ms = io.ms();
        out->offset = offset;
        out->kind = kind;
        out->length = n;
        memset(out->text + n, 0, sizeof(out->text) - n);
        out->crc = checksum(*out);

        const uint32_t index = submitted - queueBase;
        const unsigned slot = index & 15U;
        const unsigned next = (slot + 1) & 15U;
        const uint32_t cid = (submitted + 1) & 65535U;
        auto cmd = sq + slot * 16;
        memset(cmd, 0, 64);
        cmd[0] = (cid << 16) | 1; // NVM Write, exactly one log page, force unit access
        cmd[1] = nsid;
        cmd[6] = uint32_t(dma);
        cmd[7] = uint32_t(dma >> 32);
        cmd[10] = uint32_t(lba);
        cmd[11] = uint32_t(lba >> 32);
        cmd[12] = (1u << 30) | 7;
        io.sync(out, 4096);
        io.sync(cmd, 64);
        io.doorbell(0x1010, next);
        volatile uint32_t *entry = cq + 4 * slot;
        const uint64_t start = io.ms();
        Failure reason = Timeout;
        for (unsigned i = 0; i < 500000; ++i) {
            io.sync(cq + 4 * (slot & ~3U), 64);
            const uint32_t status = entry[3];
            if (((status >> 16) & 1U) == (1U ^ ((index >> 4) & 1U))) {
                if ((status & 65535U) != cid || (entry[2] >> 16) != 2) { reason=Identity; break; }
                if ((status >> 17) & 2047U) { reason=Status; break; }
                io.doorbell(0x1014, next);
                ++submitted;
                ++seq;
                return true;
            }
            if (io.ms() - start >= 50 || !io.live()) break;
        }
        boot = 0; // Never reuse a queue with a missing or failed completion.
        return fail(reason);
    }

    template<class IO>
    bool drain(IO &io, Stream &s) {
        const uint64_t at = __atomic_load_n(&s.end, __ATOMIC_ACQUIRE);
        if (at - s.saved > Stream::capacity) s.saved = at - Stream::capacity;
        while (s.saved < at && io.live()) {
            unsigned n = unsigned(at - s.saved);
            if (n > sizeof(out->text)) n = sizeof(out->text);
            for (unsigned i = 0; i < n; ++i)
                out->text[i] = __atomic_load_n(&s.memory[(s.saved + i) % Stream::capacity], __ATOMIC_ACQUIRE);
            if (!commit(io, Console, n, s.saved)) return false;
            s.saved += n;
        }
        return true;
    }
};
} // namespace GaokunNvme::Log
