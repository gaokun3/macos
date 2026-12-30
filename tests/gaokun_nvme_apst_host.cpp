// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan regression suite for GaokunNvmeApst.h + GaokunNvme.h
// Covers real live 0x126f ("PCIe-8 SSD 512GB") Identify Controller fixture,
// exact 256-byte APST table bitfield encoding (ITPS[7:3] | ITPT[31:8]) + 512 B
// zero-padded DMA buffer, APSTA=0 / NPSS bounds / high-latency PSD skip /
// uint32 overflow guards, full identify()->createIoQueues()->submitSmartLog()
// Admin SQ/CQ slot & phase continuity (logQueues=true/false), kill-switch
// disable, non-fatal CQE command error, and fatal transport timeout handling.

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#define GK3_SHARED_APFS 1
#include "GaokunNvme.h"

namespace GaokunNvme {
bool sharedMutable(uint64_t, uint64_t, uint64_t) { return false; }
} // namespace GaokunNvme

namespace {

void putLe16(uint8_t *dst, uint16_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
}

void putLe32(uint8_t *dst, uint32_t v) {
    dst[0] = static_cast<uint8_t>(v & 0xFFu);
    dst[1] = static_cast<uint8_t>((v >> 8) & 0xFFu);
    dst[2] = static_cast<uint8_t>((v >> 16) & 0xFFu);
    dst[3] = static_cast<uint8_t>((v >> 24) & 0xFFu);
}

uint64_t getLe64(const uint8_t *src) {
    uint64_t v = 0ULL;
    for (unsigned i = 0u; i < 8u; ++i) v |= uint64_t(src[i]) << (i * 8u);
    return v;
}

void setPsd(uint8_t *idCtrl, uint8_t idx, uint16_t maxPower, uint8_t flags,
            uint32_t entryLatUs, uint32_t exitLatUs) {
    uint8_t *p = idCtrl + GaokunNvmeApst::kOffPsdBase + size_t(idx) * GaokunNvmeApst::kPsdStride;
    memset(p, 0, GaokunNvmeApst::kPsdStride);
    putLe16(p + 0u, maxPower);
    p[3u] = flags;
    putLe32(p + 4u, entryLatUs);
    putLe32(p + 8u, exitLatUs);
}

// Exact live hardware fixture from Gaokun3 Silicon Motion 0x126f "PCIe-8 SSD 512GB" (FR='YM00D216'):
// NPSS=4, APSTA=0x01:
//   PS0: 9.0000 W (900 * 10mW),  NOPS=0, ENLAT=0,     EXLAT=0
//   PS1: 4.6000 W (460 * 10mW),  NOPS=0, ENLAT=0,     EXLAT=0
//   PS2: 3.8000 W (380 * 10mW),  NOPS=0, ENLAT=0,     EXLAT=0
//   PS3: 0.0450 W (450 * 0.1mW), NOPS=1, ENLAT=2000,  EXLAT=2000
//   PS4: 0.0040 W ( 40 * 0.1mW), NOPS=1, ENLAT=15000, EXLAT=15000
void buildRealGaokun3Identify(uint8_t idCtrl[4096]) {
    memset(idCtrl, 0, 4096u);
    putLe16(idCtrl + 0u, 0x126Fu);
    putLe16(idCtrl + 2u, 0x126Fu);
    memcpy(idCtrl + 4u, "GK3TESTSN00000000001", 20u);
    memcpy(idCtrl + 24u, "PCIe-8 SSD 512GB                        ", 40u);
    memcpy(idCtrl + 64u, "YM00D216", 8u);
    idCtrl[GaokunNvmeApst::kOffNpss] = 4u;
    idCtrl[GaokunNvmeApst::kOffApsta] = 1u;
    putLe32(idCtrl + 516u, 1u); // NN = 1
    setPsd(idCtrl, 0u, 900u, 0x00u, 0u, 0u);
    setPsd(idCtrl, 1u, 460u, 0x00u, 0u, 0u);
    setPsd(idCtrl, 2u, 380u, 0x00u, 0u, 0u);
    setPsd(idCtrl, 3u, 450u, GaokunNvmeApst::kPsFlagMaxPowerScale | GaokunNvmeApst::kPsFlagNonOp,
           2000u, 2000u);
    setPsd(idCtrl, 4u, 40u, GaokunNvmeApst::kPsFlagMaxPowerScale | GaokunNvmeApst::kPsFlagNonOp,
           15000u, 15000u);
}

void testBitfieldEncodingAndDecoding() {
    using namespace GaokunNvmeApst;
    assert(encodeEntry(3u, 25u) == ((3ULL << 3) | (25ULL << 8)));
    assert(encodeEntry(4u, 200u) == ((4ULL << 3) | (200ULL << 8)));
    assert((encodeEntry(3u, 25u) & 0x7ULL) == 0ULL);           // bits [2:0] reserved 0
    assert((encodeEntry(3u, 25u) >> 32) == 0ULL);              // bits [63:32] reserved 0
    assert(encodeEntry(31u, 0xFFFFFFFFu) == ((31ULL << 3) | (uint64_t(kMaxItptMs) << 8)));
    assert(decodeItps(encodeEntry(31u, 0xFFFFFFFFu)) == 31u);
    assert(decodeItptMs(encodeEntry(31u, 0xFFFFFFFFu)) == kMaxItptMs);
    assert(encodeEntry(0u, 25u) == 0ULL);
    assert(encodeEntry(3u, 0u) == 0ULL);
    assert(encodeEntry(32u, 25u) == 0ULL);
    assert(noDeepestPsQuirk(pciId(0x126Fu, 0x1001u)));
    assert(noDeepestPsQuirk(pciId(0x126Fu, 0x2262u)));
    assert(!noDeepestPsQuirk(pciId(0x126Fu, 0x2263u)));
    assert(!noDeepestPsQuirk(pciId(0x144Du, 0xA808u)));
    assert(!noDeepestPsQuirk(0u));
}

void testRealGaokun3IdentifyPlan() {
    using namespace GaokunNvmeApst;
    uint8_t idCtrl[4096];
    buildRealGaokun3Identify(idCtrl);

    // 1. Non-quirked controller (e.g. 126f:2263 or generic PCI ID): two-tier PS3 + PS4.
    const uint32_t nonQuirkIds[3] = {0u, pciId(0x126Fu, 0x2263u), pciId(0x144Du, 0xA808u)};
    for (uint32_t id : nonQuirkIds) {
        const Plan plan = buildPlan(idCtrl, kIdentifyBytes, id);
        assert(plan.apstaSupported);
        assert(plan.eligible);
        assert(!plan.skipDeepest);
        assert(plan.npss == 4u);
        assert(plan.apstaRaw == 1u);
        assert(plan.targetCount == 2u);
        assert(plan.primaryState == 3u && plan.primaryTimeoutMs == 25u);
        assert(plan.primaryTotalLatUs == 4000u && plan.primaryMaxPowerMw == 45u);
        assert(plan.secondaryState == 4u && plan.secondaryTimeoutMs == 200u);
        assert(plan.secondaryTotalLatUs == 30000u && plan.secondaryMaxPowerMw == 4u);

        const uint64_t wantPs3 = encodeEntry(3u, 25u);
        const uint64_t wantPs4 = encodeEntry(4u, 200u);
        assert(plan.entries[0] == wantPs3);
        assert(plan.entries[1] == wantPs3);
        assert(plan.entries[2] == wantPs3);
        assert(plan.entries[3] == wantPs4);
        for (unsigned i = 4u; i < kMaxPowerStates; ++i) assert(plan.entries[i] == 0ULL);

        // Verify 256-byte serialization + zero-padded 512-byte DMA buffer (over-fetch safety).
        uint8_t raw[512];
        memset(raw, 0xA5, sizeof(raw));
        assert(!serializeTable(plan, nullptr, sizeof(raw)));
        assert(!serializeTable(plan, raw, 255u));
        assert(serializeTable(plan, raw, sizeof(raw)));
        assert(getLe64(raw + 0u) == wantPs3);
        assert(getLe64(raw + 8u) == wantPs3);
        assert(getLe64(raw + 16u) == wantPs3);
        assert(getLe64(raw + 24u) == wantPs4);
        for (unsigned off = 32u; off < 512u; ++off) assert(raw[off] == 0u);

        State st{plan, Status::Enabled, 0x00010009u};
        char buf[160] = {};
        const size_t n = formatSummary(st, buf, sizeof(buf));
        assert(n > 0u && n < sizeof(buf));
        assert(strstr(buf, "apst=on") != nullptr);
        assert(strstr(buf, "quirk=no-deepest") == nullptr);
        assert(strstr(buf, "t1=PS3(25ms,4000us,45mW)") != nullptr);
        assert(strstr(buf, "t2=PS4(200ms,30000us,4mW)") != nullptr);
        assert(strstr(buf, "cqe=0x00010009") != nullptr);
    }

    // 2. Quirked Silicon Motion controllers (126f:1001, 126f:2262 — Linux NVME_QUIRK_NO_DEEPEST_PS):
    //    must skip deepest PS4 (s == NPSS) and keep single-tier PS3 (25 ms) ONLY!
    const uint32_t quirkIds[2] = {pciId(0x126Fu, 0x1001u), pciId(0x126Fu, 0x2262u)};
    for (uint32_t id : quirkIds) {
        const Plan plan = buildPlan(idCtrl, kIdentifyBytes, id);
        assert(plan.apstaSupported);
        assert(plan.eligible);
        assert(plan.skipDeepest);
        assert(plan.npss == 4u);
        assert(plan.targetCount == 1u);
        assert(plan.primaryState == 3u && plan.primaryTimeoutMs == 25u);
        assert(plan.primaryTotalLatUs == 4000u && plan.primaryMaxPowerMw == 45u);
        assert(plan.secondaryState == kNoState && plan.secondaryTimeoutMs == 0u);

        const uint64_t wantPs3 = encodeEntry(3u, 25u);
        assert(plan.entries[0] == wantPs3);
        assert(plan.entries[1] == wantPs3);
        assert(plan.entries[2] == wantPs3);
        assert(plan.entries[3] == 0ULL);
        for (unsigned i = 4u; i < kMaxPowerStates; ++i) assert(plan.entries[i] == 0ULL);

        uint8_t raw[512];
        memset(raw, 0xA5, sizeof(raw));
        assert(serializeTable(plan, raw, sizeof(raw)));
        assert(getLe64(raw + 0u) == wantPs3);
        assert(getLe64(raw + 8u) == wantPs3);
        assert(getLe64(raw + 16u) == wantPs3);
        for (unsigned off = 24u; off < 512u; ++off) assert(raw[off] == 0u);

        State st{plan, Status::Enabled, 0x00010009u};
        char buf[160] = {};
        const size_t n = formatSummary(st, buf, sizeof(buf));
        assert(n > 0u && n < sizeof(buf));
        assert(strstr(buf, "apst=on") != nullptr);
        assert(strstr(buf, "quirk=no-deepest") != nullptr);
        assert(strstr(buf, "t1=PS3(25ms,4000us,45mW)") != nullptr);
        assert(strstr(buf, "t2=PS4") == nullptr);
        assert(strstr(buf, "cqe=0x00010009") != nullptr);
    }

    // 3. Quirked controller where ONLY deepest state (s == NPSS) is eligible:
    //    must report eligible == false (NoEligibleState), zero entries.
    for (uint32_t id : quirkIds) {
        uint8_t deepestOnly[4096];
        buildRealGaokun3Identify(deepestOnly);
        // Make PS3 operational (NOPS=0), leaving only PS4 (s == NPSS) as NOPS.
        setPsd(deepestOnly, 3u, 450u, kPsFlagMaxPowerScale, 2000u, 2000u);
        const Plan qPlan = buildPlan(deepestOnly, kIdentifyBytes, id);
        assert(qPlan.apstaSupported && qPlan.skipDeepest && !qPlan.eligible && qPlan.targetCount == 0u);
        for (unsigned i = 0u; i < kMaxPowerStates; ++i) assert(qPlan.entries[i] == 0ULL);

        // Contrast: same Identify table on a non-quirked controller still selects PS4!
        const Plan okPlan = buildPlan(deepestOnly, kIdentifyBytes, pciId(0x126Fu, 0x2263u));
        assert(okPlan.apstaSupported && !okPlan.skipDeepest && okPlan.eligible && okPlan.targetCount == 1u);
        assert(okPlan.primaryState == kNoState && okPlan.secondaryState == 4u);
        assert(okPlan.entries[0] == encodeEntry(4u, 200u));
        assert(okPlan.entries[3] == encodeEntry(4u, 200u));
        assert(okPlan.entries[4] == 0ULL);
    }
}

void testEdgeCasePoliciesAndRejections() {
    using namespace GaokunNvmeApst;
    uint8_t idCtrl[4096];

    // 1. Null / truncated buffer
    assert(!buildPlan(nullptr, 4096u).eligible);
    buildRealGaokun3Identify(idCtrl);
    assert(!buildPlan(idCtrl, 4095u).eligible);

    // 2. APSTA bit 0 == 0 (even if upper reserved bits are set)
    idCtrl[kOffApsta] = 0xFEu;
    {
        const Plan p = buildPlan(idCtrl);
        assert(!p.apstaSupported && !p.eligible && p.targetCount == 0u);
    }

    // 3. NPSS == 0 or NPSS > 31
    buildRealGaokun3Identify(idCtrl);
    idCtrl[kOffNpss] = 0u;
    assert(!buildPlan(idCtrl).eligible);
    idCtrl[kOffNpss] = 32u;
    assert(!buildPlan(idCtrl).eligible);
    idCtrl[kOffNpss] = 255u;
    assert(!buildPlan(idCtrl).eligible);

    // 4. All states operational (NOPS=0) -> no eligible state
    buildRealGaokun3Identify(idCtrl);
    setPsd(idCtrl, 3u, 450u, kPsFlagMaxPowerScale, 2000u, 2000u);
    setPsd(idCtrl, 4u, 40u, kPsFlagMaxPowerScale, 15000u, 15000u);
    {
        const Plan p = buildPlan(idCtrl);
        assert(p.apstaSupported && !p.eligible && p.targetCount == 0u);
    }

    // 5. High-latency PS4 (exit=30ms > 25ms cap) skipped; PS3 still selected!
    buildRealGaokun3Identify(idCtrl);
    setPsd(idCtrl, 4u, 40u, kPsFlagMaxPowerScale | kPsFlagNonOp, 10000u, 30000u);
    {
        const Plan p = buildPlan(idCtrl);
        assert(p.eligible && p.targetCount == 1u);
        assert(p.primaryState == 3u && p.secondaryState == kNoState);
        assert(p.entries[0] == encodeEntry(3u, 25u));
        assert(p.entries[3] == 0ULL && p.entries[4] == 0ULL);
    }

    // 6. uint32 entry+exit overflow (0xFFFFFFFF + 1000 -> must NOT wrap to 999 us!)
    buildRealGaokun3Identify(idCtrl);
    setPsd(idCtrl, 3u, 450u, kPsFlagMaxPowerScale | kPsFlagNonOp, 0xFFFFFFFFu, 1000u);
    setPsd(idCtrl, 4u, 40u, kPsFlagMaxPowerScale | kPsFlagNonOp, 0xFFFFFFFFu, 0xFFFFFFFFu);
    {
        const Plan p = buildPlan(idCtrl);
        assert(p.apstaSupported && !p.eligible && p.targetCount == 0u);
    }

    // 7. Single deep NOPS state only (secondary tier only: PS3 total=24ms)
    memset(idCtrl, 0, sizeof(idCtrl));
    idCtrl[kOffNpss] = 3u;
    idCtrl[kOffApsta] = 1u;
    setPsd(idCtrl, 0u, 800u, 0u, 0u, 0u);
    setPsd(idCtrl, 1u, 400u, 0u, 0u, 0u);
    setPsd(idCtrl, 2u, 200u, 0u, 0u, 0u);
    setPsd(idCtrl, 3u, 50u, kPsFlagMaxPowerScale | kPsFlagNonOp, 12000u, 12000u);
    {
        const Plan p = buildPlan(idCtrl);
        assert(p.eligible && p.targetCount == 1u);
        assert(p.primaryState == kNoState && p.secondaryState == 3u);
        assert(p.entries[0] == encodeEntry(3u, 200u));
        assert(p.entries[1] == encodeEntry(3u, 200u));
        assert(p.entries[2] == encodeEntry(3u, 200u));
        assert(p.entries[3] == 0ULL);
    }

    // 8. Two shallow NOPS states both <= 15ms -> pick the deeper (lower-power) one only
    buildRealGaokun3Identify(idCtrl);
    setPsd(idCtrl, 3u, 450u, kPsFlagMaxPowerScale | kPsFlagNonOp, 1000u, 1000u);
    setPsd(idCtrl, 4u, 40u, kPsFlagMaxPowerScale | kPsFlagNonOp, 4000u, 4000u);
    {
        const Plan p = buildPlan(idCtrl);
        assert(p.eligible && p.targetCount == 1u);
        assert(p.primaryState == 4u && p.secondaryState == kNoState);
        assert(p.entries[0] == encodeEntry(4u, 25u));
        assert(p.entries[3] == encodeEntry(4u, 25u));
        assert(p.entries[4] == 0ULL);
    }
}

struct MockNvmeBus {
    uint32_t cc = 0x00460001u;
    uint32_t csts = 0x00000001u;
    uint32_t aqa = 0x00010001u;
    uint64_t asq = 0x90000000ULL;
    uint64_t acq = 0x90001000ULL;
    uint8_t idCtrl[4096] = {};
    uint32_t pages[16 * 1024] = {};

