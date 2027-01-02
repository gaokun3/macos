// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "NativeAdrenoABI.h"
#include "gpu_abi.h"
#include <cstdint>
#include <map>

namespace gktm {
constexpr uint32_t chip = 0x06090000;
constexpr uint64_t trap = 0x1fffffffff000;
constexpr uint64_t page = 65536;
constexpr uint64_t limit = 3072ULL << 20;

// Use exactly this client's aperture, not the board's physical RAM or a
// global allocator. Recycle only after successful kernel unmap and free.
struct Profile {
    GpuInfo info{};
    std::map<uint64_t,uint64_t> freeRanges;
    bool coherent = false;

    bool init(const NativeAdrenoAbiParams &p, const NativeAdrenoAbiDeviceInfo &d) {
        *this = {};
        if (p.abi_version != NativeAdrenoAbiVersion || d.chip_id != chip ||
            d.uche_trap_base != trap || d.gmem_bytes != (4u << 20) ||
            d.gmem_base != 0 || d.ubwc_swizzle != 6 || d.highest_bank_bit != 16 || d.ubwc_version != 4 ||
            d.macrotile_mode != 1 || !(d.flags & NativeAdrenoDeviceClientIova) ||
            !d.va_start || d.va_start % page || !d.va_size || p.input_bits < 32 ||
            p.input_bits > 63 || d.va_start >= (1ULL << p.input_bits) ||
            d.va_size > (1ULL << p.input_bits) - d.va_start || p.max_bo_bytes < page)
            return false;
        coherent = p.flags & NativeAdrenoParamsOwnedCoherent;
        const auto next = d.va_start;
        const auto end = next + (d.va_size < limit ? d.va_size : limit);
        if (!(p.flags & NativeAdrenoParamsHostImport) || !(p.flags & NativeAdrenoParamsSubmitManifestFlex)) return false;
        freeRanges.emplace(next,end);
        // The native ABI omits SP count. The FD690 Mesa entry has num_ccu=8,
        // num_sp_cores=8. Metal derives some allocation sizes from this.
        info.cores = 8;
        info.chip_id = chip;
        info.gmem_base = d.gmem_base;
        info.gmem_bytes = d.gmem_bytes;
        info.uche_trap_base = trap;
        info.highest_bank_bit = d.highest_bank_bit;
        info.ubwc_swizzle = d.ubwc_swizzle;
        info.macrotile_mode = d.macrotile_mode;
        info.ubwc_version = d.ubwc_version;
        info.max_bo_bytes = p.max_bo_bytes;
        info.budget_bytes = end - next;
        info.flags = coherent ? GpuInfoCached : 0;
        return true;
    }
    uint64_t reserve(uint64_t bytes) {
        if (!bytes || bytes > limit || bytes > info.max_bo_bytes) return 0;
        bytes = (bytes + page - 1) & ~(page - 1);
        for (auto it=freeRanges.begin();it!=freeRanges.end();++it) {
            const auto [start,end]=*it;
            uint64_t next=start;
            if (bytes>end-next)continue;
            if ((next>>32)!=((next+bytes-1)>>32))next=((next>>32)+1)<<32;
            if(next>end || bytes>end-next)continue;
            freeRanges.erase(it);
            if(start<next)freeRanges.emplace(start,next);
            if(next+bytes<end)freeRanges.emplace(next+bytes,end);
            return next;
        }
        return 0;
    }
    void release(uint64_t addr,uint64_t bytes) {
        auto end=addr+((bytes+page-1)&~(page-1));
        auto tail=freeRanges.lower_bound(addr);
        if(tail!=freeRanges.end() && tail->first==end) {
            end=tail->second;
            tail=freeRanges.erase(tail);
        }
        if(tail!=freeRanges.begin()) {
            auto prev=std::prev(tail);
            if(prev->second==addr) {prev->second=end;return;}
        }
        freeRanges.emplace(addr,end);
    }
};
}
