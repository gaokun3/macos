// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <stddef.h>

// Gts8WifiStack owns one address-ordered free list of IOVA offsets. Only
// the CPU view is scattered. Never return a CPU span crossing a WC descriptor.
struct GaokunAthDma {
    static constexpr uint32_t slab = 8U << 20;
    static constexpr uint32_t count = 10;
    static constexpr uint32_t bytes = slab * count;
    static constexpr uint32_t msi = 4096;
    uint8_t *base[count]{};

    bool valid(uint64_t bus, uint32_t length) const {
        if (!bus || (bus & (slab - 1)) || bus > (1ULL << 32) - bytes || length != bytes)
            return false;
        for (unsigned i = 0; i < count; ++i) {
            uintptr_t p = uintptr_t(base[i]);
            if (!p || p % 16384 || p > UINTPTR_MAX - slab) return false;
            for (unsigned j = 0; j < i; ++j) {
                uintptr_t q = uintptr_t(base[j]);
                if (p < q + slab && q < p + slab) return false;
            }
        }
        return true;
    }

    // Tab S8 rounds requests up to 64 B, then aligns >=4 KiB to the
    // next power of two. A small request can still straddle a boundary.
    static uint32_t start(uint32_t off, uint32_t alignment, uint32_t n) {
        uint32_t s = (off + alignment - 1) & ~(alignment - 1);
        uint32_t left = slab - s % slab;
        return n <= left ? s : s + left;
    }
    uint8_t *at(uint32_t off, uint32_t n) const {
        if (off < msi || off >= bytes || !n || n > slab - off % slab) return nullptr;
        return base[off / slab] + off % slab;
    }
    uint32_t offset(const void *ptr, size_t n) const {
        if (!ptr || !n || n > slab) return bytes;
        for (unsigned i = 0; i < count; ++i) {
            const auto delta = uintptr_t(ptr) - uintptr_t(base[i]);
            if (delta < slab && n <= slab - delta && (i || delta >= msi))
                return i * slab + uint32_t(delta);
        }
        return bytes;
    }
};
