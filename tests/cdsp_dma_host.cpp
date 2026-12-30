// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan test suite for SC8280XP CDSP0 (remoteproc_nsp0) isolated
// Stage-1 4 KiB dynamic SMMU-500 domain (`GaokunCdspSmmu.h`), masked-SMR 0x0420
// stream binding, RO/RW & cache-alias verification, timeout quarantine, and
// MediaRoutes coexistence with Iris + ADSP + SLPI.
#include "GaokunCdspSmmu.h"

#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

static void IOSleep(unsigned) { std::this_thread::yield(); }
#include "GaokunMediaRoutes.h"

using namespace gaokun::cdsp;

namespace {

constexpr uint32_t kSlot      = 210U;
constexpr uint32_t kBank      = 105U;
constexpr uint32_t kCbReg     = 1U;
constexpr uint32_t kCtxOff    = cdspContextOffset(kBank);
constexpr uint32_t kSmrOff    = 0x800U + 4U * kSlot;
constexpr uint32_t kS2crOff   = 0xc00U + 4U * kSlot;
constexpr uint64_t kTableBase = 0x240000000ULL;
constexpr uint64_t kDataBase  = 0x280000000ULL;

struct FakeTablePool {
    static constexpr size_t kMaxPages = 64U;
    alignas(4096) uint64_t storage[kMaxPages][512]{};
    uint64_t phys[kMaxPages]{};
    size_t used = 0U;
    size_t published = 0U;

    void reset() {
        memset(storage, 0, sizeof(storage));
        memset(phys, 0, sizeof(phys));
        used = 0U;
        published = 0U;
    }

    static int allocate(void *cookie, uint64_t *physical, volatile uint64_t **mapping) {
        auto *self = static_cast<FakeTablePool *>(cookie);
        if (self->used >= kMaxPages) return 1;
        const size_t idx = self->used++;
        const uint64_t pa = kTableBase + uint64_t(idx) * 4096ULL;
        memset(self->storage[idx], 0, 4096U);
        self->phys[idx] = pa;
        *physical = pa;
        *mapping = self->storage[idx];
        return 0;
    }

    static volatile uint64_t *find(void *cookie, uint64_t physical) {
        auto *self = static_cast<FakeTablePool *>(cookie);
        for (size_t i = 0U; i < self->used; ++i) {
            if (self->phys[i] == physical) return self->storage[i];
        }
        return nullptr;
    }

    static int overlaps(void *cookie, uint64_t physical, uint64_t bytes) {
        auto *self = static_cast<FakeTablePool *>(cookie);
        for (size_t i = 0U; i < self->used; ++i) {
            if (self->phys[i] < physical + bytes && physical < self->phys[i] + 4096ULL) {
                return 1;
            }
        }
        return 0;
    }

    static int publish(void *cookie, volatile uint64_t *, size_t bytes) {
        auto *self = static_cast<FakeTablePool *>(cookie);
        assert(bytes > 0U && (bytes & 4095U) == 0U);
        ++self->published;
        return 0;
    }

    // Walk 32-bit 4 KiB LPAE (start level 1) to verify actual hardware L3 PTEs.
    uint64_t walkPte(uint64_t rootPa, uint32_t va) const {
        auto lookup = [&](uint64_t pa) -> const uint64_t * {
            for (size_t i = 0U; i < used; ++i) {
                if (phys[i] == pa) return storage[i];
            }
            return nullptr;
        };
        const uint64_t *l1 = lookup(rootPa);
        if (!l1) return 0ULL;
        const uint64_t e1 = l1[(va >> 30) & 3U];
        if ((e1 & 3U) != 3U) return 0ULL;
        const uint64_t *l2 = lookup(e1 & 0x0000fffffffff000ULL);
        if (!l2) return 0ULL;
        const uint64_t e2 = l2[(va >> 21) & 511U];
        if ((e2 & 3U) != 3U) return 0ULL;
        const uint64_t *l3 = lookup(e2 & 0x0000fffffffff000ULL);
        if (!l3) return 0ULL;
        return l3[(va >> 12) & 511U];
    }
};

struct MockAppsSmmu {
    uint32_t regs[kSmmuAperture / 4U]{};
    uint32_t bank      = kBank;
    uint32_t cbReg     = kCbReg;
    uint32_t slot      = kSlot;
    uint32_t priorS2cr = 0U;
    uint32_t tlbivalCount = 0U;
    uint32_t tlbiasidCount = 0U;
    bool     failWrites = false;

