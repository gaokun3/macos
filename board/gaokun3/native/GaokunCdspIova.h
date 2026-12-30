// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding, zero-heap, 16 KiB-aligned IOVA interval allocator for
// SC8280XP CDSP0 (remoteproc_nsp0) compute Context Banks.
//
// Enforces both QuRT FastRPC address invariants:
//   1. All IOVAs stay strictly inside [0x10000000, 0xf0000000) (3.5 GiB)
//      because >= 0xf0000000 triggers AEE_EINVPROTECT (0x8000054d).
//   2. High 32 bits of 64-bit DSP DMA addresses carry DT compute-cb `reg`
//      in {1..8, 11..15}, hard-forbidding secure compute-cb@9 and 10.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "GaokunCdspAbi.h"

namespace gaokun::cdsp {

template <size_t MaxAllocs = 256U>
class IovaAllocator {
public:
    static constexpr uint32_t kIovaMin     = GAOKUN_CDSP_IOVA_MIN;      // 0x10000000
    static constexpr uint32_t kIovaMaxExcl = GAOKUN_CDSP_IOVA_MAX_EXCL; // 0xf0000000
    static constexpr uint32_t kTotalSpan   = GAOKUN_CDSP_IOVA_SPAN;     // 0xe0000000 (3.5 GiB)
    static constexpr uint32_t kPageAlign   = GAOKUN_CDSP_PAGE_ALIGN;    // 16 KiB
    static constexpr uint32_t kMaxAlign    = 64U * 1024U * 1024U;       // 64 MiB
    static constexpr size_t   kMaxFreeSegs = MaxAllocs + 1U;

    static_assert(MaxAllocs >= 4U && MaxAllocs <= 4096U);
    static_assert(kIovaMin < kIovaMaxExcl);
    static_assert((kIovaMin & (kPageAlign - 1U)) == 0U);
    static_assert((kIovaMaxExcl & (kPageAlign - 1U)) == 0U);

    struct Interval {
        uint32_t base = 0U;
        uint32_t size = 0U;
    };

    static constexpr bool isPowerOfTwo(uint32_t v) {
        return v != 0U && (v & (v - 1U)) == 0U;
    }

    static constexpr bool alignUp16K(uint32_t rawBytes, uint32_t &alignedOut) {
        alignedOut = 0U;
        if (rawBytes == 0U || rawBytes > kTotalSpan) return false;
        const uint32_t rem = rawBytes & (kPageAlign - 1U);
        if (rem == 0U) {
            alignedOut = rawBytes;
            return true;
        }
        const uint32_t add = kPageAlign - rem;
        if (rawBytes > kTotalSpan - add) return false;
        alignedOut = rawBytes + add;
        return true;
    }

    bool init(uint32_t cbRegValue) {
        reset();
        if (!gaokun_cdsp_valid_cb_reg(cbRegValue)) return false;
        cbReg_ = cbRegValue;
        free_[0] = {kIovaMin, kTotalSpan};
        freeCount_ = 1U;
        ready_ = true;
        return true;
    }

    void reset() {
        ready_ = false;
        cbReg_ = 0U;
        freeCount_ = 0U;
        usedCount_ = 0U;
        mappedBytes_ = 0ULL;
    }

    bool valid() const { return ready_; }
    uint32_t cbReg() const { return cbReg_; }
    uint32_t sid() const { return gaokun_cdsp_cb_reg_sid(cbReg_); }
    uint64_t mappedBytes() const { return mappedBytes_; }
    size_t allocatedCount() const { return usedCount_; }
    size_t freeSegmentCount() const { return freeCount_; }

    bool encode(uint32_t iova, uint32_t size, uint64_t &dspAddrOut) const {
        if (!ready_) return false;
        return gaokun_cdsp_encode_checked(cbReg_, iova, size, &dspAddrOut) != 0;
    }

    // Allocate an aligned IOVA range strictly inside [0x10000000, 0xf0000000).
    // `rawBytes` is rounded up to 16 KiB; optional `actualSizeOut` reports the
    // aligned reservation length (which callers must pass back to free()).
    bool alloc(uint32_t rawBytes, uint32_t &iovaOut,
               uint64_t *dspAddrOut = nullptr,
               uint32_t align = kPageAlign,
               uint32_t *actualSizeOut = nullptr) {
        iovaOut = 0U;
        if (dspAddrOut) *dspAddrOut = 0ULL;
        if (actualSizeOut) *actualSizeOut = 0U;
        if (!ready_ || usedCount_ >= MaxAllocs) return false;
        if (align < kPageAlign || align > kMaxAlign || !isPowerOfTwo(align)) return false;

        uint32_t size = 0U;
        if (!alignUp16K(rawBytes, size)) return false;

        for (size_t i = 0; i < freeCount_; ++i) {
            const uint32_t segBase = free_[i].base;
            const uint32_t segSize = free_[i].size;
            const uint32_t segEnd = segBase + segSize;

            const uint32_t mask = align - 1U;
            const uint32_t rem = segBase & mask;
            const uint32_t pad = rem ? (align - rem) : 0U;
            if (pad >= segSize) continue;
            const uint32_t candBase = segBase + pad;
            if (size > segEnd - candBase) continue;

            const uint32_t candEnd = candBase + size;
            const bool hasLeft = (candBase > segBase);
            const bool hasRight = (candEnd < segEnd);

            // Splitting into left + right grows freeCount_ by 1.
            if (hasLeft && hasRight && freeCount_ >= kMaxFreeSegs) return false;

            uint64_t dspAddr = 0ULL;
            if (!encode(candBase, size, dspAddr)) return false;

            // Update free list in sorted order.
            if (!hasLeft && !hasRight) {
                for (size_t k = i + 1U; k < freeCount_; ++k) free_[k - 1U] = free_[k];
                --freeCount_;
            } else if (hasLeft && !hasRight) {
                free_[i].size = candBase - segBase;
            } else if (!hasLeft && hasRight) {
                free_[i].base = candEnd;
                free_[i].size = segEnd - candEnd;
            } else {
                for (size_t k = freeCount_; k > i + 1U; --k) free_[k] = free_[k - 1U];
                free_[i] = {segBase, candBase - segBase};
                free_[i + 1U] = {candEnd, segEnd - candEnd};
                ++freeCount_;
            }

            // Insert into sorted used_ table.
            size_t pos = usedCount_;
            while (pos > 0U && used_[pos - 1U].base > candBase) {
                used_[pos] = used_[pos - 1U];
                --pos;
            }
            used_[pos] = {candBase, size};
            ++usedCount_;
            mappedBytes_ += uint64_t(size);

            iovaOut = candBase;
            if (dspAddrOut) *dspAddrOut = dspAddr;
            if (actualSizeOut) *actualSizeOut = size;
            return true;
        }
        return false;
    }

