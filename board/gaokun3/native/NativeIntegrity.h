// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunImages.h"
#if GK3_SHARED_APFS
#include "GaokunShared.h"
#endif
#include <IOKit/IOLib.h>
#include <libkern/crypto/sha2.h>

// The NVMe worker is the sole caller. DMA targets stay separate from the
// bytes being verified. Only the extents of the three immutable APFS images
// are cached. Data and the GPT never enter this cache.
namespace GkImages {
constexpr unsigned bytes = 128*1024, sectors = bytes/512, entries = 16;
struct Cached { uint64_t lba; uint8_t *memory; };
static Cached cached[entries];
static IOService *provider;
extern const uint8_t *loadPolicy();
static const uint8_t *gk_image_hashes;
static uint32_t checked, rejected;
inline bool setup() {
    gk_image_hashes=loadPolicy();
    if (!gk_image_hashes) return false;
    for (auto &e:cached) {
        e.memory=static_cast<uint8_t *>(IOMalloc(bytes));
        if (!e.memory) return false;
        e.lba=UINT64_MAX;
    }
    return true;
}
template<class Q> const char *read(Q &q,uint64_t lba,uint64_t count,
                                  const uint8_t **src,unsigned &n) {
#if GK3_SHARED_APFS
    auto hit=GkShared::next(volumes,gk_image_hashes,GaokunNvme::kDataLba,lba);
    if (hit.first<=lba) {
        if (!hit.sectors || hit.sectors>sectors || lba-hit.first>=hit.sectors) return "image-range";
        auto &slot=cached[(hit.first/8)%entries];
        if (slot.lba!=hit.first) {
            slot.lba=UINT64_MAX;
            for (unsigned at=0;at<hit.sectors;at+=64) {
                unsigned len=hit.sectors-at>64?64:hit.sectors-at;
                if (auto err=q.batchRead(hit.first+at,len)) return err;
                memcpy(slot.memory+at*512,q.pages+5120,len*512);
            }
            SHA256_CTX sha;
            uint8_t result[32];
            SHA256_Init(&sha);
            SHA256_Update(&sha,slot.memory,hit.sectors*512);
            SHA256_Final(result,&sha);
            if (memcmp(result,hit.digest,32)) {
                __atomic_add_fetch(&rejected,1u,__ATOMIC_RELEASE);
                return "image-hash";
            }
            slot.lba=hit.first;
            __atomic_add_fetch(&checked,1u,__ATOMIC_RELAXED);
        }
        const unsigned within=unsigned(lba-hit.first);
        n=hit.sectors-within;
        if (n>count) n=unsigned(count);
        *src=slot.memory+within*512;
        return nullptr;
    }
    n=count>64?64:unsigned(count);
    if (hit.first-lba<n) n=unsigned(hit.first-lba);
#else
    for (const auto &image:volumes) {
        if (lba<image.first || lba-image.first>=image.length) continue;
        const uint64_t relative=lba-image.first;
        const uint64_t index=relative/sectors;
        const uint64_t first=image.first+index*sectors;
        const uint64_t digestAt=image.position+index*32;
        if (digestAt>hashBytes-32 || image.length-relative+relative%sectors<sectors)
            return "image-range";
        auto &slot=cached[index%entries];
        if (!slot.memory) return "cache-missing";
        if (slot.lba!=first) {
            slot.lba=UINT64_MAX;
            for (unsigned at=0;at<sectors;at+=64) {
                if (auto error=q.batchRead(first+at,64)) return error;
                memcpy(slot.memory+at*512,q.pages+5120,32768);
            }
            SHA256_CTX hash;
            uint8_t result[32];
            SHA256_Init(&hash);
            SHA256_Update(&hash,slot.memory,bytes);
            SHA256_Final(result,&hash);
            if (memcmp(gk_image_hashes+digestAt,result,32)) {
                __atomic_add_fetch(&rejected,1u,__ATOMIC_RELEASE);
                IOLog("GK3: image %u rejected chunk %llu\n",image.index,(unsigned long long)index);
                return "image-hash";
            }
            slot.lba=first;
            __atomic_add_fetch(&checked,1u,__ATOMIC_RELAXED);
        }
        unsigned within=unsigned(relative%sectors);
        n=sectors-within;
        if (n>count) n=unsigned(count);
        *src=slot.memory+within*512;
        return nullptr;
    }
    // Never cross into an authenticated image with an ordinary request.
    n=count>64?64:unsigned(count);
    for (const auto &image:volumes)
        if (lba<image.first && image.first-lba<n) n=unsigned(image.first-lba);
#endif
    *src=reinterpret_cast<const uint8_t *>(q.pages+(n>8?5120:2048));
    return n>8?q.batchRead(lba,n):q.read(lba,n);
}
} // namespace GkImages