    uint32_t &reg(size_t off) {
        assert((off & 3U) == 0U && off < kSmmuAperture);
        return regs[off / 4U];
    }

    void initDefault(uint32_t b = kBank, uint32_t r = kCbReg, uint32_t sl = kSlot) {
        memset(regs, 0, sizeof(regs));
        bank = b;
        cbReg = r;
        slot = sl;
        priorS2cr = 0U;
        tlbivalCount = 0U;
        tlbiasidCount = 0U;
        failWrites = false;

        reg(0x000U) = 0x00230406U; // CR0 matching globalPolicy
        reg(0x020U) = kSmmuExpectedId0;
        reg(0x024U) = kSmmuExpectedId1;
        reg(0x028U) = kSmmuExpectedId2;
        reg(0x048U) = 0U;

        // Populate realistic active SC8280XP subsystems (Iris, ADSP, SLPI CB104, FW CB120).
        reg(0x800U + 4U * 0U) = 0x80000521U; reg(0xc00U + 4U * 0U) = kReservedSlpiBank;
        reg(0x800U + 4U * 1U) = 0x80000c01U; reg(0xc00U + 4U * 1U) = kReservedAdspBank;
        reg(0x800U + 4U * 2U) = 0x84002a00U; reg(0xc00U + 4U * 2U) = kReservedIrisBank;
        reg(0x800U + 4U * 3U) = 0x84002a02U; reg(0xc00U + 4U * 3U) = kFirmwareHighFirst;

        for (uint32_t i = 0U; i < kSmmuBanks; ++i) {
            reg(0x1000U + 4U * i) = kSmmuFaultAttr;
            reg(cdspContextOffset(i)) = 0x000000e0U; // M=0, non-RAZ/WI
        }
    }

    ArmSmmu4KIo io() {
        return {this, kSmmuAperture, r32, r64, w32, w64, [](void *) { return 0; }};
    }

    static int r32(void *p, size_t off, uint32_t *val) {
        auto &m = *static_cast<MockAppsSmmu *>(p);
        const uint32_t ctx = cdspContextOffset(m.bank);
        assert((off & 3U) == 0U);
        assert(off < 0x2000U || (off >= ctx && off < ctx + kSmmuPage));
        *val = m.reg(off);
        return 0;
    }

    static int r64(void *p, size_t off, uint64_t *val) {
        auto &m = *static_cast<MockAppsSmmu *>(p);
        const uint32_t ctx = cdspContextOffset(m.bank);
        assert(off == ctx + 0x20U || off == ctx + 0x28U);
        *val = uint64_t(m.reg(off)) | (uint64_t(m.reg(off + 4U)) << 32);
        return 0;
    }

    static int w32(void *p, size_t off, uint32_t val) {
        auto &m = *static_cast<MockAppsSmmu *>(p);
        if (m.failWrites) return 1;
        const uint32_t ctx = cdspContextOffset(m.bank);
        const uint32_t attr = cdspAttrOffset(m.bank);
        assert((off & 3U) == 0U);
        if (off >= ctx && off < ctx + kSmmuPage) {
            if (off == ctx + 0x58U) {
                m.reg(off) &= ~val;
                return 0;
            }
            if (off == ctx + 0x610U) {
                ++m.tlbiasidCount;
                return 0;
            }
            if (off == ctx + 0x7f0U) {
                return 0;
            }
            m.reg(off) = val;
            return 0;
        }
        const bool isAttr = (off == attr || off == attr + 0x800U);
        const bool isSmr = allowsSmrWrite(m.slot, m.priorS2cr, m.cbReg, m.bank, off, val);
        // Enforce strict narrow write-gate just like kernel GaokunVideoDma.cpp!
        assert(isAttr || isSmr);
        m.reg(off) = val;
        return 0;
    }

