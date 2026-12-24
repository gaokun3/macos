// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunWifiSmmu.h: W2 PCIe SMMUv3 (0x14f80000) Stage-1 candidate for
// WCN6855 hw2.1 (PCIe4 RID 0x0100 -> SID 0x60100) on Huawei MateBook E Go.
//
// Safety contract:
//   - NEVER writes CR0, CR1, CR2, GBPA, STRTAB_BASE, CMDQ_BASE, or EVENTQ_BASE.
//   - The NVMe owner supplies pinned physical addresses and serialized
//     queue access. Caller must establish device quiescence before attach.
//   - Uses a disjoint L1STD slot (0x601 vs NVMe 0x201), disjoint ASID (2 vs 1),
//     disjoint IOVA window (0xA0000000 vs NVMe 0x90000000), and isolated L2/CD/PTs.
//   - Issues targeted CMD_CFGI_STE(0x60100) + CMD_TLBI_NH_ASID(2) + CMD_SYNC only.
#pragma once
#include "GaokunNvmeSmmu.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace GaokunWifi::Smmu {

namespace Nvme = GaokunNvme::Pcie;

constexpr uint32_t kWifiSid   = 0x60100U; // PCIe4 BDF 0006:01:00.0 (sc8280xp-el2.dtso)
constexpr uint32_t kWifiL1    = kWifiSid >> 8;  // 0x601 (1537)
constexpr uint32_t kWifiL2    = kWifiSid & 255U; // 0x00
constexpr uint32_t kNvmeL1    = Nvme::kSid >> 8; // 0x201 (513)
constexpr uint16_t kWifiAsid  = 2U;       // Disjoint from NVMe ASID 1
constexpr uint64_t kWifiIova  = 0xA0000000ULL; // 10 MiB max window (5 L2 entries)
constexpr unsigned kPage      = Nvme::kPage;   // 16 KiB native page
constexpr unsigned kTablePages = 3U;           // 48 KiB: L2STD + CD/L1/L2/L3[0] + L3[1..4]
constexpr unsigned kMaxBuffers = 2560U;        // Up to 10 MiB (2560 x 4 KiB pages)
// #12826 requested two segments totalling 0xa2c000. Rounding each
// independently to 4 KiB costs at most one extra leaf for this total.
// W2/W3 and the IPCR-only path retain the original five-table ceiling.
constexpr unsigned kQmiPrefix = 1564; // boot + transport + M3, asserted by GaokunWifiLink
constexpr unsigned kQmiPoolPages = 0xa2c000U / 4096U + 1;
constexpr unsigned kQmiCount = kQmiPrefix + kQmiPoolPages;
// qwz_qmi_mem_seg_send aligns its arena to 64 KiB. Leave the gap unmapped.
constexpr unsigned kQmiPoolIndex = (kQmiPrefix + 15U) & ~15U;
constexpr unsigned kQmiExtent = kQmiPoolIndex + kQmiPoolPages;
constexpr unsigned kQmiTablePages = kTablePages + 1U;
static_assert(kQmiExtent > 8*512 && kQmiExtent <= 9*512);
static_assert((kWifiIova >> 30) == ((kWifiIova + kQmiExtent*4096ULL-1) >> 30));
static_assert(((kWifiIova >> 21)&511U)+9U<=512U);
// W5a appends compact backing after W4. The four holes consume IOVA only.
// W6 reserves 150 of the remaining 316 leaves without growing the directory.
constexpr unsigned kCeRings=4176, kCeTx=4188, kCeRx=4224, kCeEnd=4292;
constexpr unsigned kCePages=8+32+64, kCeCount=kQmiCount+kCePages;
static_assert(kQmiExtent==4173 && kCeEnd-kQmiExtent==119 && 9*512-kCeEnd==316);
// Offsets within the W6 aperture. Keep guards unmapped, including the
// last page. Backing is dense with the 40 device-RO pages first, so no
// 16 KiB CPU page contains both RO payload and device-writable storage.
namespace dp {
struct Zone {
    unsigned start, backing, pages;
    constexpr unsigned addr() const {return kWifiIova+4096*(kCeEnd+start);}
    constexpr unsigned off() const {return backing*4096;}
    constexpr bool contains(uint64_t a) const {return a-addr()<pages*4096ULL;}
};
constexpr Zone pointers{0,40,2}, umac{3,42,10}, lmac{15,52,5}, link{21,57,12},
               htt{34,69,8}, httTx{42,36,4}, tx{47,0,32}, rx{80,77,64}, mgmt{145,32,4};
constexpr Zone zones[]={pointers,umac,lmac,link,htt,httTx,tx,rx,mgmt};
constexpr unsigned pages=141, ro=40, extent=150;
constexpr unsigned leaf(unsigned page) {
    for(const auto &zone:zones)
        if(page>=zone.backing && page-zone.backing<zone.pages)
            return kCeEnd+zone.start+page-zone.backing;
    return 9*512;
}
constexpr bool valid() {
    bool seen[extent]{};
    for(unsigned i=0;i<pages;i++){
        const auto slot=leaf(i)-kCeEnd;
        if(slot>=extent || seen[slot])return false;
        seen[slot]=true;
    }
    return !seen[extent-1];
}
static_assert(valid() && kCeEnd+extent+166==9*512 && ro%4==0);
}
constexpr unsigned kDpCount=kCeCount+dp::pages;
constexpr bool deviceRo(unsigned i) {
    return (i>=kQmiCount+8 && i<kQmiCount+40) ||
           (i>=kCeCount && i<kCeCount+dp::ro);
}
inline constexpr bool extendedCount(unsigned count) {
    return count==kQmiCount || count==kCeCount || count==kDpCount;
}
inline constexpr unsigned leafIndex(unsigned i,bool extended) {
    if (extended && i>=kCeCount)return dp::leaf(i-kCeCount);
    if (extended && i>=kQmiCount) {
        const unsigned page=i-kQmiCount;
        return page<8 ? kCeRings+page : page<40 ? kCeTx+page-8 : kCeRx+page-40;
    }
    return extended && i>=kQmiPrefix ? kQmiPoolIndex+(i-kQmiPrefix) : i;
}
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
//   pa[2]: l3_1 (+0x0000), l3_2 (+0x1000), l3_3 (+0x2000), l3_4 (+0x3000) (8 MiB extra -> 10 MiB total)
struct WifiTables {
    uint64_t streams[256][8];
    uint64_t context[512];
    uint64_t l1[512];
    uint64_t l2[512];
    uint64_t l3_0[512];
    uint64_t l3_1[512];
    uint64_t l3_2[512];
    uint64_t l3_3[512];
    uint64_t l3_4[512];
};
static_assert(sizeof(WifiTables) == kTablePages * kPage);
// A single pinned descriptor owns all tables. The fourth native page is
// allocated only for W4. It need not follow the first three pages physically.
struct QmiLeaves { uint64_t l3[4][512]; };
struct QmiTables { WifiTables base; QmiLeaves extra; };
static_assert(sizeof(QmiTables)==kQmiTablePages*kPage);
static_assert(offsetof(QmiTables,extra)==sizeof(WifiTables));

