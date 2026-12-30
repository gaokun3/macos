// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunVideoBoard.h"
#include "GaokunVideoBoot.h"

namespace gaokun {class MediaLease;}
namespace gaokun::video {
// SC8280XP ID1 0x6000007f. SMRs use the legacy valid bit.
inline constexpr uint32_t kAperture = 1u << 20, kPage = 4096;
inline constexpr uint32_t kVideoContext = kAperture/2 + kPage*kVideoBank;
inline constexpr uint32_t kVideoAttr = kPage + 4*kVideoBank;
inline constexpr uint32_t kVideoAttr2 = kVideoAttr + 0x800;
inline constexpr uint32_t kVideoAsid = kVideoBank; // arm_smmu_domain_init_context
inline constexpr uint32_t kContextFaults = 0xc00001feu; // ArmSmmu4KProgram.c FSR_FAULT

// ArmSmmu4KSyncContextTlbPages uses a write-only AArch64 TLBIVAL
// for small live unmaps. Bits 63:48 carry the ASID, 43:0 the page number.
// The firmware bank never maps client buffers.
inline constexpr bool ownsVideoTlbival(unsigned bank, size_t off, uint64_t value) {
    const auto page = value & UINT64_C(0x0000ffffffffffff);
    return bank == kVideoBank && off == kVideoContext + 0x620 &&
           (value >> 48) == kVideoAsid &&
           page >= (0x25800000u >> 12) && page <= (kDmaMaskMax >> 12);
}

// Apply the same global policy as ArmSmmu4KCheckFaultedStreams. Unused
// bits 19:16 vary across boots (#147322, #147893). No global writes.
inline constexpr bool globalPolicy(uint32_t control) {
    return (control & 0xfff0ffffu) == 0x00200406u;
}
// Slot zero is a real SMR. A zero-initialized route is not a reservation.
template<class Route, size_t N>
inline bool ownsDmaSlot(const Route (&routes)[N], unsigned reserved, size_t off) {
    if (!reserved || reserved > N || (off & 3)) return false;
    for (unsigned i=0; i<reserved; ++i) {
        const auto slot = routes[i].slot;
        if (slot < kSmmuGroups && (off == 0x800u+4u*slot || off == 0xc00u+4u*slot))
            return true;
    }
    return false;
}

struct DmaReport {
    unsigned checked = 0, cache = UINT32_MAX;
    unsigned phase = 0, mmu = 0, streams = 0, slots = 0, tables = 0;
    uint32_t unused = 0, ctl = 0, fsr = 0, attr = 0, attr2 = 0, tcr2 = 0, gfsr = 0;
    bool reserved = false, released = false, pinned = false;
    uint32_t sid=0, early=0, faultPage=0;
    uint32_t tcr = 0, mair = 0, mair1 = 0, slot0 = 0, slot1 = 0;
    BootReport boot{};
};
// One Gen1 handshake and two empty decoder sessions on the pinned image.
// No sample bitstreams, frame workspace, encoder or PAS fallback at boot.
inline bool readyForVideoHost(const DmaReport &d) {
    const auto &b=d.boot;
    return d.reserved && d.released && !d.pinned && !d.gfsr && !(d.fsr&kContextFaults) &&
           b.separate && b.canRelease() && b.hwOff && b.restored &&
           !(b.fwFault&kContextFaults) && !b.fwResult && !b.error && b.version[0] &&
           b.sessions==2 && b.read && b.read==b.written;
}

// Linux binds the DMA device before its clocks can wake the bus master.
// The previous boot test exposed a 0x2a00 global stream fault at the
// following MVS0 power-up when the lifetime only covered firmware traffic.
struct PowerStart {
    void *ctx;
    int (*start)(void *);
    int operator()() const {return start(ctx);}
};
int testDma(MediaLease &,unsigned stage, const SmmuAudit &, DmaReport &, const VideoShutdown &, PowerStart);
} // namespace gaokun::video
