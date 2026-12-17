// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunA690.h"
#include "ArmSmmu4KMmio.h"

class IOMemoryMap;
namespace gaokun {
// Owned by the platform driver, in nonpageable kernel memory. These objects
// must outlive all DMA and IRQs, even if startup fails. No userspace mapping.
struct Platform {
    // Order: GCC, GPUCC, GMU, RSCC, PDC, SMMU. Supply only Device mappings
    // from the platform's resource provider. No arbitrary physical-map API.
    IOMemoryMap *map[6];
    void *cookie;
    // Reserve all domains and exact slots under the platform lock, mask
    // sources, install the fault handlers and pin private NC memory.
    int (*reserve)(void *, const Inputs *, Lease *);
    int (*healthy)(void *);
    int (*vote)(void *, const Power *, Grant *);
    int (*publish)(void *, const Span *);
    ArmSmmu4KMmio mmio[6];
    ArmSmmu4KIo io[6];
    unsigned held, clocksAllowed;
};
Failure startKit(Device &, Platform &);
} // namespace gaokun