    unsigned adminSeqSeen = 0u;
    unsigned deleted = 0u, failDeleteAt = 0u;
    unsigned apstSubmissions = 0u;
    uint32_t apstCdw10 = 0u;
    uint32_t apstCdw11 = 0u;
    uint64_t apstPrp1 = 0ULL;
    uint8_t apstCapturedTable[512] = {};
    uint16_t apstStatusField = 0u; // non-zero simulates NVMe CQE error (bits [27:17])
    bool apstTimeout = false;
    bool grantTwoQueues = true;
    unsigned cqDoorbells = 0u;
    unsigned smartSubmissions = 0u;

    uint32_t read(unsigned off) const {
        switch (off) {
        case 0x14: return cc;
        case 0x1c: return csts;
        case 0x24: return aqa;
        case 0x28: return uint32_t(asq);
        case 0x2c: return uint32_t(asq >> 32);
        case 0x30: return uint32_t(acq);
        case 0x34: return uint32_t(acq >> 32);
        default: return 0u;
        }
    }

    void write(unsigned off, uint32_t val) {
        switch (off) {
        case 0x14:
            cc = val;
            if (val & (1u << 14)) csts = (csts & ~12u) | 8u;
            else if (val & 1u) csts = 1u;
            else {
                csts = 0u;
                adminSeqSeen = 0u;
            }
            break;
        case 0x24: aqa = val; break;
        case 0x28: asq = (asq & 0xffffffff00000000ULL) | val; break;
        case 0x2c: asq = (asq & 0x00000000ffffffffULL) | (uint64_t(val) << 32); break;
        case 0x30: acq = (acq & 0xffffffff00000000ULL) | val; break;
        case 0x34: acq = (acq & 0x00000000ffffffffULL) | (uint64_t(val) << 32); break;
        case 0x1004:
            ++cqDoorbells;
            break;
        case 0x1000: {
            const unsigned idx = adminSeqSeen++;
            const unsigned slot = idx & 15u;
            assert(val == ((idx + 1u) & 15u));
            const uint32_t *sq = pages + slot * 16u;
            uint32_t *cq = pages + 1024u + slot * 4u;
            const uint32_t op = sq[0] & 0xFFu;
            const uint32_t cid = sq[0] >> 16;
            const uint32_t phase = 1u ^ ((idx >> 4) & 1u);
            uint32_t dw0 = 0u;
            uint16_t statusField = 0u;

            if (op == 0u || op == 4u) { // Delete I/O SQ or CQ
                assert(deleted < 4);
                assert(op == (deleted < 2 ? 0u : 4u));
                assert(sq[10] == 2u - (deleted & 1u));
                assert(!sq[1] && !sq[6] && !sq[7] && !sq[11]);
                if (++deleted == failDeleteAt) return;
            } else if (op == 6u) { // Identify
                auto *data = reinterpret_cast<uint8_t *>(pages + 2048u);
                if (sq[10] == 1u) {
                    memcpy(data, idCtrl, 4096u);
                } else if (sq[10] == 2u) {
                    memset(data, 0, 4096u);
                    putLe32(data, 1u); // NSID 1
                } else {
                    memset(data, 0, 4096u);
                    putLe32(data, 1048576u);
                    data[130] = 9u; // 512 B sector
                }
            } else if (op == 9u && (sq[10] & 0xFFu) == 7u) { // Set Features Number of Queues
                dw0 = grantTwoQueues ? 0x00010001u : 0u;
            } else if (op == 9u && (sq[10] & 0xFFu) == GaokunNvmeApst::kFidAutoPst) {
                ++apstSubmissions;
                apstCdw10 = sq[10];
                apstCdw11 = sq[11];
                apstPrp1 = uint64_t(sq[6]) | (uint64_t(sq[7]) << 32);
                memcpy(apstCapturedTable, pages + 2048u, 512u);
                if (apstTimeout) return; // withhold CQE to simulate Admin timeout
                statusField = apstStatusField;
            } else if (op == GaokunNvmeSmart::kAdminOpGetLogPage) {
                ++smartSubmissions;
                auto *smartDst = reinterpret_cast<uint8_t *>(pages + 1024u) +
                                 GaokunNvmeSmart::kSmartDmaOffset;
                memset(smartDst, 0, GaokunNvmeSmart::kSmartBytes);
                putLe16(smartDst + 1u, 308u); // 35 C
            }

            cq[0] = dw0;
            cq[1] = 0u;
            cq[2] = 0u; // SQID = 0
            cq[3] = (uint32_t(statusField) << 17) | (phase << 16) | cid;
            break;
        }
        default: break;
        }
    }