    // Free an exact previously allocated (iova, size) interval and coalesce
    // adjacent free neighbors. Rejects double-free, partial-free, or unknown IOVA.
    bool free(uint32_t iova, uint32_t size) {
        if (!ready_ || !gaokun_cdsp_valid_iova_range(iova, size)) return false;

        // Binary search in sorted used_ table for exact (iova, size) match.
        size_t lo = 0U, hi = usedCount_;
        size_t found = usedCount_;
        while (lo < hi) {
            const size_t mid = lo + (hi - lo) / 2U;
            if (used_[mid].base < iova) {
                lo = mid + 1U;
            } else if (used_[mid].base > iova) {
                hi = mid;
            } else {
                if (used_[mid].size != size) return false;
                found = mid;
                break;
            }
        }
        if (found == usedCount_) return false;

        // Find insertion point in sorted free_ list.
        size_t ins = 0U;
        while (ins < freeCount_ && free_[ins].base < iova) ++ins;

        const bool mergeLeft = (ins > 0U) &&
            (free_[ins - 1U].base + free_[ins - 1U].size == iova);
        const bool mergeRight = (ins < freeCount_) &&
            (iova + size == free_[ins].base);

        if (!mergeLeft && !mergeRight && freeCount_ >= kMaxFreeSegs) return false;

        // Remove from used_ table.
        for (size_t k = found + 1U; k < usedCount_; ++k) used_[k - 1U] = used_[k];
        --usedCount_;
        mappedBytes_ -= uint64_t(size);

        // Insert & coalesce in free_ list.
        if (mergeLeft && mergeRight) {
            free_[ins - 1U].size += size + free_[ins].size;
            for (size_t k = ins + 1U; k < freeCount_; ++k) free_[k - 1U] = free_[k];
            --freeCount_;
        } else if (mergeLeft) {
            free_[ins - 1U].size += size;
        } else if (mergeRight) {
            free_[ins].base = iova;
            free_[ins].size += size;
        } else {
            for (size_t k = freeCount_; k > ins; --k) free_[k] = free_[k - 1U];
            free_[ins] = {iova, size};
            ++freeCount_;
        }
        return true;
    }

    // Verify full structural & partition invariants (used by host stress tests).
    bool checkInvariants() const {
        if (!ready_) return freeCount_ == 0U && usedCount_ == 0U && mappedBytes_ == 0ULL;
        if (!gaokun_cdsp_valid_cb_reg(cbReg_)) return false;
        if (freeCount_ > kMaxFreeSegs || usedCount_ > MaxAllocs) return false;

        uint64_t freeSum = 0ULL;
        for (size_t i = 0; i < freeCount_; ++i) {
            if (!gaokun_cdsp_valid_iova_range(free_[i].base, free_[i].size)) return false;
            if (i > 0U) {
                const uint32_t prevEnd = free_[i - 1U].base + free_[i - 1U].size;
                // Strictly separated (otherwise coalescing missed a merge!).
                if (prevEnd >= free_[i].base) return false;
            }
            freeSum += uint64_t(free_[i].size);
        }

        uint64_t usedSum = 0ULL;
        for (size_t i = 0; i < usedCount_; ++i) {
            if (!gaokun_cdsp_valid_iova_range(used_[i].base, used_[i].size)) return false;
            if (i > 0U) {
                const uint32_t prevEnd = used_[i - 1U].base + used_[i - 1U].size;
                if (prevEnd > used_[i].base) return false;
            }
            // Must not overlap any free interval.
            const uint32_t uEnd = used_[i].base + used_[i].size;
            for (size_t j = 0; j < freeCount_; ++j) {
                const uint32_t fEnd = free_[j].base + free_[j].size;
                if (used_[i].base < fEnd && free_[j].base < uEnd) return false;
            }
            usedSum += uint64_t(used_[i].size);
        }

        return usedSum == mappedBytes_ && (freeSum + usedSum == uint64_t(kTotalSpan));
    }

private:
    bool     ready_       = false;
    uint32_t cbReg_       = 0U;
    size_t   freeCount_   = 0U;
    size_t   usedCount_   = 0U;
    uint64_t mappedBytes_ = 0ULL;
    Interval free_[kMaxFreeSegs]{};
    Interval used_[MaxAllocs]{};
};

} // namespace gaokun::cdsp
