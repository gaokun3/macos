// SPDX-License-Identifier: BSD-2-Clause-Patent
// Verified VM transport. The untrusted device never sees the authenticated copy.
#pragma once
#include <IOKit/IOLib.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/crypto/sha2.h>
#include "verified_root.h"
#include "VerifiedBlockPolicy.h"
#include "SystemPolicy.h"

extern "C" {
extern const vr_crypto vr_xnu_crypto;
bool native_source_root_policies_load();
uint32_t gk_verified_blocks, gk_rejected_blocks, gk_verified_policy, gk_volume_matches;
}
namespace GkVerified {
static vr_view view, cacheView;
static IOService *provider;
static uint8_t *snapshot;
static bool prepare(const GaokunNvme::Report &r) {
    if (r.sector != 512 || r.blocks != kDiskBlocks || r.parts[0].start != 2048 ||
        r.parts[0].blocks != kOSBlocks || !native_source_root_policies_load() ||
        verified_root_policy_count != (GK3_SYSTEMOS_VM ? 2 : 1))
        return false;
    const auto &p = verified_root_policies[0];
    if (p.manifestBytes < sizeof(kOriginalHeader) ||
        memcmp(p.manifest, kOriginalHeader, sizeof(kOriginalHeader)) ||
        vr_open(p.manifest, p.manifestBytes, verified_root_key, 1, &vr_xnu_crypto, &view) !=
            VR_OK ||
        !view.hashes || view.image_bytes != r.parts[0].blocks * 512)
        return false;
#if GK3_SYSTEMOS_VM
    const auto &c = verified_root_policies[1];
    if (r.parts[1].start != 2048 + kOSBlocks ||
        r.parts[1].blocks != kDiskBlocks - 4096 - kOSBlocks ||
        c.manifestBytes < sizeof(kCacheHeader) ||
        memcmp(c.manifest, kCacheHeader, sizeof(kCacheHeader)) ||
        vr_open(c.manifest, c.manifestBytes, verified_root_key, 1, &vr_xnu_crypto, &cacheView) !=
            VR_OK ||
        !cacheView.hashes || cacheView.image_bytes != r.parts[1].blocks * 512)
        return false;
    IOLog("GK3Policy: SystemOS table verified blocks=%llu\n",
          (unsigned long long)cacheView.block_count);
#endif
    snapshot = static_cast<uint8_t *>(IOMalloc(4096));
    if (!snapshot)
        return false;
    IOLog("GK3Policy: signed table verified blocks=%llu\n", (unsigned long long)view.block_count);
    __atomic_store_n(&gk_verified_policy, 1U, __ATOMIC_RELEASE);
    return true;
}
static bool verify(uint64_t block) {
    if (block >= 256 && block - 256 < view.block_count)
        return vr_verify_block(&view, block - 256, snapshot, 4096, &vr_xnu_crypto) == VR_OK;
    // The locally generated GPT and alignment sectors are separately pinned.
    if (block >= 256 + view.block_count && block - 256 - view.block_count < cacheView.block_count)
        return vr_verify_block(&cacheView, block - 256 - view.block_count, snapshot, 4096,
                               &vr_xnu_crypto) == VR_OK;
    if (block >= kDiskBlocks / 8)
        return false;
    uint64_t slot = block < 256 ? block : block - view.block_count - cacheView.block_count;
    uint8_t digest[32];
    return slot < 512 && vr_xnu_crypto.sha256(snapshot, 4096, digest) &&
           !memcmp(digest, kLayoutHashes + slot * 32, 32);
}
template <class Bus>
const char *copy(GaokunNvme::Queue<Bus> &q, IOMemoryDescriptor *buffer, uint64_t offset,
                 uint64_t lba, unsigned n) {
    if (!snapshot || !n || n > 8 - (lba & 7) || lba >= kDiskBlocks || n > kDiskBlocks - lba)
        return "policy-range";
    if (const char *e = q.read(lba & ~7ULL, 8))
        return e;
    memcpy(snapshot, q.pages + 2048, 4096);
    if (!verify(lba >> 3)) {
        __atomic_add_fetch(&gk_rejected_blocks, 1U, __ATOMIC_RELEASE);
        IOLog("GK3Policy: rejected block=%llu\n", (unsigned long long)(lba >> 3));
        return "policy-block";
    }
    if (buffer->writeBytes(offset, snapshot + (lba & 7) * 512, n * 512) != n * 512)
        return "copy-error";
    __atomic_add_fetch(&gk_verified_blocks, 1U, __ATOMIC_RELAXED);
    return nullptr;
}
} // namespace GkVerified
// Called only after matching the unique IOMedia by major/minor in SourceRootBinding.
extern "C" int gk_block_authenticates(IOService *service, const char *uuid, uint8_t *digest) {
    if (!service || service != __atomic_load_n(&GkVerified::provider, __ATOMIC_ACQUIRE))
        return -1;
    if (!uuid ||
        (strcmp(uuid, kSystemUUID) && (!GK3_SYSTEMOS_VM || strcmp(uuid, kCacheUUID))) ||
        !__atomic_load_n(&gk_verified_policy, __ATOMIC_ACQUIRE) ||
        !__atomic_load_n(&gk_verified_blocks, __ATOMIC_ACQUIRE) ||
        __atomic_load_n(&gk_rejected_blocks, __ATOMIC_ACQUIRE))
        return 0;
    if (digest) {
#if GK3_DATA_VM
        // Same authenticated envelope as UniXNU NativeVirtioBlock. The public
        // key and padding are excluded from the boot set digest.
        unsigned slot=strcmp(uuid,kSystemUUID)==0?0:1;
        const auto &p=verified_root_policies[slot];
        SHA384_CTX ctx;
        SHA384_Init(&ctx);
        SHA384_Update(&ctx,p.manifest,p.manifestBytes);
        SHA384_Final(digest,&ctx);
#else
        return 0;
#endif
    }
    __atomic_add_fetch(&gk_volume_matches, 1U, __ATOMIC_RELAXED);
    IOLog("GK3Policy: read-only device and verified UUID matched %s\n", uuid);
    return 1;
}
