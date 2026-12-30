// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan deterministic test suite for SC8280XP CDSP0 (nsp0) core:
//   - GaokunCdspAbi.h layout, cb_reg whitelist, QuRT 64-bit DMA address encoding
//   - GaokunCdspIova.h 100,000-op randomized alloc/free/coalesce/overflow stress
//   - GaokunCdspDma.h IPCC signal truth, masked-SMR 0x0420 overlap & CB partition
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>

#include "GaokunCdspAbi.h"
#include "GaokunCdspIova.h"
#include "GaokunCdspDma.h"

namespace {

struct LiveAlloc {
    uint32_t iova;
    uint32_t size;
};

static uint32_t xorshift32(uint32_t &state) {
    uint32_t x = state;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    state = x;
    return x;
}

void testAbiAndCbRegWhitelist() {
    // 1. Valid non-secure compute-cb regs: 1..8 and 11..15; forbidden: 0, 9, 10, >=16.
    for (uint32_t r = 0U; r <= 32U; ++r) {
        const bool expect = (r >= 1U && r <= 8U) || (r >= 11U && r <= 15U);
        assert((gaokun_cdsp_valid_cb_reg(r) != 0) == expect);
        if (expect) {
            assert(gaokun_cdsp_cb_reg_sid(r) == (0x3180U | r));
            assert(gaokun::cdsp::encodeMaskedSmr(r) == (0x84203180U | r));
        } else {
            assert(gaokun_cdsp_cb_reg_sid(r) == 0U);
            assert(gaokun::cdsp::encodeMaskedSmr(r) == 0U);
        }
    }
    assert(!gaokun_cdsp_valid_cb_reg(9U));  // compute-cb@9 is SECURE -> EL2 SEA!
    assert(!gaokun_cdsp_valid_cb_reg(10U)); // absent/reserved!
    assert(!gaokun_cdsp_valid_cb_reg(UINT32_MAX));

    // 2. QuRT 64-bit DMA address encoding & 0xf0000000 ceiling (0x8000054d guard).
    uint64_t addr = 0ULL;
    assert(gaokun_cdsp_encode_checked(1U, 0x10000000U, 0x4000U, &addr) == 1);
    assert(addr == 0x0000000110000000ULL);
    assert(gaokun_cdsp_encode_checked(15U, 0xefffc000U, 0x4000U, &addr) == 1);
    assert(addr == 0x0000000fefffc000ULL);

    // Reject crossing 0xf0000000, below 0x10000000, unaligned, zero size, wraparound, or cb_reg=9!
    assert(gaokun_cdsp_encode_checked(1U, 0xefffc000U, 0x8000U, &addr) == 0);
    assert(gaokun_cdsp_encode_checked(1U, 0xf0000000U, 0x4000U, &addr) == 0);
    assert(gaokun_cdsp_encode_checked(1U, 0x0fffc000U, 0x4000U, &addr) == 0);
    assert(gaokun_cdsp_encode_checked(1U, 0x10001000U, 0x4000U, &addr) == 0);
    assert(gaokun_cdsp_encode_checked(1U, 0x10000000U, 0x1000U, &addr) == 0);
    assert(gaokun_cdsp_encode_checked(1U, 0x10000000U, 0U, &addr) == 0);
    assert(gaokun_cdsp_encode_checked(1U, 0x80000000U, 0x90000000U, &addr) == 0);
    assert(gaokun_cdsp_encode_checked(9U, 0x10000000U, 0x4000U, &addr) == 0);
    assert(gaokun_cdsp_encode_checked(10U, 0x10000000U, 0x4000U, &addr) == 0);
    // 3. Verify UserClient ABI structs & exact byte sizes (matching #651/#654).
    static_assert(sizeof(gaokun_cdsp_info_t) == 64U);
    static_assert(sizeof(gaokun_cdsp_session_init_req_t) == 32U);
    static_assert(sizeof(gaokun_cdsp_session_init_resp_t) == 32U);
    static_assert(sizeof(gaokun_cdsp_alloc_dma_req_t) == 16U);
    static_assert(sizeof(gaokun_cdsp_import_iosurface_req_t) == 24U);
    static_assert(sizeof(gaokun_cdsp_buf_resp_t) == 32U);
    static_assert(sizeof(gaokun_cdsp_invoke_arg_t) == 24U);
    static_assert(sizeof(gaokun_cdsp_invoke_req_t) == 400U);
    static_assert(sizeof(gaokun_cdsp_invoke_resp_t) == 16U);
    static_assert(sizeof(gaokun_cdsp_listener_req_t) == 32U);
    static_assert(sizeof(gaokun_cdsp_listener_resp_t) == 24U);
    static_assert(sizeof(gaokun_cdsp_req_mmap_req_t) == 24U);
    static_assert(sizeof(gaokun_cdsp_req_mmap_resp_t) == 24U);
    static_assert(sizeof(gaokun_cdsp_req_munmap_req_t) == 24U);
    static_assert(sizeof(gaokun_cdsp_req_munmap_resp_t) == 8U);
    static_assert(GaokunCdspMethodReqMmap == 13U);
    static_assert(GaokunCdspMethodReqMunmap == 14U);
    static_assert(GAOKUN_CDSP_REQ_MMAP_ABI_DEFINED == 1);
    static_assert(GAOKUN_CDSP_MMAP_ADD_PAGES == 0x1000U);
    static_assert(GAOKUN_CDSP_REQ_MMAP_MAX_BYTES == 32U * 1024U * 1024U);
    static_assert(GAOKUN_CDSP_ATTR_UNSIGNED_MODULE == (1U << 3));
    static_assert(GAOKUN_CDSP_MAX_INVOKE_ARGS == 16U);
}

void testIovaAllocatorBoundariesAndFuzz() {
    gaokun::cdsp::IovaAllocator<256U> alloc{};

    // Uninitialized & forbidden cb_reg rejection
    uint32_t iova = 0U, actual = 0U;
    uint64_t dsp = 0ULL;
    assert(!alloc.valid());
    assert(!alloc.alloc(16384U, iova, &dsp));
    assert(!alloc.init(0U));
    assert(!alloc.init(9U));
    assert(!alloc.init(10U));
    assert(!alloc.init(16U));
    assert(!alloc.valid() && alloc.checkInvariants());

    // Valid init on cb_reg = 1
    assert(alloc.init(1U));
    assert(alloc.valid() && alloc.cbReg() == 1U && alloc.sid() == 0x3181U);
    assert(alloc.freeSegmentCount() == 1U && alloc.allocatedCount() == 0U && alloc.mappedBytes() == 0ULL);
    assert(alloc.checkInvariants());

    // Alignment, rounding up to 16 KiB, invalid alignment & overflow checks
    assert(!alloc.alloc(0U, iova));
    assert(!alloc.alloc(0xe0000001U, iova));
    assert(!alloc.alloc(16384U, iova, nullptr, 4096U));  // < 16 KiB align rejected
    assert(!alloc.alloc(16384U, iova, nullptr, 24576U)); // non-power-of-two rejected
    assert(alloc.alloc(1U, iova, &dsp, 16384U, &actual));
    assert(iova == 0x10000000U && actual == 16384U && dsp == 0x0000000110000000ULL);
    // Allocate with 1 MiB alignment -> creates left gap [0x10004000, 0x10100000) and allocates 0x10100000
    uint32_t iova2 = 0U, actual2 = 0U;
    assert(alloc.alloc(100000U, iova2, &dsp, 1U << 20, &actual2));
    assert(iova2 == 0x10100000U && actual2 == 114688U && dsp == 0x0000000110100000ULL);
    assert(alloc.freeSegmentCount() == 2U && alloc.checkInvariants());

    // Double-free, mismatched size, partial free rejected without corrupting state
    assert(!alloc.free(iova2, actual2 + 16384U));
    assert(!alloc.free(iova2 + 16384U, actual2 - 16384U));
    assert(!alloc.free(0x20000000U, 16384U));
    assert(alloc.free(iova, actual));
    assert(!alloc.free(iova, actual)); // double free
    assert(alloc.free(iova2, actual2));
    assert(alloc.mappedBytes() == 0ULL && alloc.allocatedCount() == 0U && alloc.freeSegmentCount() == 1U);
    assert(alloc.checkInvariants());

    // Full 3.5 GiB exhaustion + exact 0xf0000000 ceiling check
    uint32_t big1 = 0U, big2 = 0U;
    assert(alloc.alloc(0x80000000U, big1));
    assert(alloc.alloc(0x60000000U, big2));
    assert(big1 == 0x10000000U && big2 == 0x90000000U);
    assert(big2 + 0x60000000U == 0xf0000000U);
    assert(alloc.mappedBytes() == 0xe0000000ULL && alloc.freeSegmentCount() == 0U);
    assert(!alloc.alloc(16384U, iova)); // 0 bytes left
    assert(alloc.free(big1, 0x80000000U) && alloc.free(big2, 0x60000000U));
    assert(alloc.mappedBytes() == 0ULL && alloc.freeSegmentCount() == 1U && alloc.checkInvariants());

    // 100,000-iteration randomized alloc/free stress test under ASan+UBSan
    assert(alloc.init(11U)); // cb_reg = 0xb (SID 0x318b)
    std::vector<LiveAlloc> live;
    live.reserve(256U);
    uint32_t rng = 0x51a7c0deU;
    static constexpr uint32_t kAligns[4] = {16384U, 16384U, 65536U, 1048576U};

    for (unsigned step = 0U; step < 100000U; ++step) {
        const uint32_t r = xorshift32(rng);
        const bool doAlloc = live.empty() || (live.size() < 200U && (r & 1U) == 0U);
        if (doAlloc) {
            const uint32_t align = kAligns[(r >> 1) & 3U];
            // Mix small (1 B..64 KiB), medium (64 KiB..4 MiB), and large (up to 32 MiB) buffers.
            const uint32_t bucket = (r >> 3) & 3U;
            const uint32_t rawSz = (bucket == 0U) ? (1U + (xorshift32(rng) % 65536U))
                                 : (bucket == 1U) ? (65536U + (xorshift32(rng) % (4U << 20)))
                                 : (bucket == 2U) ? (1U + (xorshift32(rng) % (16U << 20)))
                                                  : (1U + (xorshift32(rng) % (32U << 20)));
            uint32_t gotIova = 0U, gotSize = 0U;
            uint64_t gotDsp = 0ULL;
            if (alloc.alloc(rawSz, gotIova, &gotDsp, align, &gotSize)) {
                assert((gotIova & (align - 1U)) == 0U);
                assert((gotSize & (16384U - 1U)) == 0U);
                assert(gotIova >= 0x10000000U && gotIova < 0xf0000000U);
                assert(gotSize <= 0xf0000000U - gotIova);
                assert(gotDsp == ((uint64_t(11U) << 32) | gotIova));
                live.push_back({gotIova, gotSize});
            }
        } else {
            const size_t idx = xorshift32(rng) % live.size();
            const LiveAlloc victim = live[idx];
            assert(alloc.free(victim.iova, victim.size));
            assert(!alloc.free(victim.iova, victim.size)); // double-free must fail
            live[idx] = live.back();
            live.pop_back();
        }
        if ((step & 255U) == 0U) assert(alloc.checkInvariants());
    }
    assert(alloc.checkInvariants());
    for (const auto &e : live) assert(alloc.free(e.iova, e.size));
    live.clear();
    assert(alloc.mappedBytes() == 0ULL && alloc.allocatedCount() == 0U && alloc.freeSegmentCount() == 1U);
    assert(alloc.checkInvariants());
}

void testCdspDmaSmmuAndIpccPolicy() {
    using namespace gaokun::cdsp;

    // 1. IPCC signal IDs match hardware (GLINK_QMP=0, SMP2P=2; NEVER 0/1 swap!)
    static_assert(kIpccClient == 6U);
    static_assert(kIpccSignalGlink == 0U);
    static_assert(kIpccSignalSmp2p == 2U);

    // 2. Masked-SMR 0x0420 exact overlap checks against ALL SC8280XP active SIDs.
    const uint32_t cdsp1 = encodeMaskedSmr(1U); // 0x84203181 -> {0x3181, 0x31a1, 0x3581, 0x35a1}
    assert(cdsp1 == 0x84203181U);

    // Must NOT overlap any existing SC8280XP subsystem SMR or other valid CDSP cb_reg:
    const uint32_t existingSmrs[] = {
        0x80000521U, // SLPI CB104
        0x80000c01U, // ADSP Q6APM CB103
        0x84002a00U, // Iris DMA CB101 (mask 0x0400)
        0x84002a02U, // Iris FW CB102/CB120 (mask 0x0400)
        0x84002a04U, // Iris ARP CB15 (mask 0x0400)
        0x80000820U, // USB-C port 0
        0x80000860U, // USB-C port 1
        0x80000000U, // GPU SID 0
        0x80000001U, // GPU SID 1
        0x8c000003U, // GPU/platform SID 3 (SMR9)
        0x80000005U, // GPU SID 5
        0x84203189U, // Secure compute-cb@9 (forbidden!)
        encodeMaskedSmr(2U),
        encodeMaskedSmr(8U),
        encodeMaskedSmr(11U),
        encodeMaskedSmr(15U),
    };
    for (uint32_t s : existingSmrs) {
        assert(!smrSetsOverlap(cdsp1, s));
        assert(!smrSetsOverlap(s, cdsp1));
    }

    // MUST detect all 4 masked aliases + duplicate + wildcard superset overlaps!
    const uint32_t overlappingSmrs[] = {
        0x80003181U, // exact base SID
        0x800031a1U, // alias bit 5 (0x0020)
        0x80003581U, // alias bit 10 (0x0400)
        0x800035a1U, // alias bits 5+10 (0x0420)
        0x84203181U, // identical masked SMR
        0x87ff3000U, // broad wildcard covering 0x3000..0x37ff
    };
    for (uint32_t s : overlappingSmrs) {
        assert(smrSetsOverlap(cdsp1, s));
        assert(smrSetsOverlap(s, cdsp1));
    }
    // Invalid SMR (bit 31 == 0) never overlaps.
    assert(!smrSetsOverlap(cdsp1, 0x04203181U));

    // 3. Full auditCdspStream() bank partition & live collision-avoidance tests.
    uint32_t smr[kSmmuGroups]{};
    uint32_t s2cr[kSmmuGroups]{};
    uint32_t cbar[kSmmuBanks]{};
    uint32_t sctlr[kSmmuBanks]{};
    uint32_t fsr[kSmmuBanks]{};

    // Populate realistic SC8280XP apps_smmu state:
    //   CB100 Cover, CB101 Iris, CB102 Iris FW, CB103 ADSP, CB104 SLPI, CB120+ FW
    for (uint32_t b = 0U; b < kSmmuBanks; ++b) {
        cbar[b] = kSmmuFaultAttr; // TYPE=2, VMID=0
        sctlr[b] = 0x000000e0U;   // non-zero non-RAZ/WI, M=0 (disabled)
        fsr[b] = 0U;
    }
    smr[0] = 0x80000521U; s2cr[0] = kReservedSlpiBank; // SLPI active on CB104
    smr[1] = 0x80000c01U; s2cr[1] = kReservedAdspBank; // ADSP active on CB103
    smr[2] = 0x84002a00U; s2cr[2] = kReservedIrisBank; // Iris active on CB101
    smr[3] = 0x84002a02U; s2cr[3] = kFirmwareHighFirst;// Iris FW on CB120

    // Normal clean selection -> picks slot 4, primary bank CB105 (never CB104!)
    auto sel = auditCdspStream(kSmmuBanks, kSmmuGroups, smr, s2cr, cbar, sctlr, fsr, 1U);
    assert(sel.status == SmmuAuditStatus::Ok);
    assert(sel.cbReg == 1U && sel.sid == 0x3181U && sel.smrValue == 0x84203181U);
    assert(sel.smrSlot == 4U && sel.bank == 105U && sel.freeBankCount == 8U);

    // Forbidden cb_reg=9/10 rejected immediately
    assert(auditCdspStream(kSmmuBanks, kSmmuGroups, smr, s2cr, cbar, sctlr, fsr, 9U).status ==
           SmmuAuditStatus::ForbiddenCbReg);
    assert(auditCdspStream(kSmmuBanks, kSmmuGroups, smr, s2cr, cbar, sctlr, fsr, 10U).status ==
           SmmuAuditStatus::ForbiddenCbReg);

    // Live collision avoidance: GaokunUsbStore claimed CB105 (S2CR -> 105),
    // CB106 is nested (CBAR TYPE=3 -> 106), CB107 is RAZ/WI (0,0), CB108 has SCTLR.M=1,
    // CB109 has pending FSR fault -> MUST skip all 5 and pick CB110!
    smr[4] = 0x80000820U; s2cr[4] = 105U;
    cbar[10] = (3U << 16) | (106U << 8);
    sctlr[107] = 0U; fsr[107] = 0U;
    sctlr[108] = 0x1027U;
    fsr[109] = 0x00000002U; // TF fault bit
    sel = auditCdspStream(kSmmuBanks, kSmmuGroups, smr, s2cr, cbar, sctlr, fsr, 1U);
    assert(sel.status == SmmuAuditStatus::Ok && sel.bank == 110U && sel.freeBankCount == 3U);

    // Overlapping alias SMR (0x35a1) already present -> fails closed with StreamOverlap!
    smr[5] = 0x800035a1U; s2cr[5] = 111U;
    sel = auditCdspStream(kSmmuBanks, kSmmuGroups, smr, s2cr, cbar, sctlr, fsr, 1U);
    assert(sel.status == SmmuAuditStatus::StreamOverlap && sel.overlapSlot == 5U && sel.overlapSmr == 0x800035a1U);
    smr[5] = 0U; s2cr[5] = 0U;

    // Bus read fault (UINT32_MAX) -> fails closed!
    smr[6] = UINT32_MAX;
    assert(auditCdspStream(kSmmuBanks, kSmmuGroups, smr, s2cr, cbar, sctlr, fsr, 1U).status ==
           SmmuAuditStatus::BusReadFault);
    smr[6] = 0U;

    // Out-of-range numSmrg (> kSmmuGroups=212) or numCb (> kSmmuBanks=127) -> BadArgs!
    assert(auditCdspStream(kSmmuBanks, kSmmuGroups + 1U, smr, s2cr, cbar, sctlr, fsr, 1U).status ==
           SmmuAuditStatus::BadArgs);
    assert(auditCdspStream(kSmmuBanks + 1U, kSmmuGroups, smr, s2cr, cbar, sctlr, fsr, 1U).status ==
           SmmuAuditStatus::BadArgs);

    // allowsSmrWrite() narrow write-gate checks
    assert(allowsSmrWrite(4U, 0U, 1U, 105U, 0x800U + 16U, 0x84203181U));
    assert(allowsSmrWrite(4U, 0U, 1U, 105U, 0x800U + 16U, 0U));
    assert(allowsSmrWrite(4U, 0U, 1U, 105U, 0xc00U + 16U, 105U));
    assert(allowsSmrWrite(4U, 0U, 1U, 105U, 0xc00U + 16U, kSmmuFaultAttr));
    assert(!allowsSmrWrite(4U, 0U, 1U, 104U, 0xc00U + 16U, 104U)); // SLPI CB104 forbidden!
    assert(!allowsSmrWrite(4U, 0U, 9U, 105U, 0x800U + 16U, 0x84203189U)); // cb@9 forbidden!
    assert(!allowsSmrWrite(4U, 0U, 1U, 105U, 0x800U + 16U, 0x80003181U)); // unmasked wrong SMR!
    assert(!allowsSmrWrite(4U, 0U, 1U, 105U, 0xc00U + 16U, 1U << 16));    // S2-bypass forbidden!
}

} // namespace

int main() {
    testAbiAndCbRegWhitelist();
    testIovaAllocatorBoundariesAndFuzz();
    testCdspDmaSmmuAndIpccPolicy();
    puts("PASS cdsp_iova_host (CDSP0 ABI, cb_reg 9/10 guard, 100k IOVA fuzz, IPCC signals 0/2, masked-SMR 0x0420 & CB105..112 partition)");
    return 0;
}
