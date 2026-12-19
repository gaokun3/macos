// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunWifiSmmu.h: W2 PCIe SMMUv3 (0x14f80000) Stage-1 candidate for
// WCN6855 hw2.1 (PCIe4 RID 0x0100 -> SID 0x60100) on Huawei MateBook E Go.
//
// Safety contract (ROADMAP §6 & AGENT_BOARD §3):
//   - NEVER writes CR0, CR1, CR2, GBPA, STRTAB_BASE, CMDQ_BASE, or EVENTQ_BASE.
//   - No live caller until the NVMe owner supplies pinned physical addresses,
//     serialized queue access, ASID ownership and device quiescence.
//   - Uses a disjoint L1STD slot (0x601 vs NVMe 0x201), disjoint ASID (2 vs 1),
//     disjoint IOVA window (0xA0000000 vs NVMe 0x90000000), and isolated L2/CD/PTs.
//   - Issues targeted CMD_CFGI_STE(0x60100) + CMD_TLBI_NH_ASID(2) + CMD_SYNC only.
#pragma once
#include "GaokunNvmeSmmu.h"
#include <stdint.h>
#include <string.h>

namespace GaokunWifi::Smmu {

namespace Nvme = GaokunNvme::Pcie;

constexpr uint32_t kWifiSid   = 0x60100U; // PCIe4 BDF 0006:01:00.0 (sc8280xp-el2.dtso)
constexpr uint32_t kWifiL1    = kWifiSid >> 8;  // 0x601 (1537)
constexpr uint32_t kWifiL2    = kWifiSid & 255U; // 0x00
constexpr uint32_t kNvmeL1    = Nvme::kSid >> 8; // 0x201 (513)
constexpr uint16_t kWifiAsid  = 2U;       // Disjoint from NVMe ASID 1
constexpr uint64_t kWifiIova  = 0xA0000000ULL; // 4 MiB max window (2 L2 entries)
constexpr unsigned kPage      = Nvme::kPage;   // 16 KiB native page
constexpr unsigned kTablePages = 3U;           // 48 KiB: L2STD + CD/L1/L2/L3[0] + L3[1] and padding
constexpr unsigned kMaxBuffers = 1024U;        // Up to 4 MiB (1024 x 4 KiB pages)
constexpr uint32_t kLiveCr0   = Nvme::kCmdEnable | Nvme::kEventEnable | Nvme::kTranslate;
constexpr unsigned kCmdqLog2  = 6U;
constexpr unsigned kCmdqSize  = 1U << kCmdqLog2;       // 64 entries
constexpr uint32_t kCmdqMask  = (2U * kCmdqSize) - 1U; // 0x7f (index + wrap bit)

static_assert(kWifiL1 != kNvmeL1, "Wi-Fi and NVMe must occupy disjoint L1STD entries");
static_assert(kWifiL1 < 2048U, "Wi-Fi L1STD index must fit in 19-bit / split-8 directory");
static_assert((kWifiIova >> 30) == 2U, "Wi-Fi IOVA must stay within 32-bit L1 range");
static_assert(kWifiIova != Nvme::kIova, "Wi-Fi IOVA must be disjoint from NVMe IOVA");

// Three physically independent 16 KiB pages (4 KiB SMMU granules inside):
//   pa[0]: streams[256][8]           (16 KiB L2 Stream Table for SID 0x60100..0x601ff)
//   pa[1]: context[512] (+0x0000), l1[512] (+0x1000), l2[512] (+0x2000), l3_0[512] (+0x3000)
//   pa[2]: l3_1[512] (+0x0000)       (second 2 MiB L3 table; +0x1000..0x3fff reserved zero)
struct WifiTables {
    uint64_t streams[256][8];
    uint64_t context[512];
    uint64_t l1[512];
    uint64_t l2[512];
    uint64_t l3_0[512];
    uint64_t l3_1[512];
    uint64_t reserved[1536];
};
static_assert(sizeof(WifiTables) == kTablePages * kPage);

struct Buffer {
    uint64_t pa;
    bool readOnly; // true -> device read-only (AP[2]=1), false -> device RW
};

struct State {
    bool attached;
    // An indeterminate publication requires retaining all pages. Do not
    // detach, retry, free or claim the queue was restored after a timeout.
    bool uncertain;
    const Nvme::Tables *owner;
    const WifiTables *tables;
    uint64_t directoryEntry, nvmePages[Nvme::kTablePages];
    uint32_t prodBefore;
    uint32_t prodAfter;
    uint32_t consAfter;
    uint32_t errors;
    unsigned mappedPages;
};

inline bool same16kPage(uint64_t a, uint64_t b) {
    return (a & ~uint64_t(kPage - 1U)) == (b & ~uint64_t(kPage - 1U));
}

// Validate Wi-Fi table pages and DMA buffers, and prove strict physical
// isolation from NVMe's live SMMU tables and NVMe's DMA buffers.
inline bool validIsolation(const uint64_t *wifiPa,
                           const Buffer *buffers, unsigned count,
                           const uint64_t *nvmePa,
                           const uint64_t *nvmeBuffers, unsigned nvmeCount) {
    if (!wifiPa || !buffers || !nvmePa || !nvmeBuffers ||
        !Nvme::validPages(nvmePa,nvmeBuffers,nvmeCount) ||
        count == 0U || count > kMaxBuffers) return false;
    for (unsigned i = 0; i < kTablePages; ++i) {
        if (wifiPa[i] < 0x80000000ULL || wifiPa[i] >= Nvme::kLimit || (wifiPa[i] % kPage))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (wifiPa[j] == wifiPa[i]) return false;
        for (unsigned j = 0; j < Nvme::kTablePages; ++j)
            if (same16kPage(wifiPa[i], nvmePa[j])) return false;
        for (unsigned j = 0; j < nvmeCount; ++j)
            if (same16kPage(wifiPa[i], nvmeBuffers[j])) return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t pa = buffers[i].pa;
        if (pa < 0x80000000ULL || pa >= Nvme::kLimit || (pa % 4096ULL)) return false;
        for (unsigned j = 0; j < kTablePages; ++j)
            if (same16kPage(pa, wifiPa[j])) return false;
        for (unsigned j = 0; j < Nvme::kTablePages; ++j)
            if (same16kPage(pa, nvmePa[j])) return false;
        for (unsigned j = 0; j < nvmeCount; ++j)
            if (same16kPage(pa, nvmeBuffers[j])) return false;
        for (unsigned j = 0; j < i; ++j)
            if (buffers[j].pa == pa) return false;
    }
    return true;
}

inline bool matchesNvme(const Nvme::Tables &nvmeTables, const uint64_t *nvmeBuffers, unsigned nvmeCount) {
    if (!nvmeBuffers || !nvmeCount || nvmeCount > Nvme::kMaxBuffers) return false;
    // Pcie::start replaces r.dma[] with IOVAs. Those values also pass
    // validPages(), so require the full original list of mapped PAs.
    constexpr uint64_t pageMask = (Nvme::kLimit - 1ULL) & ~4095ULL;
    for (unsigned i = 0; i < 512U; ++i) {
        const auto entry = nvmeTables.l3[i];
        if (i >= nvmeCount ? entry != 0 :
            ((entry & 3U) != 3U || (entry & pageMask) != nvmeBuffers[i]))
            return false;
    }
    return true;
}

inline void populateWifi(WifiTables &wt, const uint64_t *wifiPa,
                         const Buffer *buffers, unsigned count, bool stalls) {
    memset(&wt, 0, sizeof(wt));
    uint64_t *ste = wt.streams[kWifiL2];
    // Valid, Stage-1 translation (Config=0b101), single linear Context Descriptor.
    ste[0] = wifiPa[1] | (5ULL << 1) | 1ULL;
    ste[1] = 2ULL | (1ULL << 2) | (1ULL << 4) | (3ULL << 6) | (stalls ? (1ULL << 27) : 0ULL);

    // Stage-1 CD: ASID=2, private, record/report faults, AArch64, 36-bit PA,
    // TTBR0 only, inner-shareable WBWA walks, 32-bit IOVA starting at level 1.
    wt.context[0] = (uint64_t(kWifiAsid) << 48) | (7ULL << 45) | (1ULL << 41) | (1ULL << 32) |
                    (3ULL << 30) | (3ULL << 12) | (1ULL << 10) | (1ULL << 8) | 32ULL;
    wt.context[1] = wifiPa[1] + 0x1000ULL; // L1 table
    wt.context[3] = 0xffULL;               // MAIR index 0 = Normal WB

    wt.l1[kWifiIova >> 30] = (wifiPa[1] + 0x2000ULL) | 3ULL; // L2 table
    const unsigned l2Base = static_cast<unsigned>((kWifiIova >> 21) & 511U);
    wt.l2[l2Base] = (wifiPa[1] + 0x3000ULL) | 3ULL;          // First 2 MiB (512 pages)
    if (count > 512U) {
        wt.l2[l2Base + 1U] = wifiPa[2] | 3ULL;               // Second 2 MiB (512 pages)
    }

    // UXN|PXN, nG=1 (ASID-tagged), AF=1, SH=Inner Shareable, AP[1]=1, Valid Page.
    constexpr uint64_t leaf = (3ULL << 53) | (1ULL << 11) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 3ULL;
    for (unsigned i = 0; i < count; ++i) {
        const uint64_t entry = buffers[i].pa | leaf | (buffers[i].readOnly ? (1ULL << 7) : 0ULL);
        if (i < 512U) wt.l3_0[i] = entry;
        else          wt.l3_1[i - 512U] = entry;
    }
}

// Match the exact table and queue layout in GaokunNvmeSmmu.h::start().
// The future bus owner must hold the queue lease throughout the transaction.
template <typename Bus>
const char *checkOwner(Bus &bus, const Nvme::Tables &tables, const uint64_t *pa) {
    if (!bus.exclusiveAndStopped()) return "wifi-not-quiescent";
    if (bus.read(Nvme::kControl) != kLiveCr0 || bus.read(Nvme::kAck) != kLiveCr0)
        return "smmu-not-live";
    const uint32_t gerr = bus.read(0x60), ack = bus.read(0x64);
    if (gerr == UINT32_MAX || gerr != ack) return "smmu-gerror";
    constexpr uint64_t hint = 1ULL << 62;
    if (bus.read(0x88) != ((1U << 16) | (8U << 6) | 19U) ||
        (bus.read64(0x80) & ~hint) != pa[0] ||
        (bus.read64(0x90) & ~hint) != ((pa[2]+0x1000ULL) | kCmdqLog2) ||
        (bus.read64(0xa0) & ~hint) != ((pa[2]+0x2000ULL) | 6U) ||
        tables.directory[kNvmeL1] != (pa[1] | 9ULL) ||
        tables.streams[Nvme::kSid & 255U][0] != (pa[2] | 11ULL) ||
        tables.context[1] != pa[2]+0x3000ULL ||
        tables.l1[Nvme::kIova >> 30] != (pa[3] | 3ULL) ||
        tables.l2[(Nvme::kIova >> 21) & 511U] != ((pa[3]+4096ULL) | 3ULL) ||
        (tables.context[0] >> 48) != 1U) return "smmu-owner";
    const uint32_t prod = bus.read(Nvme::kCmdProd), cons = bus.read(Nvme::kCmdCons);
    if ((prod | cons) & ~kCmdqMask) return "smmu-cerr";
    const uint32_t used = (prod - cons) & kCmdqMask;
    if (used > kCmdqSize - 3U) return "smmu-qfull";
    return used ? "smmu-busy" : nullptr;
}

// Submit 3 targeted invalidation commands to the live NVMe CMDQ without touching CR0:
//   1. CMD_CFGI_STE (SID=0x60100, Leaf=0 -> refetch L1STD + L2STE)
//   2. CMD_TLBI_NH_ASID (ASID=2 -> Wi-Fi only, NVMe ASID 1 untouched)
//   3. CMD_SYNC
template <typename Bus>
const char *invalidateWifiStream(Bus &bus, Nvme::Tables &nvmeTables, State &st) {
    if (st.owner != &nvmeTables || !st.uncertain) return "smmu-owner";
    if (auto err=checkOwner(bus,nvmeTables,st.nvmePages)) return err;

    const uint32_t prod = bus.read(Nvme::kCmdProd);
    const uint32_t cons = bus.read(Nvme::kCmdCons);
    if ((prod & ~kCmdqMask) || prod != cons) return "smmu-busy";

    st.prodBefore = prod;
    const uint64_t cmds[3][2] = {
        { 0x03ULL | (uint64_t(kWifiSid) << 32), 0ULL },            // CMD_CFGI_STE (Leaf=0)
        { 0x11ULL | (uint64_t(kWifiAsid) << 48), 0ULL },           // CMD_TLBI_NH_ASID (ASID=2)
        { 0x46ULL, 0ULL },                                         // CMD_SYNC
    };
    for (unsigned k = 0; k < 3U; ++k) {
        const unsigned slot = (prod + k) & (kCmdqSize - 1U);
        nvmeTables.commands[slot * 2U]     = cmds[k][0];
        nvmeTables.commands[slot * 2U + 1U] = cmds[k][1];
        bus.cleanRange(&nvmeTables.commands[slot * 2U], 16U);
    }

    const uint32_t nextProd = (prod + 3U) & kCmdqMask;
    st.prodAfter = nextProd;
    bus.write(Nvme::kCmdProd, nextProd);

    for (unsigned n = 0; n < 10000U; ++n) {
        st.consAfter = bus.read(Nvme::kCmdCons);
        const uint32_t gerr = bus.read(0x60);
        st.errors = gerr ^ bus.read(0x64);
        if (gerr == UINT32_MAX || st.errors || (st.consAfter & ~kCmdqMask)) return "smmu-cerr";
        if (st.consAfter == nextProd) return checkOwner(bus,nvmeTables,st.nvmePages);
        bus.spin();
    }
    return "smmu-sync";
}

// Live-attach Wi-Fi SID 0x60100 to the already-running NVMe PCIe SMMUv3.
// Caller must hold any shared CMDQ lock if other threads submit SMMU commands.
// Writes assigned IOVAs into `iovaOut[0..count-1]` on success.
template <typename Bus>
const char *attachWifi(Bus &bus,
                       Nvme::Tables &nvmeTables,
                       const uint64_t *nvmePa,
                       const uint64_t *nvmeBuffers, unsigned nvmeCount,
                       WifiTables &wifiTables,
                       const uint64_t *wifiPa,
                       const Buffer *buffers, unsigned count,
                       uint64_t *iovaOut,
                       State &st) {
    if (st.attached || st.uncertain) return "wifi-busy";
    st = {};
    if (!validIsolation(wifiPa, buffers, count, nvmePa, nvmeBuffers, nvmeCount))
        return "wifi-smmu-pages";
    if (auto err=checkOwner(bus,nvmeTables,nvmePa)) return err;
    if (nvmeTables.directory[kWifiL1] != 0U) return "wifi-busy";

    if (!matchesNvme(nvmeTables,nvmeBuffers,nvmeCount)) return "nvme-inventory";

    const uint32_t id0 = bus.read(0);
    if (id0 == UINT32_MAX || !(id0 & 2U) || ((id0 >> 27) & 3U) != 1U ||
        ((id0 >> 24) & 3U) >= 2U) return "smmu-id";
    const bool stalls = ((id0 >> 24) & 3U) == 0U;
    populateWifi(wifiTables, wifiPa, buffers, count, stalls);
    bus.cleanRange(&wifiTables, sizeof(wifiTables));

    // Publish L1STD[0x601] atomically (Span=9 -> 256 L2 STEs, 16 KiB).
    st.owner=&nvmeTables;
    st.tables=&wifiTables;
    st.directoryEntry=wifiPa[0] | 9ULL;
    memcpy(st.nvmePages,nvmePa,sizeof(st.nvmePages));
    st.uncertain=true;
    __atomic_store_n(&nvmeTables.directory[kWifiL1],st.directoryEntry,__ATOMIC_RELEASE);
    bus.cleanRange(&nvmeTables.directory[kWifiL1], sizeof(uint64_t));

    if (const char *err = invalidateWifiStream(bus, nvmeTables, st)) return err;
    st.uncertain=false;
    st.attached = true;
    st.mappedPages = count;
    if (iovaOut) {
        for (unsigned i = 0; i < count; ++i) iovaOut[i] = kWifiIova + 4096ULL * i;
    }
    return nullptr;
}

// Live-detach Wi-Fi SID 0x60100 while keeping NVMe SID 0x20100 running cleanly.
template <typename Bus>
const char *detachWifi(Bus &bus,
                       Nvme::Tables &nvmeTables,
                       WifiTables &wifiTables,
                       State &st) {
    if (!st.attached || st.uncertain || st.owner != &nvmeTables || st.tables != &wifiTables ||
        !st.directoryEntry || nvmeTables.directory[kWifiL1] != st.directoryEntry)
        return "wifi-not-attached";
    if (auto err=checkOwner(bus,nvmeTables,st.nvmePages)) return err;
    st.uncertain=true;
    __atomic_store_n(&nvmeTables.directory[kWifiL1],0ULL,__ATOMIC_RELEASE);
    bus.cleanRange(&nvmeTables.directory[kWifiL1], sizeof(uint64_t));
    if (const char *err = invalidateWifiStream(bus, nvmeTables, st)) return err;
    wifiTables.streams[kWifiL2][0] = 0ULL;
    bus.cleanRange(&wifiTables.streams[kWifiL2][0], sizeof(uint64_t));

    st.uncertain=false;
    st.attached = false;
    st.mappedPages = 0U;
    return nullptr;
}

} // namespace GaokunWifi::Smmu