    void sync(void *, unsigned) {}
    void pause() {}
    void spin() {}
};

struct ServeCtx {
    MockNvmeBus *bus;
    bool ranSmart;
    uint32_t observedAdminSeq;
};

static ServeCtx *gServeCtx = nullptr;

const char *mockServeVerifySmartWrap(GaokunNvme::Report &r, uint32_t *pages) {
    assert(gServeCtx != nullptr);
    gServeCtx->observedAdminSeq = r.adminSeq;
    GaokunNvme::Queue<MockNvmeBus> q{*gServeCtx->bus, r, pages};
    // Exercise 20 consecutive Admin SMART submissions right after APST to prove
    // exact 16-slot ring wrap & phase flip continuity with zero slot/CID drift!
    for (unsigned k = 0u; k < 20u; ++k) {
        GaokunNvmeSmart::SmartPending pending{};
        assert(q.submitSmartLog(pending, 1000u + k * 100u) == GaokunNvmeSmart::ReadStatus::Pending);
        uint8_t raw[512] = {};
        uint32_t cqe = 0u;
        assert(q.reapSmartLog(pending, 1050u + k * 100u, raw, &cqe) == GaokunNvmeSmart::ReadStatus::Ok);
        assert(r.adminSeq == gServeCtx->observedAdminSeq + k + 1u);
    }
    gServeCtx->ranSmart = true;
    return "served-ok";
}

void initReportForIdentify(GaokunNvme::Report &r, bool logQueues, uint32_t ctrlPciId) {
    r = {};
    r.id = ctrlPciId;
    r.cc = 0x00460001u;
    r.csts = 0x00000001u;
    r.capLo = 0x000f00ffu;
    r.capHi = 0x00000020u;
    r.enableIo = true;
    r.fast = true;
    r.logRequested = logQueues;
    for (unsigned i = 0u; i < 16u; ++i) r.dma[i] = 0xa0000000ULL + uint64_t(i) * 4096ULL;
}

void testEndToEndIdentifyAndCreateIoQueues() {
    using namespace GaokunNvmeApst;

    // 1a. Non-quirked controller (126f:2263) with logQueues=true (slot 8) and logQueues=false (slot 6):
    //     programs two-tier PS3 (25ms) + PS4 (200ms) and preserves Admin SQ/CQ wrap for 20 SMART polls.
    const bool logModes[2] = {true, false};
    for (unsigned mi = 0u; mi < 2u; ++mi) {
        const bool wantLog = logModes[mi];
        MockNvmeBus bus;
        buildRealGaokun3Identify(bus.idCtrl);
        bus.grantTwoQueues = wantLog;
        GaokunNvme::Report r{};
        initReportForIdentify(r, wantLog, pciId(0x126Fu, 0x2263u));
        ServeCtx ctx{&bus, false, 0u};
        gServeCtx = &ctx;
        r.serve = mockServeVerifySmartWrap;

        GaokunNvmeSmart::IdentifyPages idPages{};
        const char *res = GaokunNvme::identify(bus, r, bus.pages, nullptr, &idPages);
        assert(strcmp(res, "served-ok") == 0);
        assert(ctx.ranSmart && bus.smartSubmissions == 20u);
        assert(idPages.ready == 1u);
        assert(bus.apstSubmissions == 1u);
        assert(bus.apstCdw10 == kFidAutoPst);
        assert(bus.apstCdw11 == kApsteEnable);
        assert(bus.apstPrp1 == r.dma[2]);
        assert(r.apst.status == Status::Enabled);
        assert(!r.apst.plan.skipDeepest);
        assert(ctx.observedAdminSeq == (wantLog ? 9u : 7u));
        assert(getLe64(bus.apstCapturedTable + 0u) == encodeEntry(3u, 25u));
        assert(getLe64(bus.apstCapturedTable + 8u) == encodeEntry(3u, 25u));
        assert(getLe64(bus.apstCapturedTable + 16u) == encodeEntry(3u, 25u));
        assert(getLe64(bus.apstCapturedTable + 24u) == encodeEntry(4u, 200u));
        for (unsigned off = 32u; off < 512u; ++off) assert(bus.apstCapturedTable[off] == 0u);
    }

    // 1b. Quirked Silicon Motion controllers (126f:1001, 126f:2262 — NVME_QUIRK_NO_DEEPEST_PS):
    //     programs single-tier PS3 (25ms) ONLY, skips deepest PS4 (entries[3..31] == 0),
    //     and preserves Admin SQ/CQ wrap for 20 post-APST SMART polls.
    const uint32_t quirkIds[2] = {pciId(0x126Fu, 0x1001u), pciId(0x126Fu, 0x2262u)};
    for (uint32_t qid : quirkIds) {
        for (unsigned mi = 0u; mi < 2u; ++mi) {
            const bool wantLog = logModes[mi];
            MockNvmeBus bus;
            buildRealGaokun3Identify(bus.idCtrl);
            bus.grantTwoQueues = wantLog;
            GaokunNvme::Report r{};
            initReportForIdentify(r, wantLog, qid);
            ServeCtx ctx{&bus, false, 0u};
            gServeCtx = &ctx;
            r.serve = mockServeVerifySmartWrap;

            const char *res = GaokunNvme::identify(bus, r, bus.pages, nullptr);
            assert(strcmp(res, "served-ok") == 0);
            assert(ctx.ranSmart && bus.smartSubmissions == 20u);
            assert(bus.apstSubmissions == 1u);
            assert(r.apst.status == Status::Enabled);
            assert(r.apst.plan.skipDeepest);
            assert(r.apst.plan.primaryState == 3u && r.apst.plan.secondaryState == kNoState);
            assert(ctx.observedAdminSeq == (wantLog ? 9u : 7u));
            assert(getLe64(bus.apstCapturedTable + 0u) == encodeEntry(3u, 25u));
            assert(getLe64(bus.apstCapturedTable + 8u) == encodeEntry(3u, 25u));
            assert(getLe64(bus.apstCapturedTable + 16u) == encodeEntry(3u, 25u));
            for (unsigned off = 24u; off < 512u; ++off) assert(bus.apstCapturedTable[off] == 0u);
        }
    }

    // 1c. Quirked controller where ONLY deepest state (s == NPSS) is eligible:
    //     sets Status::NoEligibleState and does NOT submit FID 0x0C Set Features!
    for (uint32_t qid : quirkIds) {
        MockNvmeBus bus;
        buildRealGaokun3Identify(bus.idCtrl);
        setPsd(bus.idCtrl, 3u, 450u, kPsFlagMaxPowerScale, 2000u, 2000u); // PS3 operational
        GaokunNvme::Report r{};
        initReportForIdentify(r, true, qid);
        ServeCtx ctx{&bus, false, 0u};
        gServeCtx = &ctx;
        r.serve = mockServeVerifySmartWrap;

        const char *res = GaokunNvme::identify(bus, r, bus.pages, nullptr);
        assert(strcmp(res, "served-ok") == 0);
        assert(ctx.ranSmart && bus.smartSubmissions == 20u);
        assert(bus.apstSubmissions == 0u);
        assert(r.apst.plan.skipDeepest && !r.apst.plan.eligible);
        assert(r.apst.status == Status::NoEligibleState);
        assert(ctx.observedAdminSeq == 8u);
    }

    // 2. Kill-switch (r.apstDisable = true, equivalent to gk-nvme-apst=0): zero FID 0x0C submitted
    //    on both quirked (126f:1001) and non-quirked (126f:2263) controllers!
    const uint32_t disableIds[2] = {pciId(0x126Fu, 0x1001u), pciId(0x126Fu, 0x2263u)};
    for (uint32_t did : disableIds) {
        MockNvmeBus bus;
        buildRealGaokun3Identify(bus.idCtrl);
        GaokunNvme::Report r{};
        initReportForIdentify(r, true, did);
        r.apstDisable = true;
        ServeCtx ctx{&bus, false, 0u};
        gServeCtx = &ctx;
        r.serve = mockServeVerifySmartWrap;

        const char *res = GaokunNvme::identify(bus, r, bus.pages, nullptr);
        assert(strcmp(res, "served-ok") == 0);
        assert(bus.apstSubmissions == 0u);
        assert(r.apst.status == Status::DisabledByBootArg);
        assert(ctx.observedAdminSeq == 8u);
    }

    // 3. APSTA=0 controller: graceful no-op, zero FID 0x0C submitted!
    {
        MockNvmeBus bus;
        buildRealGaokun3Identify(bus.idCtrl);
        bus.idCtrl[kOffApsta] = 0u;
        GaokunNvme::Report r{};
        initReportForIdentify(r, true, pciId(0x126Fu, 0x1001u));
        ServeCtx ctx{&bus, false, 0u};
        gServeCtx = &ctx;
        r.serve = mockServeVerifySmartWrap;

        const char *res = GaokunNvme::identify(bus, r, bus.pages, nullptr);
        assert(strcmp(res, "served-ok") == 0);
        assert(bus.apstSubmissions == 0u);
        assert(r.apst.status == Status::Unsupported);
        assert(ctx.observedAdminSeq == 8u);
    }

    // 4. Clean controller CQE error (e.g., Invalid Field in Command = 0x002) on FID 0x0C:
    //    strictly NON-FATAL, adminSeq advances cleanly so root APFS + SMART keep working!
    {
        MockNvmeBus bus;
        buildRealGaokun3Identify(bus.idCtrl);
        bus.apstStatusField = 0x002u; // Generic Command Status: Invalid Field in Command
        GaokunNvme::Report r{};
        initReportForIdentify(r, true, pciId(0x126Fu, 0x1001u));
        ServeCtx ctx{&bus, false, 0u};
        gServeCtx = &ctx;
        r.serve = mockServeVerifySmartWrap;

        const char *res = GaokunNvme::identify(bus, r, bus.pages, nullptr);
        assert(strcmp(res, "served-ok") == 0);
        assert(bus.apstSubmissions == 1u);
        assert(r.apst.status == Status::CommandError);
        assert(((r.apst.cqeStatus >> 17) & 0x7FFu) == 0x002u);
        assert(ctx.observedAdminSeq == 9u && ctx.ranSmart);
    }

    // 5. Admin queue timeout on FID 0x0C -> fails closed with "queue-timeout" (desync guard).
    {
        MockNvmeBus bus;
        buildRealGaokun3Identify(bus.idCtrl);
        bus.apstTimeout = true;
        GaokunNvme::Report r{};
        initReportForIdentify(r, true, pciId(0x126Fu, 0x1001u));
        ServeCtx ctx{&bus, false, 0u};
        gServeCtx = &ctx;
        r.serve = mockServeVerifySmartWrap;

        const char *res = GaokunNvme::identify(bus, r, bus.pages, nullptr);
        assert(strcmp(res, "queue-timeout") == 0);
        assert(bus.apstSubmissions == 1u);
        assert(r.apst.status == Status::TransportError);
        assert(!ctx.ranSmart);
    }

    gServeCtx = nullptr;
}

// Mock only. Exercise the real polled admin ring across two initializations
// on the same DMA pages. No live block device is published or taken offline.
const char *mockRetireQueues(GaokunNvme::Report &r, uint32_t *pages) {
    auto &bus = *gServeCtx->bus;
    assert(!strcmp(mockServeVerifySmartWrap(r, pages), "served-ok"));
    assert(bus.cc == 0x00460001u && r.logQueues && r.adminSeq == 29);
    assert(bus.adminSeqSeen == r.adminSeq && bus.cqDoorbells == r.adminSeq);

    // Linux retires all SQs before any CQ, descending by qid.
    // At index 29 the fourth command crosses a phase boundary.
    GaokunNvme::Queue<MockNvmeBus> q{bus, r, pages};
    for (unsigned i = 0; i < 4; ++i) {
        const unsigned opcode = i < 2 ? 0u : 4u;
        const unsigned qid = 2u - (i & 1u);
        if (const char *error = q.submit(false, r.adminSeq, opcode, 0, qid, 0)) {
            assert(bus.adminSeqSeen == r.adminSeq + 1);
            assert(bus.cqDoorbells == r.adminSeq);
            return error;
        }
        ++r.adminSeq;
    }
    assert(bus.cqDoorbells == bus.adminSeqSeen);
    return "retired";
}

void testAdminRestart() {
    for (unsigned pass = 0; pass < 5; ++pass) {
        MockNvmeBus bus;
        buildRealGaokun3Identify(bus.idCtrl);
        GaokunNvme::Report r{};
        initReportForIdentify(r, true, GaokunNvmeApst::pciId(0x126Fu, 0x1001u));
        ServeCtx ctx{&bus, false, 0u};
        gServeCtx = &ctx;
        r.serve = mockRetireQueues;
        bus.failDeleteAt = pass;
        auto run = [&]() { return GaokunNvme::identify(bus, r, bus.pages, nullptr); };
        const char *result = run();
        assert(ctx.ranSmart && bus.cc == 0 && bus.csts == 0);
        if (pass) {
            assert(!strcmp(result, "queue-timeout") && bus.deleted == pass);
            continue;
        }
        assert(!strcmp(result, "retired") && bus.deleted == 4 && r.adminSeq == 33);

        // Returning from serve closes the controller. Start with that state,
        // stale CQEs and old counters. Only the mock can re-enter identify().
        r.cc = bus.cc;
        r.csts = bus.csts;
        r.ioSeq = 31;
        r.serve = mockServeVerifySmartWrap;
        ctx.ranSmart = false;
        assert(!strcmp(run(), "served-ok"));
        assert(ctx.ranSmart && ctx.observedAdminSeq == 9 && r.ioSeq == 0);
        assert(bus.apstSubmissions == 2 && bus.smartSubmissions == 40);
        assert(r.adminSeq == 29 && bus.cqDoorbells == 62);
    }
    gServeCtx = nullptr;
}

} // namespace

int main() {
    testBitfieldEncodingAndDecoding();
    testRealGaokun3IdentifyPlan();
    testEdgeCasePoliciesAndRejections();
    testEndToEndIdentifyAndCreateIoQueues();
    testAdminRestart();
    std::puts("PASS gaokun_nvme_apst_host");
    return 0;
}
