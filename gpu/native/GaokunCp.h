// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunA690.h"
#include "GaokunScratch.h"
#include "NativeAdrenoCpInit.h"

namespace gaokun {
// Owned by the board alongside Device. Keep both pinned on any uncertain write.
struct Cp {
    NativeAdrenoRing ring;
    NativeAdrenoCpInit init;
    GkBatch batch{};
    GkCheck check{};
    uint32_t initFence = 0, trialFence = 0, seen = 0;
};

struct CpPlatform {
    // Register indices are in dwords. The owner validates access and faults
    // at each operation. Cache callbacks also cover the scratch and SQE pages.
    NativeAdrenoRingIo io;
    NativeAdrenoRingCache cache;
    NativeAdrenoRingClock clock;
    // Called under the same exclusive lock and lease as startKit. The former
    // confirms GX ownership, interrupt routing, SQE stopped and ring 0 idle.
    // The latter must authenticate the board ZAP and confirm normal mode.
    // No direct secure register fallback. Both return zero only on success.
    int (*confirmIdle)(void *owner, const Device &);
    int (*authenticateZap)(void *owner, const Device &, NativeAdrenoRing &);
};

int configureGx(const Device &, const NativeAdrenoRingIo &);
Failure startCp(Device &, Cp &, const CpPlatform &);
} // namespace gaokun