    static int w64(void *p, size_t off, uint64_t val) {
        auto &m = *static_cast<MockAppsSmmu *>(p);
        if (m.failWrites) return 1;
        const uint32_t ctx = cdspContextOffset(m.bank);
        if (off == ctx + 0x20U || off == ctx + 0x28U) {
            m.reg(off) = static_cast<uint32_t>(val & 0xFFFFFFFFULL);
            m.reg(off + 4U) = static_cast<uint32_t>(val >> 32);
            return 0;
        }
        assert(ownsCdspTlbival(m.bank, off, val));
        ++m.tlbivalCount;
        return 0;
    }
};

void *hostAlloc(void *, size_t n) { return std::malloc(n); }
void hostFree(void *, void *p, size_t) { std::free(p); }

void testTlbivalWriteGate() {
    assert(ownsCdspTlbival(105U, cdspContextOffset(105U) + 0x620U, (105ULL << 48) | (0x10000000ULL >> 12)));
    assert(ownsCdspTlbival(112U, cdspContextOffset(112U) + 0x620U, (112ULL << 48) | (0xeffff000ULL >> 12)));
    // Reject SLPI CB104, wrong ASID, wrong offset, IOVA below min or >= 0xf0000000!
    assert(!ownsCdspTlbival(104U, cdspContextOffset(104U) + 0x620U, (104ULL << 48) | (0x10000000ULL >> 12)));
    assert(!ownsCdspTlbival(105U, cdspContextOffset(105U) + 0x620U, (106ULL << 48) | (0x10000000ULL >> 12)));
    assert(!ownsCdspTlbival(105U, cdspContextOffset(105U) + 0x618U, (105ULL << 48) | (0x10000000ULL >> 12)));
    assert(!ownsCdspTlbival(105U, cdspContextOffset(105U) + 0x620U, (105ULL << 48) | (0x0ffff000ULL >> 12)));
    assert(!ownsCdspTlbival(105U, cdspContextOffset(105U) + 0x620U, (105ULL << 48) | (0xf0000000ULL >> 12)));
}

void testMaskedSmrDynamicMapUnmapAndAliases() {
    FakeTablePool pool{};
    pool.reset();
    MockAppsSmmu hw{};
    hw.initDefault(kBank, kCbReg, kSlot);

    const ArmSmmu4KTablePages tp{&pool, FakeTablePool::allocate, FakeTablePool::find, FakeTablePool::overlaps};
    const ArmSmmu4KLiveVisibility vis{&pool, FakeTablePool::publish};
    const CdspDomainMemory memOps{nullptr, hostAlloc, hostFree};

    CdspSmmuDomain dom{};
    // Reject forbidden cb_reg=9 and cb_reg=10
    assert(dom.prepare(memOps, &tp, vis, 9U) != 0);
    assert(dom.prepare(memOps, &tp, vis, 10U) != 0);

    // Prepare & open valid cb_reg=1 on CB105, slot 210
    assert(dom.prepare(memOps, &tp, vis, kCbReg) == 0);
    CdspBankReport rep{};
    // Reject SLPI CB104 and FW CB120
    assert(dom.open(hw.io(), 104U, kSlot, 0U, rep) != 0);
    assert(dom.open(hw.io(), 120U, kSlot, 0U, rep) != 0);

    assert(dom.open(hw.io(), kBank, kSlot, 0U, rep) == 0);
    assert(rep.attached && rep.phase == 5U && !rep.retained);
    assert(hw.reg(kSmrOff) == 0x84203181U); // VALID | mask 0x0420 | SID 0x3181
    assert(hw.reg(kS2crOff) == kBank);
    assert((hw.reg(kCtxOff) & 1U) == 1U);   // SCTLR.M == 1
    // Verify SLPI CB104 SMR/S2CR was NEVER disturbed!
    assert(hw.reg(0x800U) == 0x80000521U && hw.reg(0xc00U) == kReservedSlpiBank);

    // 1. Map a scattered 32 KiB coherent RW buffer (2 non-contiguous 16 KiB pages).
    const CdspPhysSegment rwSegs[2] = {
        {kDataBase + 0x00000ULL, 16384ULL},
        {kDataBase + 0x40000ULL, 16384ULL},
    };
    uint32_t iova1 = 0U, sz1 = 0U;
    uint64_t dsp1 = 0ULL;
    assert(dom.mapSegments(rwSegs, 2U, false, true, GAOKUN_CDSP_PAGE_ALIGN, iova1, dsp1, sz1) == 0);
    assert(iova1 == 0x10000000U && sz1 == 32768U && dsp1 == 0x0000000110000000ULL);

    // Inspect actual Stage-1 L3 PTEs: RW (AP[7]=0), unprivileged (AP[6]=1), WB-WA (attrIdx=1 -> bit2=1), ISH (bits[9:8]=3), UXN/PXN=3!
    const uint64_t pteRw0 = pool.walkPte(dom.arena.config.table_physical, iova1);
    const uint64_t pteRw1 = pool.walkPte(dom.arena.config.table_physical, iova1 + 16384U);
    assert((pteRw0 & 0x0000fffffffff000ULL) == kDataBase);
    assert((pteRw1 & 0x0000fffffffff000ULL) == kDataBase + 0x40000ULL);
    assert((pteRw0 & (1ULL << 7)) == 0ULL);      // RW
    assert((pteRw0 & (1ULL << 6)) != 0ULL);      // unprivileged
    assert(((pteRw0 >> 2) & 7ULL) == 1ULL);      // WB-WA
    assert(((pteRw0 >> 8) & 3ULL) == 3ULL);      // Inner-Shareable
    assert(((pteRw0 >> 53) & 3ULL) == 3ULL);     // PXN | UXN (NX)

    // 2. Map a 16 KiB coherent Read-Only buffer (AP[7] MUST be 1, PXN|UXN MUST be 3!).
    const CdspPhysSegment roSeg[1] = {{kDataBase + 0x80000ULL, 16384ULL}};
    uint32_t iova2 = 0U, sz2 = 0U;
    uint64_t dsp2 = 0ULL;
    assert(dom.mapSegments(roSeg, 1U, true, true, GAOKUN_CDSP_PAGE_ALIGN, iova2, dsp2, sz2) == 0);
    assert(iova2 == 0x10008000U && sz2 == 16384U && dsp2 == 0x0000000110008000ULL);
    const uint64_t pteRo = pool.walkPte(dom.arena.config.table_physical, iova2);
    assert((pteRo & (1ULL << 7)) != 0ULL);       // AP_RO set!
    assert(((pteRo >> 2) & 7ULL) == 1ULL);       // WB-WA
    assert(((pteRo >> 53) & 3ULL) == 3ULL);      // PXN | UXN (NX)

    // 2b. Map an executable RW User PD init_mem segment (PXN|UXN MUST be 0!).
    const CdspPhysSegment execSeg[1] = {{kDataBase + 0x100000ULL, 65536ULL}};
    uint32_t iovaExec = 0U, szExec = 0U;
    uint64_t dspExec = 0ULL;
    assert(dom.mapSegments(execSeg, 1U, false, true, 1U << 20, iovaExec, dspExec, szExec, true) == 0);
    assert((iovaExec & ((1U << 20) - 1U)) == 0U && szExec == 65536U);
    const uint64_t pteExec = pool.walkPte(dom.arena.config.table_physical, iovaExec);
    assert((pteExec & (1ULL << 7)) == 0ULL);     // RW
    assert((pteExec & (1ULL << 6)) != 0ULL);     // unprivileged
    assert(((pteExec >> 2) & 7ULL) == 1ULL);     // WB-WA
    assert(((pteExec >> 8) & 3ULL) == 3ULL);     // Inner-Shareable
    assert(((pteExec >> 53) & 3ULL) == 0ULL);    // PXN=0, UXN=0 (executable for Hexagon User PD!)

    // 3. Conflicting physical cache-attribute alias (same PA as rwSegs[0], but NC!) MUST FAIL cleanly!
    const CdspPhysSegment aliasSeg[1] = {{kDataBase + 0x00000ULL, 16384ULL}};
    uint32_t iovaBad = 0U, szBad = 0U;
    uint64_t dspBad = 0ULL;
    assert(dom.mapSegments(aliasSeg, 1U, false, false, GAOKUN_CDSP_PAGE_ALIGN, iovaBad, dspBad, szBad) != 0);
    assert(!dom.poisoned && !dom.retained); // Refused BEFORE any table writes!

    // 4. Reject non-overlapping NC buffer with PA overlapping page-table pool!
    const CdspPhysSegment ptOverlap[1] = {{kTableBase, 16384ULL}};
    assert(dom.mapSegments(ptOverlap, 1U, false, true, GAOKUN_CDSP_PAGE_ALIGN, iovaBad, dspBad, szBad) != 0);
    assert(!dom.poisoned);

    // 5. Reject closing bank while mappings remain active!
    assert(!dom.close(rep));
    assert(dom.retained == true); // close() refuses dirty close -> test clean unmap path on fresh instance below.
    dom.freeHostMeta();
}

void testCleanCloseAndQuarantineRetention() {
    // A. Full clean lifecycle: open -> map -> unmap -> close -> restored == true!
    {
        FakeTablePool pool{};
        pool.reset();
        MockAppsSmmu hw{};
        hw.initDefault(106U, 2U, 209U);
        const ArmSmmu4KTablePages tp{&pool, FakeTablePool::allocate, FakeTablePool::find, FakeTablePool::overlaps};
        const ArmSmmu4KLiveVisibility vis{&pool, FakeTablePool::publish};
        const CdspDomainMemory memOps{nullptr, hostAlloc, hostFree};

        CdspSmmuDomain dom{};
        assert(dom.prepare(memOps, &tp, vis, 2U) == 0);
        CdspBankReport rep{};
        assert(dom.open(hw.io(), 106U, 209U, 0U, rep) == 0);
        assert(hw.reg(0x800U + 4U * 209U) == 0x84203182U);

        const CdspPhysSegment seg[1] = {{kDataBase + 0x100000ULL, 65536ULL}};
        uint32_t iova = 0U, sz = 0U;
        uint64_t dsp = 0ULL;
        assert(dom.mapSegments(seg, 1U, false, true, GAOKUN_CDSP_PAGE_ALIGN, iova, dsp, sz) == 0);
        assert(dsp == 0x0000000210000000ULL);
        assert(dom.unmapIova(iova, sz) == 0);
        assert(hw.tlbivalCount > 0U);
        assert(pool.walkPte(dom.arena.config.table_physical, iova) == 0ULL);

        assert(dom.close(rep));
        assert(rep.restored && !rep.retained && !rep.attached);
        assert(hw.reg(0x800U + 4U * 209U) == 0U);
        assert(hw.reg(0xc00U + 4U * 209U) == 0U);
        assert(hw.reg(cdspAttrOffset(106U)) == kSmmuFaultAttr);
        assert((hw.reg(cdspContextOffset(106U)) & 1U) == 0U);
        dom.freeHostMeta();
    }

    // B. Overlapping alias SMR (0x35a1) already present -> open() fails closed & rolls back!
    {
        FakeTablePool pool{};
        pool.reset();
        MockAppsSmmu hw{};
        hw.initDefault(105U, 1U, 208U);
        hw.reg(0x800U + 4U * 50U) = 0x800035a1U; // overlaps 0x84203181!
        hw.reg(0xc00U + 4U * 50U) = 110U;
        const ArmSmmu4KTablePages tp{&pool, FakeTablePool::allocate, FakeTablePool::find, FakeTablePool::overlaps};
        const ArmSmmu4KLiveVisibility vis{&pool, FakeTablePool::publish};
        const CdspDomainMemory memOps{nullptr, hostAlloc, hostFree};

        CdspSmmuDomain dom{};
        assert(dom.prepare(memOps, &tp, vis, 1U) == 0);
        CdspBankReport rep{};
        assert(dom.open(hw.io(), 105U, 208U, 0U, rep) != 0);
        assert(hw.reg(0x800U + 4U * 208U) == 0U);
        assert(hw.reg(0xc00U + 4U * 208U) == 0U);
        dom.freeHostMeta();
    }

    // C. PR #135 Timeout Quarantine: markQuarantined() locks bank permanently!
    {
        FakeTablePool pool{};
        pool.reset();
        MockAppsSmmu hw{};
        hw.initDefault(107U, 3U, 207U);
        const ArmSmmu4KTablePages tp{&pool, FakeTablePool::allocate, FakeTablePool::find, FakeTablePool::overlaps};
        const ArmSmmu4KLiveVisibility vis{&pool, FakeTablePool::publish};
        const CdspDomainMemory memOps{nullptr, hostAlloc, hostFree};

        CdspSmmuDomain dom{};
        assert(dom.prepare(memOps, &tp, vis, 3U) == 0);
        CdspBankReport rep{};
        assert(dom.open(hw.io(), 107U, 207U, 0U, rep) == 0);
        const CdspPhysSegment seg[1] = {{kDataBase + 0x200000ULL, 16384ULL}};
        uint32_t iova = 0U, sz = 0U;
        uint64_t dsp = 0ULL;
        assert(dom.mapSegments(seg, 1U, false, true, GAOKUN_CDSP_PAGE_ALIGN, iova, dsp, sz) == 0);

        dom.markQuarantined(rep);
        assert(rep.retained && !rep.restored);
        assert(dom.unmapIova(iova, sz) != 0);
        assert(dom.mapSegments(seg, 1U, false, true, GAOKUN_CDSP_PAGE_ALIGN, iova, dsp, sz) != 0);
        assert(!dom.close(rep));
        // Hardware translation stays intact (never torn down under DSP's feet!).
        assert(hw.reg(0x800U + 4U * 207U) == 0x84203183U);
        assert((hw.reg(cdspContextOffset(107U)) & 1U) == 1U);
        dom.freeHostMeta();
    }
}

void testMediaRoutesCoexistence() {
    gaokun::MediaRoutes routes{};
    {
        gaokun::MediaLease lease(routes);
        assert(lease.capacity(200U) == 200U);
        // SLPI claims CB104 (1 persistent SMR)
        lease.claimPersistent(1U);
        // CDSP claims CB105 (1 persistent SMR)
        lease.claimPersistent(1U);
        assert(lease.capacity(198U) == 200U);
        // Iris runs concurrently (2 transient SMRs)
        const int rc = lease.video(10U, 11U, [&]() {
            assert(routes.owned == 4U);
            return 0;
        });
        assert(rc == 0 && routes.owned == 2U);
        // CDSP releases CB105 cleanly
        lease.releasePersistent(1U);
        assert(lease.capacity(199U) == 200U);
        lease.releasePersistent(1U);
        assert(lease.capacity(200U) == 200U);
    }
}

} // namespace

int main() {
    testTlbivalWriteGate();
    testMaskedSmrDynamicMapUnmapAndAliases();
    testCleanCloseAndQuarantineRetention();
    testMediaRoutesCoexistence();
    std::puts("PASS cdsp_dma_host (masked-SMR 0x0420, ArmSmmu4KLive multi-buffer RO/RW/alias, CB105..112, quarantine & MediaRoutes)");
    return 0;
}
