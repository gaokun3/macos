// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan test for SC8280XP SLPI FastRPC CB104 (SID 0x0521) ArmSmmu4K
// isolated Stage-1 4 KiB DMA domain + MediaRoutes persistent slot accounting.
#include "GaokunSlpiDma.h"
#include <atomic>
#include <cassert>
#include <cstdio>
#include <cstring>
#include <thread>

static void IOSleep(unsigned) { std::this_thread::yield(); }
#include "GaokunMediaRoutes.h"

using namespace gaokun::slpi;
using namespace gaokun::video;

namespace {

constexpr uint32_t kSlot = 211U;
constexpr uint32_t kSmrOff = 0x800U + 4U * kSlot;
constexpr uint32_t kS2crOff = 0xc00U + 4U * kSlot;
constexpr uint64_t kPoolPa = 0x240000000ULL;
constexpr uint64_t kDataPa = kPoolPa + 0x40000ULL;

alignas(16384) uint64_t gTables[SlpiDma::pool / 8U];
uint32_t gRegs[kAperture / 4U];

uint32_t &reg(size_t at) {
    assert(!(at & 3U) && (at < kAppsSmmuGrSize ||
                          (at >= SlpiDma::context && at < SlpiDma::context + kPage)));
    return gRegs[at / 4U];
}

struct MockSmmu {
    bool failContext = false;
    SlpiMapResult report{};
    StreamSurvey survey{SlpiDma::sid, SlpiDma::bank};
    ArmSmmu4KIo io{this, kAperture, r32, r64, w32, w64, [](void *) { return 0; }};
    SlpiDma domain{io, report, gTables, kPoolPa, kDataPa};

    MockSmmu() {
        memset(gTables, 0, sizeof(gTables));
        memset(gRegs, 0, sizeof(gRegs));
        reg(0U) = 0x230406U;
        reg(0x20U) = 0x7c017ed4U;
        reg(0x24U) = 0x6000007fU;
        reg(0x28U) = 0x5111U;
        reg(SlpiDma::context) = 0x9ace116U;
        reg(SlpiDma::attr) = kFault;
        // Simulate active UEFI VPU firmware stream on slot 7 (bank 120) and ADSP CB103.
        reg(0x800U + 4U * 7U) = 0x84002a02U;
        reg(0xc00U + 4U * 7U) = 0x3000078U;
        reg(0x1000U + 4U * 103U) = kFault;
        survey.complete = true;
        survey.attr = kFault;
    }

    static int r32(void *, size_t off, uint32_t *val) {
        *val = reg(off);
        return 0;
    }

    static int r64(void *, size_t off, uint64_t *val) {
        *val = reg(off) | (static_cast<uint64_t>(reg(off + 4U)) << 32);
        return 0;
    }

    static int w32(void *p, size_t off, uint32_t val) {
        auto &m = *static_cast<MockSmmu *>(p);
        if (off < kAppsSmmuGrSize && off != SlpiDma::attr && off != SlpiDma::attr + 0x800U) {
            assert(SlpiDma::allows(kSlot, m.domain.saved, off, val));
        }
        if (off == SlpiDma::context + 0x58U) reg(off) &= ~val;
        else reg(off) = val;
        return m.failContext && off == SlpiDma::context + 0x30U;
    }

