// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host test for dynamic FAT32 BPB_FATSz32 validation (2043 reject / 2044 accept / 2048 accept)
// and dual-FAT protection in GaokunBootLog::checkFile() + GaokunNvme::espPayload().
#define GK3_SHARED_APFS 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <map>
#include <vector>

#include "board/gaokun3/native/GaokunNvme.h"
#include "board/gaokun3/native/GaokunBootLog.h"

struct MockQueue {
    GaokunNvme::Report r{};
    uint32_t pages[16384]{};
    std::map<uint64_t, std::vector<uint8_t>> sectors;

    void putSector(uint64_t lba, const uint8_t *src) {
        sectors[lba].assign(src, src + 512);
    }
    const char *read(uint64_t lba, unsigned count = 1) {
        uint8_t *dst = reinterpret_cast<uint8_t *>(pages + 2048);
        memset(dst, 0, size_t(count) * 512);
        for (unsigned i = 0; i < count; ++i) {
            auto it = sectors.find(lba + i);
            if (it != sectors.end()) memcpy(dst + i * 512, it->second.data(), 512);
        }
        return nullptr;
    }
    const char *batchRead(uint64_t lba, unsigned count) { return read(lba, count); }
};

static void put32(uint8_t *p, unsigned off, uint32_t v) { memcpy(p + off, &v, 4); }

static void setupEsp(MockQueue &q, uint32_t fatSectors) {
    using namespace GaokunNvme::Log;
    constexpr uint64_t esp = 204800ULL;
    q.r = {};
    q.r.logRequested = q.r.logQueues = q.r.logEsp = q.r.fast = true;
    q.r.protective = q.r.headerOk = q.r.arrayOk = true;
    q.r.nsid = 1;
    q.r.sector = 512;
    q.r.blocks = esp + espSize + 4096ULL;
    q.r.espStart = esp;
    q.r.espSlot = 6;
    q.r.partitions = 1;
    q.r.parts[0].index = 6; q.r.parts[0].start = esp; q.r.parts[0].blocks = espSize;

    uint8_t bpb[512]{};
    put32(bpb, 11, 0x20080200u);
    bpb[16] = 2;
    put32(bpb, 32, espSize);
    put32(bpb, 36, fatSectors);
    put32(bpb, 44, 2);
    bpb[48] = 1; bpb[50] = 6;
    put32(bpb, 67, 0x9865fa98u);
    memcpy(bpb + 71, "MAC27EFI   FAT32   ", 19);
    bpb[510] = 85; bpb[511] = 170;
    q.putSector(esp, bpb);

    const uint32_t dataStart = 32u + 2u * fatSectors;
    uint8_t dir[512]{};
    memcpy(dir, "GK3LOG  BIN", 11);
    dir[11] = 32;
    dir[26] = 3; // cluster 3
    put32(dir, 28, clusters * 4096u);
    q.putSector(esp + dataStart, dir);

    for (unsigned fat = 0; fat < 2; ++fat) {
        const uint64_t fatStart = esp + 32u + uint64_t(fat) * fatSectors;
        for (unsigned s = 0; s < (3u + clusters + 127u) / 128u; ++s) {
            uint8_t sec[512]{};
            if (s == 0) {
                put32(sec, 0, 0x0ffffff8u);
                put32(sec, 4, 0x0ffffff8u);
                put32(sec, 8, 0x0fffffffu);
            }
            for (unsigned i = 0; i < 128; ++i) {
                const unsigned c = s * 128u + i;
                if (c >= 3u && c < 3u + clusters) {
                    const uint32_t link = (c + 1u == 3u + clusters) ? 0x0fffffffu : (c + 1u);
                    put32(sec, i * 4u, link);
                }
            }
            q.putSector(fatStart + s, sec);
        }
    }

    uint8_t hdr[512]{};
    memcpy(hdr, marker, sizeof(marker));
    q.putSector(esp + dataStart + 8ULL, hdr);
}

static void verifyValidCase(uint32_t fatSectors) {
    using namespace GaokunNvme::Log;
    MockQueue q;
    setupEsp(q, fatSectors);
    uint64_t next = 0;
    const char *state = nullptr;
    const char *err = checkFile(q, next, state);
    assert(err == nullptr);
    if (next != 1) { printf("FAIL fat=%u state=%s next=%llu\n", fatSectors, state?state:"null", (unsigned long long)next); }
    assert(next == 1);
    assert(q.r.espFatSectors == fatSectors);
    const uint32_t dataStart = 32u + 2u * fatSectors;
    assert(q.r.logFile == q.r.espStart + dataStart + 8ULL);
    q.r.espWritable = true;

    for (unsigned fat = 0; fat < 2; ++fat) {
        const uint64_t fatSec0 = q.r.espStart + 32u + uint64_t(fat) * fatSectors;
        std::vector<uint8_t> good = q.sectors[fatSec0];
        assert(GaokunNvme::espPayload(q.r, fatSec0, 1, good.data()));

        std::vector<uint8_t> badRoot = good;
        put32(badRoot.data(), 8, 0x0ffffff0u);
        assert(!GaokunNvme::espPayload(q.r, fatSec0, 1, badRoot.data()));

        std::vector<uint8_t> badLink = good;
        put32(badLink.data(), 12, 999u);
        assert(!GaokunNvme::espPayload(q.r, fatSec0, 1, badLink.data()));
    }

    uint8_t payload[512]{};
    const uint64_t userLba = q.r.logFile + uint64_t(clusters) * 8ULL + 16ULL;
    assert(GaokunNvme::espPayload(q.r, userLba, 1, payload));
    assert(!GaokunNvme::espPayload(q.r, q.r.logFile, 1, payload));
    printf("[PASS] fatSectors=%u accepted & dual-FAT + GK3LOG protection verified\n", fatSectors);
}

int main() {
    {
        MockQueue q;
        setupEsp(q, 2043u);
        uint64_t next = 0;
        const char *state = nullptr;
        const char *err = GaokunNvme::Log::checkFile(q, next, state);
        assert(err == nullptr);
        assert(next == 0);
        assert(q.r.logFile == 0);
        assert(q.r.espFatSectors == 0);
        printf("[PASS] fatSectors=2043 rejected (insufficient FAT entries)\n");
    }
    verifyValidCase(2044u);
    verifyValidCase(2048u);
    return 0;
}