// Tab S8 ath11k requires a single 80 MiB, 32-bit DMA aperture. This is
// a distinct owner, never an extension or remap of the W3-W6 tables.
constexpr unsigned kAthPages = 80 * 256;
constexpr unsigned kAthL3 = kAthPages / 512;
struct AthLeaves { uint64_t l3[36][512]; };
struct AthTables { WifiTables base; AthLeaves extra; };
constexpr unsigned kAthTablePages = sizeof(AthTables) / kPage;
static_assert(kAthTablePages == 12 && kAthL3 == 40 && kAthL3 <= 5 + 36);
static_assert(offsetof(AthTables,extra) == sizeof(WifiTables));
static_assert((kWifiIova & ((1ULL<<21)-1)) == 0 &&
              (kWifiIova>>30)==((kWifiIova+kAthPages*4096ULL-1)>>30));

struct Buffer {
    uint64_t pa;
    bool readOnly; // true -> device read-only (AP[2]=1), false -> device RW
    bool uncached = false;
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
                           const uint64_t *nvmeBuffers, unsigned nvmeCount, bool extended=false, bool ath=false) {
    const unsigned tablePages=ath ? kAthTablePages : extended ? kQmiTablePages : kTablePages;
    if (!wifiPa || !buffers || !nvmePa || !nvmeBuffers ||
        !Nvme::validPages(nvmePa,nvmeBuffers,nvmeCount) ||
        count == 0U || (ath ? (extended || count!=kAthPages) :
                       extended ? !extendedCount(count) : count>kMaxBuffers)) return false;
    for (unsigned i = 0; i < tablePages; ++i) {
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
        if(ath) {
            // Only complete, disjoint 16K WC pages. All four subpages
            // must belong to a single verified physical segment.
            const auto &b=buffers[i];
            if(b.readOnly || !b.uncached || b.pa%kPage!=(i%4)*4096ULL)return false;
            if(i%4) {
                if(b.pa!=buffers[i & ~3U].pa+(i%4)*4096ULL)return false;
                continue;
            }
        }
        const bool tx=!ath && deviceRo(i);
        if(extended && i>=kQmiPrefix && (!buffers[i].uncached || buffers[i].readOnly!=tx))
            return false;
        const uint64_t pa = buffers[i].pa;
        if (pa < 0x80000000ULL || pa >= Nvme::kLimit || (pa % 4096ULL)) return false;
        for (unsigned j = 0; j < tablePages; ++j)
            if (same16kPage(pa, wifiPa[j])) return false;
        for (unsigned j = 0; j < Nvme::kTablePages; ++j)
            if (same16kPage(pa, nvmePa[j])) return false;
        for (unsigned j = 0; j < nvmeCount; ++j)
            if (same16kPage(pa, nvmeBuffers[j])) return false;
        for (unsigned j = 0; j < i; j+=ath?4U:1U)
            if (buffers[j].pa == pa || (!ath && i>=kQmiCount && (j<kQmiCount ||
                (i>=kCeCount && j<kCeCount) || tx!=deviceRo(j)) && same16kPage(pa,buffers[j].pa))) return false;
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
                         const Buffer *buffers, unsigned count, bool stalls,
                         QmiLeaves *extra=nullptr, AthLeaves *ath=nullptr) {
    memset(&wt, 0, sizeof(wt));
    if(extra)memset(extra,0,sizeof(*extra));
    if(ath)memset(ath,0,sizeof(*ath));
    if(ath ? (extra || count!=kAthPages) : extra ? !extendedCount(count) : count>kMaxBuffers)return;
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
    uint64_t *l3Tables[kAthL3] = { wt.l3_0, wt.l3_1, wt.l3_2, wt.l3_3, wt.l3_4 };
    uint64_t l3Pa[kAthL3] = {
        wifiPa[1] + 0x3000ULL,
        wifiPa[2] + 0x0000ULL,
        wifiPa[2] + 0x1000ULL,
        wifiPa[2] + 0x2000ULL,
        wifiPa[2] + 0x3000ULL,
    };
    if(extra) {
        for(unsigned j=0;j<4;++j) {
            l3Tables[5+j]=extra->l3[j];
            l3Pa[5+j]=wifiPa[3]+4096ULL*j;
        }
    }
    if(ath) {
        for(unsigned j=0;j<kAthL3-5;++j) {
            l3Tables[5+j]=ath->l3[j];
            l3Pa[5+j]=wifiPa[3+j/4]+4096ULL*(j%4);
        }
    }
    for (unsigned t = 0; t < (ath ? kAthL3 : extra ? 9U : 5U); ++t) {
        if (count > t * 512U) wt.l2[l2Base + t] = l3Pa[t] | 3ULL;
    }

    // UXN|PXN, nG=1 (ASID-tagged), AF=1, SH=Inner Shareable, AP[1]=1, Valid Page.
    constexpr uint64_t leaf = (3ULL << 53) | (1ULL << 11) | (1ULL << 10) | (3ULL << 8) | (1ULL << 6) | 3ULL;
    for (unsigned i = 0; i < count; ++i) {
        // AttrIndx 1 = normal Inner/Outer Non-cacheable (MAIR 0x44).
        // Keep legacy WB descriptors unchanged when there is no WC window.
        if(buffers[i].uncached) wt.context[3] |= 0x4400ULL;
        const uint64_t entry = buffers[i].pa | leaf | (buffers[i].uncached ? 4ULL : 0ULL) | (buffers[i].readOnly ? (1ULL << 7) : 0ULL);
        const unsigned index=leafIndex(i,extra!=nullptr);
        l3Tables[index / 512U][index % 512U] = entry;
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
                       State &st, QmiLeaves *extra=nullptr, AthLeaves *ath=nullptr) {
    if (st.attached || st.uncertain) return "wifi-busy";
    st = {};
    if (!validIsolation(wifiPa, buffers, count, nvmePa, nvmeBuffers, nvmeCount, extra!=nullptr, ath!=nullptr))
        return "wifi-smmu-pages";
    if (auto err=checkOwner(bus,nvmeTables,nvmePa)) return err;
    if (nvmeTables.directory[kWifiL1] != 0U) return "wifi-busy";

    if (!matchesNvme(nvmeTables,nvmeBuffers,nvmeCount)) return "nvme-inventory";

    const uint32_t id0 = bus.read(0);
    if (id0 == UINT32_MAX || !(id0 & 2U) || ((id0 >> 27) & 3U) != 1U ||
        ((id0 >> 24) & 3U) >= 2U) return "smmu-id";
    const bool stalls = ((id0 >> 24) & 3U) == 0U;
    populateWifi(wifiTables, wifiPa, buffers, count, stalls,extra,ath);
    if(ath)bus.cleanRange(ath,sizeof(*ath));
    if(extra)bus.cleanRange(extra,sizeof(*extra));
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
        for (unsigned i = 0; i < count; ++i) iovaOut[i] = kWifiIova + 4096ULL * leafIndex(i,extra!=nullptr);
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
