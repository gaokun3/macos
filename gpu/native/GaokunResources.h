// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunKit.h"

class IOMemoryDescriptor;
class IOService;
namespace gaokun {
struct WindowInfo {
    uint64_t pa;
    size_t size, visible;
};
// GMU includes part of GPUCC in DT. Map only the prefix used by this path.
inline constexpr WindowInfo windows[] = {
    {0x100000,0x1f0000,0x80000}, {0x3d90000,0x9000,0x9000},
    {0x3d6a000,0x34000,0x26000}, {0x3de0000,0x10000,0x10000},
    {0xb290000,0x10000,0x10000}, {0x3da0000,0x20000,0x20000},
    {0x18220000,0x10000,0x10000}, {0x3d00000,0x40000,0x40000}};
inline constexpr WindowInfo commandDb{0x80860000,0x20000,0x20000};
inline constexpr WindowInfo zapRegion{0x8bf00000,0x2000,0x1000};

// Supplied by the kernel board service on a cold, quiescent device only.
// Provider must keep the memory, interrupt, translation and vote leases
// exclusive, and SCM bandwidth live, through shutdown or a hardware reset.
// Never synthesize these fields from a previous Linux boot.
struct BoardAuthority {
    unsigned slots[3], asids[2];
    int (*resolve)(Device &);
    RscLease rails;
    decltype(Zap::pas) pas;
    // Nonblocking lifetime and cold-reset checks receive the provider holding
    // the grant. Zero indicates success. Never called by a primary handler.
    int (*health)(IOService *);
    int (*quiescent)(IOService *);
};

// In-kernel handoff from the SC8280XP resource owner. Acquire must reserve
// DRV2, IRQ routing, the two CBs, stream slots, SCM transport and interconnect
// for this boot. The resources remain pinned until the platform shuts down.
// There is intentionally no representation of these capabilities in boot args.
struct ColdHandoff {
    int (*acquire)(IOService *, RscLease &);
    int (*resolve)(Device &);
    int (*health)(IOService *);
    int (*quiescent)(IOService *);
};
Failure startColdProvider(IOService &, const ColdHandoff &);
void launchNativeGpu();

struct BoardGrant : BoardAuthority {
    IOService *provider, *client;
    IOMemoryDescriptor *regions[8], *db, *zap;
};

Failure startProvider(IOService &, const BoardAuthority &);
Failure attachBoard(const BoardGrant &, bool &pinned);
#if GK3_PROVIDER_VM
void exerciseProvider();
#endif
int syncOwned(const Inputs &, const Span &, bool cpu);
} // namespace gaokun
