// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunRsc.h"
#include "GaokunZap.h"
#include "GaokunIrq.h"
#include "ArmSmmu4KMmio.h"

class IOMemoryMap;
namespace gaokun {
struct Cp;
// Owned by the platform driver, in nonpageable kernel memory. These objects
// must outlive all DMA and IRQs, even if startup fails. No userspace mapping.
struct Platform {
    // Order: GCC, GPUCC, GMU, RSCC, PDC, SMMU, DRV2, GPU. Supply only Device mappings
    // from the platform's resource provider. No arbitrary physical-map API.
    IOMemoryMap *map[8];
    void *cookie;
    // Reserve all domains and exact slots under the platform lock, mask
    // sources, install the fault handlers and pin private NC memory.
    int (*reserve)(void *, const Inputs *, Lease *, RscLease *);
    int (*healthy)(void *);
    Rsc rsc;
    Events events;
    Zap zap;
    // Cold reset state, IRQ ownership and SCM interconnect reservation.
    int (*confirmIdle)(void *);
    int (*acquireCpu)(void *, const Span *);
    Device *device;
    unsigned gpuAllowed;
    int (*publish)(void *, const Span *);
    ArmSmmu4KMmio mmio[8];
    ArmSmmu4KIo io[8];
    unsigned held, clocksAllowed;
};
Failure startKit(Device &, Platform &);
Failure startHardware(Device &, Platform &, Cp &);
// XNU board service only. Supply a persistent Platform. Run on a dedicated
// thread before any client attaches. No automatic start or userspace ABI.
Failure attachResident(Platform &);
#if GK3_DEVICE
int publishDesktop(Platform &,Cp &);
#endif
} // namespace gaokun
