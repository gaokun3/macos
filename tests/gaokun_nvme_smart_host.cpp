// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan regression suite for GaokunNvmeSmart.h + GaokunNvme.h
// split-phase non-blocking Queue::submitSmartLog() / reapSmartLog():
// adminSeq continuity (logQueues=true/false), 16-slot ring wrap & phase flip,
// pre/post DMA cache sync ordering on disjoint page 1 + 0x800 (zero page 2 touch),
// zero spins / zero sleeps, delayed 250 ms CQE with concurrent SQ1 reads,
// delayed reap after SQ1 burst, 300 ms monotonic timeout + late-DMA quarantine,
// CQE error backoff, BadCqe fault latch, Kelvin bounds, and seqlock staleness.

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>

#define GK3_SHARED_APFS 1
#include "GaokunNvme.h"

namespace GaokunNvme {
bool sharedMutable(uint64_t, uint64_t, uint64_t) { return false; }
} // namespace GaokunNvme

namespace {

struct SmartMockBus {
    uint32_t pages[16 * 1024]{};
    uint8_t  smartPayload[512]{};

    enum class Mode { Ok, DelayedOk, CmdError, Timeout, BadCid, BadSqid } mode = Mode::Ok;

    uint32_t ccWrites = 0u;
    uint32_t adminSqDoorbells = 0u;
    uint32_t adminCqDoorbells = 0u;
    uint32_t ioReads = 0u;
    uint32_t spinCalls = 0u;
    uint32_t pauseCalls = 0u;

    // Cache-sync ordering proof: track syncs on disjoint SMART slot (page 1 + 0x800,
    // VA pages + 1536) before & after doorbell, and prove page 2 (APFS bounce buffer)
    // is NEVER synced or touched by submitSmartLog() / reapSmartLog().
    uint32_t preSyncCount = 0u;
    uint32_t postSyncCount = 0u;
    uint32_t page2SyncCount = 0u;
    bool     sawDoorbell = false;
    bool     syncedDataBeforeDoorbell = false;
    bool     injectedDmaPendingSync = false;

    uint32_t lastAdminOpc = 0u;
    uint32_t lastAdminNsid = 0u;
    uint64_t lastAdminPrp1 = 0ULL;
    uint64_t lastAdminPrp2 = 0ULL;
    uint32_t lastAdminCdw10 = 0u;
    uint32_t lastAdminCdw11 = 0u;
    uint32_t lastAdminCdw12 = 0u;
    uint32_t lastAdminCdw13 = 0u;

    // Deferred CQE metadata for Mode::DelayedOk
    bool     delayedPending = false;
    unsigned delayedSlot = 0u;
    uint32_t delayedPhase = 0u;
    uint16_t delayedCid = 0u;

    uint32_t adminSeqSeen = 0u;
    uint32_t ioSeqSeen = 0u;

    void resetStats() {
        ccWrites = 0u;
        adminSqDoorbells = 0u;
        adminCqDoorbells = 0u;
        spinCalls = 0u;
        pauseCalls = 0u;
        preSyncCount = 0u;
        postSyncCount = 0u;
        page2SyncCount = 0u;
        sawDoorbell = false;
        syncedDataBeforeDoorbell = false;
        injectedDmaPendingSync = false;
        delayedPending = false;
    }

    void completeDelayedAdmin() {
        assert(delayedPending);
        uint32_t *cq = pages + 1024U + delayedSlot * 4U;
        memset(pages + 1536U, 0xAA, 512U);
        injectedDmaPendingSync = true;
        cq[0] = 0U;
        cq[1] = 0U;
        cq[2] = 0U;
        cq[3] = (delayedPhase << 16) | delayedCid;
        delayedPending = false;
    }

    void sync(uint32_t *p, unsigned bytes) {
        if (p >= pages + 2048U && p < pages + 3072U) {
            ++page2SyncCount;
        }
        if (p == pages + 1536U && bytes >= 512U) {
            if (!sawDoorbell) {
                ++preSyncCount;
                syncedDataBeforeDoorbell = true;
            } else {
                ++postSyncCount;
                if (injectedDmaPendingSync) {
                    // Simulate non-coherent DMA becoming visible to CPU ONLY after post-CQE sync!
                    memcpy(pages + 1536U, smartPayload, 512U);
                    injectedDmaPendingSync = false;
                }
            }
        }
    }

    void spin() { ++spinCalls; }
    void pause() { ++pauseCalls; }

    uint32_t read(unsigned) const { return 0u; }