    static int w64(void *p, size_t off, uint64_t val) {
        assert(off == SlpiDma::context + 0x20U || off == SlpiDma::context + 0x28U);
        return w32(p, off, static_cast<uint32_t>(val)) ||
               w32(p, off + 4U, static_cast<uint32_t>(val >> 32));
    }
};

void testOpenVerifyClose() {
    MockSmmu m;
    assert(m.domain.open(m.survey, 0x230406U, kSlot, 0U) == 0);
    assert(m.report.phase == 5U);
    assert(m.report.leaves == 16U);
    assert(!m.report.retained);
    assert(reg(kSmrOff) == (0x80000000U | SlpiDma::sid));
    assert(reg(kS2crOff) == SlpiDma::bank);
    assert((reg(SlpiDma::context) & 1U) == 1U);
    assert(m.domain.healthy());

    // Verify exact 3-level 4 KiB page tables: 16 RW non-executable NC leaves at IOVA 0x10000000.
    const uint64_t *l1 = gTables;
    const uint64_t *l2 = gTables + 512U;
    const uint64_t *l3 = gTables + 1024U;
    for (unsigned i = 0U; i < 512U; ++i) {
        assert(l1[i] == (i == 0U ? kPoolPa + 4096U + 3U : 0U));
        assert(l2[i] == (i == SlpiDma::iova / (2U << 20) ? kPoolPa + 8192U + 3U : 0U));
        const uint64_t expectedPte = (kDataPa + i * 4096ULL) | (3ULL << 53) | 0xe43ULL;
        assert(l3[i] == (i < 16U ? expectedPte : 0U));
    }

    assert(m.domain.close());
    assert(m.report.restored && !m.report.retained);
    assert(reg(kSmrOff) == 0U && reg(kS2crOff) == 0U);
    assert(reg(SlpiDma::attr) == kFault && reg(SlpiDma::attr + 0x800U) == 0U);
    assert((reg(SlpiDma::context) & 1U) == 0U);
}

void testRejectConflictAndFaultRetention() {
    // 1. Pre-existing SMR match must refuse before any write.
    {
        MockSmmu m;
        m.survey.matches = 1U;
        assert(m.domain.open(m.survey, 0x230406U, kSlot, 0U) == -2);
        assert(reg(kSmrOff) == 0U && reg(SlpiDma::attr) == kFault);
    }
    // 2. Context fault during active session forces retention on close() (no UAF!).
    {
        MockSmmu m;
        assert(m.domain.open(m.survey, 0x230406U, kSlot, 0U) == 0);
        reg(SlpiDma::context + 0x58U) = 2U; // translation fault
        assert(!m.domain.close());
        assert(m.report.retained && !m.report.restored);
        assert(m.report.fault == 2U);
    }
    // 3. Context programming failure retains when writes already occurred.
    {
        MockSmmu m;
        m.failContext = true;
        assert(m.domain.open(m.survey, 0x230406U, kSlot, 0U) == -8);
        assert(m.report.retained);
    }
    // 4. Write-filter rejects any other SMR slot or bank.
    assert(!SlpiDma::allows(kSlot, 0U, 0x800U + 4U * 7U, 0U));
    assert(!SlpiDma::allows(kSlot, 0U, kSmrOff, 0x80000c01U));
    assert(!SlpiDma::allows(kSlot, 0U, kS2crOff, 103U));
    assert(SlpiDma::allows(kSlot, 0U, kSmrOff, 0x80000521U));
    assert(SlpiDma::allows(kSlot, 0U, kS2crOff, 104U));
}

void testPersistentMediaRoutesCoexistence() {
    gaokun::MediaRoutes routes{};
    unsigned freeSlots = 20U;

    // SLPI claims 1 persistent SMR slot.
    {
        gaokun::MediaLease lease(routes);
        assert(lease.capacity(freeSlots) == 20U);
        freeSlots -= 1U;
        lease.claimPersistent(1U);
        assert(lease.capacity(freeSlots) == 20U);
    }
    // Iris (2 slots) + ADSP (1 slot) still observe exact total capacity 20.
    {
        gaokun::MediaLease lease(routes);
        const unsigned initCap = lease.capacity(freeSlots);
        assert(initCap == 20U);
        freeSlots -= 2U;
        const int rc = lease.streaming(2U, [&]() {
            gaokun::MediaLease adspLease(routes);
            assert(adspLease.capacity(freeSlots) == 20U);
            freeSlots -= 1U;
            return adspLease.streaming(1U, [&]() {
                assert(freeSlots == 16U);
                freeSlots += 1U;
                return 0;
            });
        });
        assert(rc == 0);
        freeSlots += 2U;
        assert(lease.capacity(freeSlots) == initCap);
    }
    // SLPI releases its 1 persistent SMR slot cleanly.
    {
        gaokun::MediaLease lease(routes);
        freeSlots += 1U;
        lease.releasePersistent(1U);
        assert(lease.capacity(freeSlots) == 20U);
    }
    assert(freeSlots == 20U && routes.owned == 0U && !routes.busy);
}

} // namespace

int main() {
    testOpenVerifyClose();
    testRejectConflictAndFaultRetention();
    testPersistentMediaRoutesCoexistence();
    std::puts("PASS slpi_dma_host (CB104 SID 0x0521 16x4K RW NX Stage-1 + MediaRoutes coexistence)");
    return 0;
}
