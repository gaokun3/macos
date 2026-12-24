// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunA690.h"
namespace gaokun {
// The provider owns the 8 KiB carveout and SCM bandwidth until a confirmed
// shutdown. The 16 KiB CPU page also covers unrelated physical memory.
// stageAndUnmap must touch only the given extent, clean it, and drop the
// temporary CPU mapping before returning. The PAS transport uses the
// GaokunQcomBus signature, returning both monitor and service results.
struct Zap {
    Span metadata; // one dedicated CPU page, never installed in either GPU table
    bool (*pas)(uint32_t, uint32_t, uint64_t, uint64_t, uint64_t, int64_t *, uint64_t *);
    int (*stageAndUnmap)(void *, uint64_t, Image, size_t);
    void *cookie;
    enum Stage { Empty, Metadata, Setup, StageImage, Auth, Verified, TrustCleared } stage;
    int64_t monitor;
    uint64_t service;
};
int authenticate(const Device &, Zap &);
} // namespace gaokun