    void write(unsigned off, uint32_t value) {
        if (off == 0x14u || off == 0x1cu) {
            ++ccWrites;
            return;
        }
        if (off == 0x1004u) {
            ++adminCqDoorbells;
            return;
        }
        if (off == 0x100cu) return;
        if (off == 0x1000u) {
            ++adminSqDoorbells;
            const unsigned idx = adminSeqSeen++;
            const unsigned slot = idx & 15U;
            assert(value == ((idx + 1U) & 15U));
            const uint32_t *sq = pages + slot * 16U;
            uint32_t *cq = pages + 1024U + slot * 4U;
            const uint32_t phase = 1U ^ ((idx >> 4) & 1U);
            const uint16_t cid = static_cast<uint16_t>(sq[0] >> 16);
            const uint32_t opc = sq[0] & 0xFFU;

            // Create I/O queues (Set Features 9, Create CQ 5, Create SQ 1) during setup.
            if (opc == 9U || opc == 5U || opc == 1U) {
                cq[0] = (opc == 9U) ? 0x00010001U : 0U; // grant 2 SQ / 2 CQ
                cq[1] = 0U;
                cq[2] = 0U; // sqid == 0
                cq[3] = (phase << 16) | cid;
                return;
            }

            // Admin Get Log Page (SMART)
            sawDoorbell = true;
            lastAdminOpc = opc;
            lastAdminNsid = sq[1];
            lastAdminPrp1 = sq[6] | (uint64_t(sq[7]) << 32);
            lastAdminPrp2 = sq[8] | (uint64_t(sq[9]) << 32);
            lastAdminCdw10 = sq[10];
            lastAdminCdw11 = sq[11];
            lastAdminCdw12 = sq[12];
            lastAdminCdw13 = sq[13];

            if (mode == Mode::Timeout) {
                // Leave CQE phase inverted so poll times out.
                cq[3] = ((phase ^ 1U) << 16) | cid;
                return;
            }
            if (mode == Mode::DelayedOk) {
                cq[3] = ((phase ^ 1U) << 16) | cid;
                delayedPending = true;
                delayedSlot = slot;
                delayedPhase = phase;
                delayedCid = cid;
                return;
            }
            if (mode == Mode::BadCid) {
                cq[2] = 0U;
                cq[3] = (phase << 16) | static_cast<uint16_t>(cid ^ 0x1234U);
                return;
            }
            if (mode == Mode::BadSqid) {
                cq[2] = (1U << 16); // non-zero SQID!
                cq[3] = (phase << 16) | cid;
                return;
            }
            if (mode == Mode::CmdError) {
                cq[2] = 0U;
                cq[3] = (0x0002U << 17) | (phase << 16) | cid; // Invalid Field in Command
                return;
            }

            // Immediate success: write poison to CPU cache of SMART slot until post-CQE sync.
            memset(pages + 1536U, 0xAA, 512U);
            injectedDmaPendingSync = true;
            cq[0] = 0U;
            cq[1] = 0U;
            cq[2] = 0U;
            cq[3] = (phase << 16) | cid;
            return;
        }
        if (off == 0x1008u) {
            // IO SQ1 doorbell: prove normal block reads still work cleanly!
            const unsigned idx = ioSeqSeen++;
            const unsigned slot = idx & 15U;
            assert(value == ((idx + 1U) & 15U));
            const uint32_t *sq = pages + 3072U + slot * 16U;
            uint32_t *cq = pages + 4096U + slot * 4U;
            const uint32_t phase = 1U ^ ((idx >> 4) & 1U);
            const uint16_t cid = static_cast<uint16_t>(sq[0] >> 16);
            memset(pages + 2048U, 0x5A, 512U);
            cq[0] = 0U;
            cq[1] = 0U;
            cq[2] = (1U << 16); // IO SQ1
            cq[3] = (phase << 16) | cid;
            ++ioReads;
        }
    }
};

void buildSmartLog(uint8_t raw[512], uint16_t compK, uint16_t s1K, uint16_t s2K,
                   uint8_t cw, uint8_t spare, uint8_t thresh, uint8_t used,
                   uint64_t readU, uint64_t writeU, uint64_t cycles, uint64_t poh,
                   uint64_t unsafeSh, uint64_t mediaErr) {
    memset(raw, 0, 512);
    raw[0] = cw;
    raw[1] = uint8_t(compK & 0xFFu);
    raw[2] = uint8_t((compK >> 8) & 0xFFu);
    raw[3] = spare;
    raw[4] = thresh;
    raw[5] = used;
    memcpy(raw + 32, &readU, 8);
    memcpy(raw + 48, &writeU, 8);
    memcpy(raw + 112, &cycles, 8);
    memcpy(raw + 128, &poh, 8);
    memcpy(raw + 144, &unsafeSh, 8);
    memcpy(raw + 160, &mediaErr, 8);
    raw[200] = uint8_t(s1K & 0xFFu);
    raw[201] = uint8_t((s1K >> 8) & 0xFFu);
    raw[202] = uint8_t(s2K & 0xFFu);
    raw[203] = uint8_t((s2K >> 8) & 0xFFu);
}

void initReport(GaokunNvme::Report &r, bool withLogQueues) {
    r = {};
    r.sector = 512U;
    r.blocks = 1048576ULL;
    r.nsid = 1U;
    r.fast = true;
    r.enableIo = true;
    r.logRequested = withLogQueues;
    for (unsigned i = 0; i < 16U; ++i) r.dma[i] = 0x90000000ULL + uint64_t(i) * 4096ULL;
}

void testAdminSeqAndWrapAndSync() {
    using namespace GaokunNvmeSmart;

    // 1. logQueues == true -> adminSeq starts at 8; logQueues == false -> adminSeq starts at 6.
    for (bool withLog : {true, false}) {
        SmartMockBus bus{};
        bus.adminSeqSeen = 3U; // slots 0..2 consumed by identify()
        GaokunNvme::Report r{};
        initReport(r, withLog);
        assert(GaokunNvme::createIoQueues(bus, r, bus.pages) == nullptr);
        assert(r.logQueues == withLog);
        const uint32_t expectedStart = withLog ? 8U : 6U;
        assert(r.adminSeq == expectedStart);

        GaokunNvme::Queue<SmartMockBus> q{bus, r, bus.pages};
        // Issue 20 consecutive split-phase SMART reads crossing the 16-slot ring wrap twice.
        for (unsigned k = 0; k < 20U; ++k) {
            bus.resetStats();
            // Fill APFS bounce page 2 with canary to prove SMART NEVER touches page 2.
            uint8_t page2Canary[4096];
            memset(page2Canary, 0xC3, sizeof(page2Canary));
            memcpy(bus.pages + 2048U, page2Canary, sizeof(page2Canary));

            const uint16_t tempK = static_cast<uint16_t>(305U + (k % 20U));
            buildSmartLog(bus.smartPayload, tempK, 312U, 0U, 0x01u, 98u, 10u, 3u,
                          123456ULL + k, 654321ULL + k, 42ULL, 100ULL + k, 1ULL, 0ULL);

            SmartPending pending{};
            const uint64_t tSub = 1000000ULL + k * kSmartPollIntervalUs;
            assert(q.submitSmartLog(pending, tSub) == ReadStatus::Pending);
            assert(pending.active && bus.spinCalls == 0u && bus.pauseCalls == 0u);
            assert(bus.adminSqDoorbells == 1u && bus.adminCqDoorbells == 0u);
            // Duplicate submit while already active is a safe no-op returning Pending.
            assert(q.submitSmartLog(pending, tSub + 10ULL) == ReadStatus::Pending);
            assert(bus.adminSqDoorbells == 1u);

            uint8_t out[kSmartBytes]{};
            uint32_t cqe = 0u;
            assert(q.reapSmartLog(pending, tSub + 1000ULL, out, &cqe) == ReadStatus::Ok);
            assert(bus.spinCalls == 0u && bus.pauseCalls == 0u);
            assert(r.adminSeq == expectedStart + k + 1U);
            assert(bus.ccWrites == 0u);
            assert(bus.adminSqDoorbells == 1u && bus.adminCqDoorbells == 1u);
            // Exact NVMe command encoding + disjoint page 1 + 0x800 PRP1 + zero page 2 touches!
            assert(bus.lastAdminOpc == kAdminOpGetLogPage);
            assert(bus.lastAdminNsid == kSmartNsid);
            assert(bus.lastAdminPrp1 == r.dma[1] + kSmartDmaOffset);
            assert(bus.lastAdminPrp2 == 0ULL);
            assert(bus.lastAdminCdw10 == kSmartCdw10);
            assert(bus.lastAdminCdw11 == 0u && bus.lastAdminCdw12 == 0u && bus.lastAdminCdw13 == 0u);
            assert(bus.syncedDataBeforeDoorbell && bus.preSyncCount == 1u);
            assert(bus.postSyncCount == 1u && !bus.injectedDmaPendingSync);
            assert(bus.page2SyncCount == 0u);
            assert(memcmp(bus.pages + 2048U, page2Canary, sizeof(page2Canary)) == 0);

            SmartSample s{};
            assert(parseSmartLog(out, tSub + 1000ULL, s));
            assert(s.compositeDeciC == (int32_t(tempK) - 273) * 10);
            assert(s.sensor1DeciC == 390 && s.sensor2DeciC == -32768);
            assert(s.tempValidMask == 0x03u); // bit0 + bit1 only; sensor2==0 suppressed!
            assert(s.criticalWarning == 0x01u && s.availSpare == 98u &&
                   s.spareThreshold == 10u && s.percentUsed == 3u);
            assert(s.dataUnitsRead == 123456ULL + k && s.dataUnitsWritten == 654321ULL + k);
            assert(s.powerCycles == 42ULL && s.powerOnHours == 100ULL + k &&
                   s.unsafeShutdowns == 1ULL && s.mediaErrors == 0ULL);
        }
        // Normal IO SQ1 block read still works cleanly right after SMART reads!
        assert(q.read(0, 1) == nullptr && bus.ioReads == 1U);
    }
}

void testNonBlockingDelayedCqeAndBurstReap() {
    using namespace GaokunNvmeSmart;

    // 1. Delayed 250 ms Admin CQE: SQ1 reads complete with 0 spins / 0 sleeps while
    //    SMART stays in-flight, and CQE is cleanly reaped once ready at t = +250 ms.
    {
        SmartMockBus bus{};
        bus.adminSeqSeen = 3U;
        GaokunNvme::Report r{};
        initReport(r, true);
        assert(GaokunNvme::createIoQueues(bus, r, bus.pages) == nullptr);
        GaokunNvme::Queue<SmartMockBus> q{bus, r, bus.pages};
        bus.resetStats();
        bus.mode = SmartMockBus::Mode::DelayedOk;
        buildSmartLog(bus.smartPayload, 314u, 315u, 312u, 0u, 100u, 10u, 0u,
                      1ULL, 2ULL, 3ULL, 4ULL, 0ULL, 0ULL);

        PollState ps{};
        ps.enabled = true;
        const uint64_t t0 = 5000000ULL;
        assert(ps.due(t0));
        assert(q.submitSmartLog(ps.pending, t0) == ReadStatus::Pending);
        assert(ps.inFlight() && !ps.due(t0) && ps.sleepMs(t0) == kSmartInFlightSleepMs);

        uint8_t out[kSmartBytes]{};
        // Still pending at +1 ms & +150 ms; IO SQ1 reads run immediately with 0 SMART wait!
        assert(q.reapSmartLog(ps.pending, t0 + 1000ULL, out) == ReadStatus::Pending);
        assert(q.read(10, 1) == nullptr && bus.ioReads == 1U);
        assert(q.reapSmartLog(ps.pending, t0 + 150000ULL, out) == ReadStatus::Pending);
        assert(q.read(11, 1) == nullptr && bus.ioReads == 2U);
        assert(bus.spinCalls == 0u && bus.pauseCalls == 0u && bus.adminCqDoorbells == 0u);

        // At +250 ms, SSD finishes SMART DMA + CQE; reap succeeds cleanly!
        bus.completeDelayedAdmin();
        assert(q.reapSmartLog(ps.pending, t0 + 250000ULL, out) == ReadStatus::Ok);
        assert(!ps.noteResult(ReadStatus::Ok, t0 + 250000ULL));
        assert(!ps.inFlight() && ps.active() && !ps.faulted && r.adminSeq == 9U);
        assert(bus.spinCalls == 0u && bus.pauseCalls == 0u && bus.adminCqDoorbells == 1u);
        SmartSample s{};
        assert(parseSmartLog(out, t0 + 250000ULL, s) && s.compositeDeciC == 410);
    }

    // 2. Late reap after SQ1 burst (> 300 ms): if CQE ALREADY completed, reapSmartLog()
    //    must reap Ok rather than falsely declaring Timeout and permanently latching faulted.
    {
        SmartMockBus bus{};
        bus.adminSeqSeen = 3U;
        GaokunNvme::Report r{};
        initReport(r, true);
        assert(GaokunNvme::createIoQueues(bus, r, bus.pages) == nullptr);
        GaokunNvme::Queue<SmartMockBus> q{bus, r, bus.pages};
        bus.resetStats();
        bus.mode = SmartMockBus::Mode::DelayedOk;
        buildSmartLog(bus.smartPayload, 316u, 0u, 0u, 0u, 99u, 10u, 1u, 0, 0, 0, 0, 0, 0);

        SmartPending p{};
        const uint64_t t0 = 2000000ULL;
        assert(q.submitSmartLog(p, t0) == ReadStatus::Pending);
        bus.completeDelayedAdmin();
        uint8_t out[kSmartBytes]{};
        assert(q.reapSmartLog(p, t0 + 400000ULL, out) == ReadStatus::Ok);
        SmartSample s{};
        assert(parseSmartLog(out, t0 + 400000ULL, s) && s.compositeDeciC == 430);
    }
}

void testKelvinBoundsAndParser() {
    using namespace GaokunNvmeSmart;
    int32_t dC = 999;
    assert(!kelvinToDeciC(0u, dC));
    assert(!kelvinToDeciC(222u, dC));
    assert(kelvinToDeciC(223u, dC) && dC == -500);
    assert(kelvinToDeciC(273u, dC) && dC == 0);
    assert(kelvinToDeciC(310u, dC) && dC == 370);
    assert(kelvinToDeciC(423u, dC) && dC == 1500);
    assert(!kelvinToDeciC(424u, dC));
    assert(!kelvinToDeciC(0xFFFFu, dC));

    // All-zero SMART log -> composite invalid (returns false), mask == 0, temps == -32768.
    uint8_t zero[kSmartBytes]{};
    SmartSample s{};
    assert(!parseSmartLog(zero, 0ULL, s));
    assert(s.updatedUs == 1ULL); // 0 clamped to 1 so valid timestamps never alias empty
    assert(s.tempValidMask == 0u && s.compositeDeciC == -32768 &&
           s.sensor1DeciC == -32768 && s.sensor2DeciC == -32768);

    // Distinct valid Sensor 1 & Sensor 2 alongside Composite.
    uint8_t raw[kSmartBytes]{};
    buildSmartLog(raw, 315u, 320u, 308u, 0u, 100u, 10u, 1u, 10ULL, 20ULL, 5ULL, 12ULL, 0ULL, 0ULL);
    assert(parseSmartLog(raw, 5000000ULL, s));
    assert(s.tempValidMask == 0x07u);
    assert(s.compositeDeciC == 420 && s.sensor1DeciC == 470 && s.sensor2DeciC == 350);

    // Out-of-range Sensor 1 (0xFFFF) & zero Sensor 2 suppressed cleanly.
    buildSmartLog(raw, 315u, 0xFFFFu, 0u, 0u, 100u, 10u, 1u, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL, 0ULL);
    assert(parseSmartLog(raw, 5000000ULL, s));
    assert(s.tempValidMask == 0x01u && s.sensor1DeciC == -32768 && s.sensor2DeciC == -32768);
}

void testErrorIsolationAndFaultLatch() {
    using namespace GaokunNvmeSmart;

    // 1. Clean CQE errors advance adminSeq cleanly and latch unsupported after 3rd error.
    {
        SmartMockBus bus{};
        bus.adminSeqSeen = 3U;
        GaokunNvme::Report r{};
        initReport(r, true);
        assert(GaokunNvme::createIoQueues(bus, r, bus.pages) == nullptr);
        GaokunNvme::Queue<SmartMockBus> q{bus, r, bus.pages};
        bus.mode = SmartMockBus::Mode::CmdError;

        PollState ps{};
        ps.enabled = true;
        uint8_t out[kSmartBytes]{};
        uint32_t cqe = 0u;
        uint64_t t = 1000000ULL;

        for (unsigned i = 1u; i <= 3u; ++i) {
            assert(ps.due(t));
            assert(q.submitSmartLog(ps.pending, t) == ReadStatus::Pending);
            const auto rc = q.reapSmartLog(ps.pending, t + 1000ULL, out, &cqe);
            assert(rc == ReadStatus::CommandError && ((cqe >> 17) & 0x7ffU) == 2U);
            assert(r.adminSeq == 8U + i);
            const bool halted = ps.noteResult(rc, t + 1000ULL);
            assert(halted == (i == 3u));
            assert(!ps.inFlight() && ps.unsupported == (i == 3u) && !ps.faulted);
            t += kSmartPollIntervalUs + 1000ULL;
        }
        assert(!ps.active() && !ps.due(t) && ps.sleepMs(t) == 0u);
        assert(bus.ccWrites == 0u && bus.spinCalls == 0u && bus.pauseCalls == 0u);
        // Boot block I/O on IO SQ1 remains 100% online!
        assert(q.read(10, 1) == nullptr && bus.ioReads == 1U);
    }

    // 2. Monotonic 300 ms timeout: ZERO spins/pauses, stays Pending up to 299.999 ms,
    //    NO adminSeq advance, NO CC/CSTS touch, permanent faulted latch, IO SQ1 stays 100%
    //    online, AND late SMART DMA arriving after timeout writes ONLY to quarantined
    //    page 1 + 0x800 — NEVER corrupting APFS page 2!
    {
        SmartMockBus bus{};
        bus.adminSeqSeen = 3U;
        GaokunNvme::Report r{};
        initReport(r, true);
        assert(GaokunNvme::createIoQueues(bus, r, bus.pages) == nullptr);
        GaokunNvme::Queue<SmartMockBus> q{bus, r, bus.pages};
        bus.resetStats();
        bus.mode = SmartMockBus::Mode::Timeout;

        PollState ps{};
        ps.enabled = true;
        uint8_t out[kSmartBytes]{};
        const uint64_t t0 = 2000000ULL;
        assert(q.submitSmartLog(ps.pending, t0) == ReadStatus::Pending);
        assert(ps.inFlight());
        // Just before 300 ms: still Pending (0 spins/pauses).
        assert(q.reapSmartLog(ps.pending, t0 + uint64_t(kSmartTimeoutMs) * 1000ULL - 1ULL, out) ==
               ReadStatus::Pending);
        // IO SQ1 keeps running unaffected while SMART is still in-flight!
        assert(q.read(42, 1) == nullptr && bus.ioReads == 1U);
        // At exact 300 ms boundary: Timeout!
        const auto rc = q.reapSmartLog(ps.pending, t0 + uint64_t(kSmartTimeoutMs) * 1000ULL, out);
        assert(rc == ReadStatus::Timeout);
        assert(bus.spinCalls == 0u && bus.pauseCalls == 0u);
        assert(bus.adminCqDoorbells == 0u && bus.ccWrites == 0u);
        assert(r.adminSeq == 8U); // untouched!
        assert(bus.lastAdminPrp1 == r.dma[1] + kSmartDmaOffset);
        assert(ps.noteResult(rc, t0 + uint64_t(kSmartTimeoutMs) * 1000ULL));
        assert(ps.faulted && !ps.inFlight() && !ps.active() && !ps.due(999999999ULL));

        // Simulate late NVMe SMART DMA completing after timeout into captured PRP1:
        uint8_t apfsData[512];
        memcpy(apfsData, bus.pages + 2048U, sizeof(apfsData));
        assert(bus.lastAdminPrp1 >= r.dma[1] && bus.lastAdminPrp1 + kSmartBytes <= r.dma[1] + 4096ULL);
        const uint64_t offInPage1 = bus.lastAdminPrp1 - r.dma[1];
        assert(offInPage1 == kSmartDmaOffset && offInPage1 >= 256ULL); // disjoint from 256 B Admin CQ
        memset(reinterpret_cast<uint8_t *>(bus.pages + 1024U) + offInPage1, 0xEE, kSmartBytes);
        // APFS page 2 is 100% untouched!
        assert(memcmp(bus.pages + 2048U, apfsData, sizeof(apfsData)) == 0);
    }

    // 3. BadCqe (wrong CID or non-zero SQID) latches faulted permanently without ringing CQ doorbell.
    for (auto badMode : {SmartMockBus::Mode::BadCid, SmartMockBus::Mode::BadSqid}) {
        SmartMockBus bus{};
        bus.adminSeqSeen = 3U;
        GaokunNvme::Report r{};
        initReport(r, true);
        assert(GaokunNvme::createIoQueues(bus, r, bus.pages) == nullptr);
        GaokunNvme::Queue<SmartMockBus> q{bus, r, bus.pages};
        bus.resetStats();
        bus.mode = badMode;

        PollState ps{};
        ps.enabled = true;
        uint8_t out[kSmartBytes]{};
        assert(q.submitSmartLog(ps.pending, 2000000ULL) == ReadStatus::Pending);
        const auto rc = q.reapSmartLog(ps.pending, 2001000ULL, out);
        assert(rc == ReadStatus::BadCqe);
        assert(bus.adminCqDoorbells == 0u && bus.ccWrites == 0u && r.adminSeq == 8U);
        assert(ps.noteResult(rc, 2001000ULL) && ps.faulted && !ps.inFlight() && !ps.active());
        assert(q.read(7, 1) == nullptr && bus.ioReads == 1U);
    }

    // 4. NotReady guard when DMA/out/pending invalid or r.dma[1] unaligned does not ring doorbell.
    {
        SmartMockBus bus{};
        GaokunNvme::Report r{};
        GaokunNvme::Queue<SmartMockBus> q{bus, r, bus.pages};
        SmartPending p{};
        uint8_t out[kSmartBytes]{};
        assert(q.submitSmartLog(p, 1000ULL) == ReadStatus::NotReady && !p.active);
        assert(q.reapSmartLog(p, 1000ULL, out) == ReadStatus::NotReady);
        r.dma[1] = 0x90001004ULL; // unaligned page 1 -> rejected!
        assert(q.submitSmartLog(p, 1000ULL) == ReadStatus::NotReady && !p.active);
        r.dma[1] = 0x90001000ULL;
        p.active = true;
        p.slot = 16U; // out-of-range slot rejected
        assert(q.reapSmartLog(p, 1000ULL, out) == ReadStatus::NotReady);
        p.slot = 0U;
        assert(q.reapSmartLog(p, 1000ULL, nullptr) == ReadStatus::NotReady);
        assert(bus.adminSqDoorbells == 0u);
    }
}

void testSeqlockCacheAndStaleness() {
    using namespace GaokunNvmeSmart;
    SmartCache cache{};
    SmartSample out{};
    // Cold cache -> not fresh
    assert(!cache.readFresh(1000000ULL, out));

    SmartSample in{};
    in.updatedUs = 10000000ULL;
    in.compositeDeciC = 410;
    in.sensor1DeciC = 450;
    in.tempValidMask = 0x03u;
    in.availSpare = 99u;
    in.percentUsed = 2u;
    in.powerOnHours = 123ULL;
    cache.publish(in);

    // Fresh at exact boundary (age == 35 s), expired at +1 us, rejected if clock < updatedUs.
    assert(cache.readFresh(10000000ULL, out) && out.compositeDeciC == 410 &&
           out.sensor1DeciC == 450 && out.tempValidMask == 0x03u &&
           out.availSpare == 99u && out.percentUsed == 2u && out.powerOnHours == 123ULL);
    assert(cache.readFresh(10000000ULL + kSmartStaleUs, out));
    assert(!cache.readFresh(10000000ULL + kSmartStaleUs + 1ULL, out));
    assert(!cache.readFresh(9999999ULL, out));

    // Full 512-byte raw SMART payload round-trip through seqlock + 35 s staleness.
    uint8_t rawIn[kSmartBytes]{};
    buildSmartLog(rawIn, 314u, 318u, 311u, 0x04u, 97u, 10u, 5u,
                  0x1122334455ULL, 0x66778899AAULL, 77ULL, 888ULL, 2ULL, 1ULL);
    rawIn[511] = 0x5Au;
    SmartSample parsed{};
    assert(parseSmartLog(rawIn, 20000000ULL, parsed));
    cache.publish(parsed, rawIn);

    uint8_t rawOut[kSmartBytes]{};
    uint8_t cwOut = 0u;
    assert(cache.readFreshRaw(20000000ULL, rawOut, &cwOut));
    assert(cwOut == 0x04u && memcmp(rawOut, rawIn, kSmartBytes) == 0);
    assert(cache.readFreshRaw(20000000ULL + kSmartStaleUs, rawOut));
    assert(!cache.readFreshRaw(20000000ULL + kSmartStaleUs + 1ULL, rawOut));
    assert(!cache.readFreshRaw(19999999ULL, rawOut));

    // Odd-seq contention returns false cleanly without reading torn fields.
    cache.seq |= 1u;
    assert(!cache.snapshot(out));
    assert(!cache.readFresh(20000000ULL, out));
    assert(!cache.readFreshRaw(20000000ULL, rawOut));
    cache.seq &= ~1u;
    assert(cache.readFresh(20000000ULL, out));
    assert(cache.readFreshRaw(20000000ULL, rawOut));

    // Immediate invalidation clears both scalar and 512 B raw cache immediately.
    cache.invalidate();
    assert(!cache.readFresh(20000000ULL, out));
    assert(!cache.readFreshRaw(20000000ULL, rawOut));
    uint64_t tsCheck = 99ULL;
    assert(cache.snapshotRaw(tsCheck, rawOut) && tsCheck == 0ULL);
    for (uint8_t b : rawOut) assert(b == 0u);
}

void testUserClientSelectorPlannerAndIdentifyCapture() {
    using namespace GaokunNvmeSmart;

    // 1. Selector 0 (SMARTReadData): 1 scalar input (userVA), 512 B copy.
    {
        uint64_t va = 0x100004000ULL;
        auto p = planSmartUserClientCall(kSelSmartReadData, &va, 1u, nullptr, 0u, 0u, 0u, false, 1u);
        assert(p.action == UcAction::CopySmartRaw && p.userVA == va && p.copyBytes == kSmartBytes);
        // Reject null VA, overflow VA, wrong scalar count, non-zero struct/output, or OOL.
        uint64_t zero = 0ULL, ovf = UINT64_MAX - 100ULL;
        assert(planSmartUserClientCall(kSelSmartReadData, &zero, 1u, nullptr, 0u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelSmartReadData, &ovf, 1u, nullptr, 0u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelSmartReadData, nullptr, 1u, nullptr, 0u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelSmartReadData, &va, 0u, nullptr, 0u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelSmartReadData, &va, 2u, nullptr, 0u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelSmartReadData, &va, 1u, nullptr, 4u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelSmartReadData, &va, 1u, nullptr, 0u, 1u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelSmartReadData, &va, 1u, nullptr, 0u, 0u, 8u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelSmartReadData, &va, 1u, nullptr, 0u, 0u, 0u, true, 1u).action == UcAction::RejectBadArg);
    }

    // 2. Selector 1 (GetIdentifyData): 12 B packed { userVA, nsid }.
    {
        uint8_t in[12]{};
        const uint64_t va = 0x100008000ULL;
        uint32_t nsid = 0u;
        memcpy(in, &va, 8u);
        memcpy(in + 8u, &nsid, 4u);
        auto p = planSmartUserClientCall(kSelGetIdentifyData, nullptr, 0u, in, 12u, 0u, 0u, false, 1u);
        assert(p.action == UcAction::CopyIdentifyCtrl && p.userVA == va && p.copyBytes == kIdentifyBytes);

        nsid = 1u;
        memcpy(in + 8u, &nsid, 4u);
        p = planSmartUserClientCall(kSelGetIdentifyData, nullptr, 0u, in, 12u, 0u, 0u, false, 1u);
        assert(p.action == UcAction::CopyIdentifyNs && p.userVA == va && p.copyBytes == kIdentifyBytes);

        // Wrong NSID or inactive activeNsid==0 rejected cleanly.
        nsid = 2u;
        memcpy(in + 8u, &nsid, 4u);
        assert(planSmartUserClientCall(kSelGetIdentifyData, nullptr, 0u, in, 12u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        nsid = 1u;
        memcpy(in + 8u, &nsid, 4u);
        assert(planSmartUserClientCall(kSelGetIdentifyData, nullptr, 0u, in, 12u, 0u, 0u, false, 0u).action == UcAction::RejectBadArg);

        // Bad struct sizes, null/overflow VA, extra scalar inputs rejected.
        assert(planSmartUserClientCall(kSelGetIdentifyData, nullptr, 0u, in, 8u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelGetIdentifyData, nullptr, 0u, in, 16u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelGetIdentifyData, nullptr, 0u, nullptr, 12u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        const uint64_t ovf = UINT64_MAX - 2048ULL;
        memcpy(in, &ovf, 8u);
        assert(planSmartUserClientCall(kSelGetIdentifyData, nullptr, 0u, in, 12u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
    }

    // 3. Selector 5 (GetLogPage): 16 B packed { userVA, lid, numDwords }.
    {
        uint8_t in[16]{};
        const uint64_t va = 0x10000C000ULL;
        uint32_t lid = kLogIdSmart, numd = 127u;
        memcpy(in, &va, 8u);
        memcpy(in + 8u, &lid, 4u);
        memcpy(in + 12u, &numd, 4u);
        auto p = planSmartUserClientCall(kSelGetLogPage, nullptr, 0u, in, 16u, 0u, 0u, false, 1u);
        assert(p.action == UcAction::CopySmartRaw && p.userVA == va && p.copyBytes == 512u);

        numd = 0u; // 1 dword = 4 bytes
        memcpy(in + 12u, &numd, 4u);
        p = planSmartUserClientCall(kSelGetLogPage, nullptr, 0u, in, 16u, 0u, 0u, false, 1u);
        assert(p.action == UcAction::CopySmartRaw && p.copyBytes == 4u);

        // Size > 512 B (numd=128) or non-SMART LID (e.g. LID=1 Error Info) -> RejectUnsupported.
        numd = 128u;
        memcpy(in + 12u, &numd, 4u);
        assert(planSmartUserClientCall(kSelGetLogPage, nullptr, 0u, in, 16u, 0u, 0u, false, 1u).action == UcAction::RejectUnsupported);
        lid = 1u; numd = 15u;
        memcpy(in + 8u, &lid, 4u);
        memcpy(in + 12u, &numd, 4u);
        assert(planSmartUserClientCall(kSelGetLogPage, nullptr, 0u, in, 16u, 0u, 0u, false, 1u).action == UcAction::RejectUnsupported);

        // numDwords >= 65536 (Apple 26C62 limit) or overflow VA or wrong struct size -> RejectBadArg.
        lid = kLogIdSmart; numd = kMaxLogPageNumDwords;
        memcpy(in + 8u, &lid, 4u);
        memcpy(in + 12u, &numd, 4u);
        assert(planSmartUserClientCall(kSelGetLogPage, nullptr, 0u, in, 16u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        numd = 0u;
        const uint64_t ovf = UINT64_MAX - 2ULL;
        memcpy(in, &ovf, 8u);
        memcpy(in + 12u, &numd, 4u);
        assert(planSmartUserClientCall(kSelGetLogPage, nullptr, 0u, in, 16u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
        assert(planSmartUserClientCall(kSelGetLogPage, nullptr, 0u, in, 12u, 0u, 0u, false, 1u).action == UcAction::RejectBadArg);
    }

    // 4. Selector 18 (GetCriticalWarning): 0 inputs, >= 1 scalar output.
    {
        assert(planSmartUserClientCall(kSelGetCriticalWarn, nullptr, 0u, nullptr, 0u, 1u, 0u, false, 1u).action ==
               UcAction::ReturnCriticalWarning);
        assert(planSmartUserClientCall(kSelGetCriticalWarn, nullptr, 0u, nullptr, 0u, 0u, 0u, false, 1u).action ==
               UcAction::RejectBadArg);
        uint64_t extra = 0ULL;
        assert(planSmartUserClientCall(kSelGetCriticalWarn, &extra, 1u, nullptr, 0u, 1u, 0u, false, 1u).action ==
               UcAction::RejectBadArg);
    }

    // 5. Exhaustive allowlist check: ALL selectors in [0..255] \ {0, 1, 5, 18} -> RejectUnsupported.
    for (uint32_t sel = 0u; sel <= 255u; ++sel) {
        if (sel == kSelSmartReadData || sel == kSelGetIdentifyData ||
            sel == kSelGetLogPage || sel == kSelGetCriticalWarn) {
            continue;
        }
        assert(planSmartUserClientCall(sel, nullptr, 0u, nullptr, 0u, 0u, 0u, false, 1u).action ==
               UcAction::RejectUnsupported);
    }

    // 6. Boot IdentifyPages capture inside GaokunNvme::identify() (n==0 ctrl & n==2 ns).
    {
        struct IdentifyMockBus {
            uint32_t pages[16 * 1024]{};
            uint8_t  ctrlPage[4096]{};
            uint8_t  nsPage[4096]{};
            uint32_t cc = 0u;
            uint32_t csts = 0u;
            uint32_t aqa = 0u;
            uint64_t asq = 0ULL;
            uint64_t acq = 0ULL;
            bool     badId = false;

            void sync(uint32_t *, unsigned) {}
            void spin() {}
            void pause() {}
            uint32_t read(unsigned off) const {
                if (off == 0x14u) return cc;
                if (off == 0x1cu) return csts;
                if (off == 0x24u) return aqa;
                if (off == 0x28u) return uint32_t(asq);
                if (off == 0x2cu) return uint32_t(asq >> 32);
                if (off == 0x30u) return uint32_t(acq);
                if (off == 0x34u) return uint32_t(acq >> 32);
                return 0u;
            }
            void write(unsigned off, uint32_t val) {
                if (off == 0x14u) {
                    cc = val;
                    csts = (val & 1u) ? 1u : 0u;
                    if (val & (1u << 14)) csts |= 8u;
                } else if (off == 0x24u) aqa = val;
                else if (off == 0x28u) asq = (asq & 0xffffffff00000000ULL) | val;
                else if (off == 0x2cu) asq = (asq & 0x00000000ffffffffULL) | (uint64_t(val) << 32);
                else if (off == 0x30u) acq = (acq & 0xffffffff00000000ULL) | val;
                else if (off == 0x34u) acq = (acq & 0x00000000ffffffffULL) | (uint64_t(val) << 32);
                else if (off == 0x1000u) {
                    const unsigned n = val - 1u;
                    const uint32_t *sq = pages + 16u * n;
                    uint32_t *cq = pages + 1024u + 4u * n;
                    uint32_t *data = pages + 2048u;
                    const uint16_t cid = static_cast<uint16_t>(sq[0] >> 16);
                    if (n == 0u) {
                        memcpy(data, ctrlPage, 4096u);
                        if (badId) data[0] ^= 0xFFFFu;
                    } else if (n == 1u) {
                        memset(data, 0, 4096u);
                        data[0] = 1u; // active NSID = 1
                    } else if (n == 2u) {
                        memcpy(data, nsPage, 4096u);
                    }
                    cq[0] = cq[1] = cq[2] = 0u;
                    cq[3] = (1u << 16) | cid;
                }
            }
        };

        IdentifyMockBus bus{};
        // Populate realistic Identify Controller & Namespace pages.
        bus.ctrlPage[0] = 0x4Du; bus.ctrlPage[1] = 0x1Eu; // PCI VID = 0x1E4D
        memcpy(bus.ctrlPage + 4, "SN00012345          ", 20);
        memcpy(bus.ctrlPage + 24, "PCIe-8 SSD 512GB                        ", 40);
        memcpy(bus.ctrlPage + 64, "FW1.0   ", 8);
        bus.ctrlPage[4095] = 0x7Eu;
        const uint64_t nsBlocks = 1000215216ULL;
        memcpy(bus.nsPage + 0, &nsBlocks, 8);
        bus.nsPage[25] = 0u; // NLBAF = 0 (1 format)
        bus.nsPage[26] = 0u; // FLBAS = 0
        bus.nsPage[130] = 9u; // LBADS = 9 (512 B)
        bus.nsPage[4095] = 0xA5u;

        GaokunNvme::Report r{};
        r.id = 0x12341E4Du;
        r.capLo = 0x00010000u;
        r.enableIo = false;
        for (unsigned i = 0; i < 16u; ++i) r.dma[i] = 0x90000000ULL + uint64_t(i) * 4096ULL;

        IdentifyPages idPages{};
        const char *res = GaokunNvme::identify(bus, r, bus.pages, nullptr, &idPages);
        assert(res && strcmp(res, "identified") == 0);
        assert(idPages.ready == 1u && idPages.nsid == 1u);
        assert(memcmp(idPages.controller, bus.ctrlPage, kIdentifyBytes) == 0);
        assert(memcmp(idPages.ns, bus.nsPage, kIdentifyBytes) == 0);

        // Failed identify (bad VID) must leave ready == 0!
        bus.badId = true;
        res = GaokunNvme::identify(bus, r, bus.pages, nullptr, &idPages);
        assert(res && strcmp(res, "bad-id") == 0);
        assert(idPages.ready == 0u && idPages.nsid == 0u);
    }

    // 7. Production writeUserDescriptor() fault-injection & security bounds proof:
    //    verifies exact prepare(dirIn) -> writeBytes -> complete(dirIn) -> release()
    //    balance, zero leaks, cross-task / kernel_task rejection, and bad VA handling.
    {
        constexpr int kOk = 0, kNoPerm = -1, kBadArg = -2, kNoMem = -3, kVmErr = -4, kPrepErr = -5, kCompErr = -6;
        constexpr uint32_t kDirIn = 1u;
        void *const kKernelTask = reinterpret_cast<void *>(0x1000);
        void *const kUserTaskA  = reinterpret_cast<void *>(0x2000);
        void *const kUserTaskB  = reinterpret_cast<void *>(0x3000);

        struct MockMd {
            int      prepRc = 0;
            int      compRc = 0;
            uint64_t forceShortWrite = 0ULL;
            unsigned prepCalls = 0u;
            unsigned writeCalls = 0u;
            unsigned compCalls = 0u;
            unsigned releaseCalls = 0u;
            uint32_t prepDir = 0u;
            uint32_t compDir = 0u;
            uint8_t  dst[512]{};

            int prepare(uint32_t d) { ++prepCalls; prepDir = d; return prepRc; }
            uint64_t writeBytes(uint64_t off, const void *src, uint32_t n) {
                ++writeCalls;
                assert(prepCalls == 1u && compCalls == 0u && off == 0ULL && n <= sizeof(dst));
                if (forceShortWrite) return forceShortWrite;
                memcpy(dst, src, n);
                return n;
            }
            int complete(uint32_t d) { ++compCalls; compDir = d; return compRc; }
            void release() { ++releaseCalls; }
        };

        uint8_t payload[512];
        for (unsigned i = 0; i < 512u; ++i) payload[i] = static_cast<uint8_t>((i * 7u) & 0xFFu);

        // 7a. Normal write succeeds with balanced prepare/writeBytes/complete/release.
        {
            MockMd md{};
            int rc = writeUserDescriptor(0x100004000ULL, payload, 512u,
                                         kUserTaskA, kUserTaskA, kKernelTask,
                                         kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr,
                                         [&](uint64_t va, uint32_t len, uint32_t d, void *t) {
                                             assert(va == 0x100004000ULL && len == 512u && d == kDirIn && t == kUserTaskA);
                                             return &md;
                                         });
            assert(rc == kOk && md.prepCalls == 1u && md.writeCalls == 1u &&
                   md.compCalls == 1u && md.releaseCalls == 1u &&
                   md.prepDir == kDirIn && md.compDir == kDirIn &&
                   memcmp(md.dst, payload, 512u) == 0);
        }
        // 7b. Cross-task Mach port confused deputy & kernel_task rejected before allocating MD.
        {
            unsigned creates = 0u;
            auto noopCreate = [&](uint64_t, uint32_t, uint32_t, void *) -> MockMd * { ++creates; return nullptr; };
            assert(writeUserDescriptor(0x100004000ULL, payload, 512u, kUserTaskA, kUserTaskB, kKernelTask,
                                       kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr, noopCreate) == kNoPerm);
            assert(writeUserDescriptor(0x100004000ULL, payload, 512u, kKernelTask, kKernelTask, kKernelTask,
                                       kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr, noopCreate) == kNoPerm);
            assert(writeUserDescriptor(0x100004000ULL, payload, 512u, static_cast<void *>(nullptr), kUserTaskA, kKernelTask,
                                       kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr, noopCreate) == kNoPerm);
            assert(writeUserDescriptor(0ULL, payload, 512u, kUserTaskA, kUserTaskA, kKernelTask,
                                       kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr, noopCreate) == kBadArg);
            assert(writeUserDescriptor(UINT64_MAX - 10ULL, payload, 512u, kUserTaskA, kUserTaskA, kKernelTask,
                                       kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr, noopCreate) == kBadArg);
            assert(creates == 0u);
            // withAddressRange returning nullptr -> kNoMem cleanly.
            assert(writeUserDescriptor(0x100004000ULL, payload, 512u, kUserTaskA, kUserTaskA, kKernelTask,
                                       kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr, noopCreate) == kNoMem);
            assert(creates == 1u);
        }
        // 7c. prepare() fails -> writeBytes & complete NOT called, MD still released!
        {
            MockMd md{};
            md.prepRc = kPrepErr;
            int rc = writeUserDescriptor(0x100004000ULL, payload, 512u,
                                         kUserTaskA, kUserTaskA, kKernelTask,
                                         kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr,
                                         [&](uint64_t, uint32_t, uint32_t, void *) { return &md; });
            assert(rc == kPrepErr && md.prepCalls == 1u && md.writeCalls == 0u &&
                   md.compCalls == 0u && md.releaseCalls == 1u);
        }
        // 7d. Short writeBytes -> complete() STILL called & MD released, returns kVmErr!
        {
            MockMd md{};
            md.forceShortWrite = 128ULL;
            int rc = writeUserDescriptor(0x100004000ULL, payload, 512u,
                                         kUserTaskA, kUserTaskA, kKernelTask,
                                         kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr,
                                         [&](uint64_t, uint32_t, uint32_t, void *) { return &md; });
            assert(rc == kVmErr && md.prepCalls == 1u && md.writeCalls == 1u &&
                   md.compCalls == 1u && md.releaseCalls == 1u);
        }
        // 7e. complete() fails -> MD released, returns complete() error!
        {
            MockMd md{};
            md.compRc = kCompErr;
            int rc = writeUserDescriptor(0x100004000ULL, payload, 512u,
                                         kUserTaskA, kUserTaskA, kKernelTask,
                                         kDirIn, kOk, kNoPerm, kBadArg, kNoMem, kVmErr,
                                         [&](uint64_t, uint32_t, uint32_t, void *) { return &md; });
            assert(rc == kCompErr && md.prepCalls == 1u && md.writeCalls == 1u &&
                   md.compCalls == 1u && md.releaseCalls == 1u);
        }
    }
}

} // namespace

int main() {
    testAdminSeqAndWrapAndSync();
    testNonBlockingDelayedCqeAndBurstReap();
    testKelvinBoundsAndParser();
    testErrorIsolationAndFaultLatch();
    testSeqlockCacheAndStaleness();
    testUserClientSelectorPlannerAndIdentifyCapture();
    std::puts("PASS gaokun_nvme_smart_host");
    return 0;
}
