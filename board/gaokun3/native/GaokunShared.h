// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <string.h>

// Per-volume sorted records in the authenticated RootPolicies payload.
// Physical ranges are in 4 KiB APFS blocks relative to the single store.
namespace GkShared {
struct Range { uint64_t first; unsigned sectors; const uint8_t *digest; };

template<class Images>
inline Range next(const Images &images, const uint8_t *payload, uint64_t base, uint64_t lba) {
    Range nearest={UINT64_MAX,0,nullptr};
    for (const auto &im:images) {
        const auto *records=payload+im.position;
        unsigned lo=0,hi=im.records;
        while (lo<hi) {
            const unsigned mid=lo+(hi-lo)/2;
            uint32_t pair[2];
            memcpy(pair,records+mid*40,8);
            if (base+8ULL*(uint64_t(pair[0])+pair[1])<=lba) lo=mid+1;
            else hi=mid;
        }
        if (lo==im.records) continue;
        const auto *hit=records+lo*40;
        uint32_t pair[2];
        memcpy(pair,hit,8);
        const uint64_t first=base+8ULL*pair[0];
        if (first<nearest.first) nearest={first,8*pair[1],hit+8};
    }
    return nearest;
}
} // namespace GkShared
