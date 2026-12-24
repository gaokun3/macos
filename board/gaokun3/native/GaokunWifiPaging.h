// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <string.h>

namespace GaokunWifi::Paging {
// One audited WCN6855 FBC image only. Linux ath11k/pci.c calls fbc_image
// paging data; mhi/host/boot.c preserves file offsets for this single ELF.
// ELF32 PHDR[14]: PT_LOAD, p_flags=0x00100006 (paged, RW, not executable),
// p_filesz=p_memsz. A candidate for backing-store writes, NOT a DMA grant
// derived from arbitrary ELF flags. Bind the entire image before mapping it.
constexpr unsigned kControlPages = 16;
constexpr unsigned kImageBytes = 0x4c2000;
constexpr unsigned kPageBytes = 4096;
constexpr unsigned kFirst = 0x359000 / kPageBytes;
constexpr unsigned kEnd = 0x4a3000 / kPageBytes;
// #12622: four stage-1 write faults all fell within the final eight pages
// (relative 1210..1217); this is an observation span, not proof all need RW.
constexpr unsigned kTailFirst = 1210;
constexpr unsigned kTailEnd = 1218;
constexpr unsigned kPages = kImageBytes / kPageBytes;
static_assert(kFirst >= 128 && kFirst < kEnd && kEnd < kPages);
static_assert(kEnd - kFirst == 330 && kPages == 1218);
constexpr uint8_t kDigest[32] = {
    0xe1, 0x2b, 0x23, 0xdd, 0xc4, 0xb8, 0xd2, 0xd2,
    0xa1, 0x0a, 0x65, 0x1a, 0x5d, 0x6f, 0xdc, 0xd0,
    0x0f, 0x60, 0xfc, 0xae, 0x88, 0x4d, 0x2c, 0xf5,
    0xda, 0xd1, 0x76, 0x27, 0x21, 0x1f, 0xcd, 0xfd,
};

// 0: unchanged, 1: measure without granting writes, 2: old paged-330 trial,
// 3: tail-8 (tail=1), 4: PHDR14 plus tail-8 (tail=2).
// 5: targeted W6 only. #14789 faulted at page 1189 in the same PT_LOAD
// as the old tail. PHDR15: offset 0x4a3000, filesz=memsz=0x1f000,
// flags 0x01000006 (RW, no X). Same image as WCN6855-macOS 1bbd708
// wifi/firmware/SHA256SUMS. Its if_qwz_pci.c keeps amss_data alive for
// the device. Grant only these two data segments, never generic ELF flags.
static_assert(kEnd * kPageBytes == 0x4a3000 && (kPages-kEnd)*kPageBytes == 0x1f000);
struct Plan {
    unsigned mode = 0;
    bool select(unsigned requested, unsigned bytes, const uint8_t *digest) {
        mode = 0;
        if (!requested) return true;
        if (requested > 5 || bytes != kImageBytes || !digest ||
            memcmp(digest, kDigest, sizeof(kDigest))) return false;
        mode = requested;
        return true;
    }
    bool retained() const { return mode == 3 || mode == 4 || mode == 5; }
    bool hit(unsigned page) const {
        if (mode == 5) return page >= kFirst && page < kPages;
        // Mode 1 observes the same range as mode 2 without granting writes.
        return ((mode == 1 || mode == 2 || mode == 4) && page >= kFirst && page < kEnd) ||
               (retained() && page >= kTailFirst && page < kTailEnd);
    }
    bool readOnly(unsigned dmaPage) const {
        if (dmaPage < kControlPages) return false; // existing control, event, vector and MSI pages
        return mode < 2 || !hit(dmaPage - kControlPages);
    }
    unsigned writablePages() const {
        if (mode == 5) return kPages - kFirst;
        return ((mode == 2 || mode == 4) ? kEnd - kFirst : 0) +
               (retained() ? kTailEnd - kTailFirst : 0);
    }
};

// For this exact AMSS image PHDR[14]
// occupies pages 857..1186 and PHDR[15] occupies 1187..1217. Count only
// pages still RO in the active policy, never a permitted write. This is a
// diagnostic classification, never an input to the mapping policy.
static_assert(kFirst == 857 && kEnd == 1187 && kTailFirst == 1210 && kTailEnd == kPages);
struct W4Pages {
    uint64_t seen[(kPages + 63) / 64]{};
    unsigned ro = 0, low = 0, high = 0, uniq = 0;
    unsigned phdr14 = 0, phdr15 = 0, otherFw = 0;

    void note(unsigned page, const Plan &plan) {
        if (!plan.retained() || page >= kPages || !plan.readOnly(kControlPages + page)) return;
        if (!ro || page < low) low = page;
        if (!ro || page > high) high = page;
        ++ro;
        if (page < kFirst) ++otherFw;
        else if (page < kEnd) ++phdr14;
        else ++phdr15;
        const uint64_t bit = 1ULL << (page % 64);
        auto &word = seen[page / 64];
        if (!(word & bit)) { word |= bit; ++uniq; }
    }
};

// The existing observer calls note only for Wi-Fi S1 write permission
// faults. gaokun_wifi_smmu_status publishes the entire staged Stats only
// after its final queue checks. No PA, IOVA or event words are retained.
struct Stats {
    Plan plan{};
    unsigned writes = 0, hits = 0, low = 0, high = 0;
    W4Pages w4{};
    unsigned txRo=0;
    void note(uint64_t image, uint64_t address) {
        if (address < image || address - image >= kImageBytes) return;
        const unsigned page = unsigned((address - image) / kPageBytes);
        if (!writes || page < low) low = page;
        if (!writes || page > high) high = page;
        ++writes;
        if (plan.hit(page)) ++hits;
        w4.note(page, plan);
    }
};
} // namespace GaokunWifi::Paging
