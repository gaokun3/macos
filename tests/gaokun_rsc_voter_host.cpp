// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan + concurrency unit tests for GaokunRscVoter.h and GaokunOrphanGdsc.h.
#include "GaokunRscVoter.h"
#include "GaokunOrphanGdsc.h"

#include <atomic>
#include <cassert>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

using namespace gaokun::rsc;

namespace {

VoterConfig makeConfig() {
    VoterConfig cfg{};
    cfg.mmcxAddr = 0x30020u;
    cfg.cn1Addr = 0x50040u;
    cfg.mm1Addr = 0x50050u;
    cfg.mediaValid = true;
    cfg.mmcxDisplayIdx = 4u; // SVS_L1 (192)
    cfg.mmcxTurboIdx = 7u;   // TURBO_L1 (416)
    return cfg;
}

void testKeepaliveAndDisplayFloor() {
    RscVoterCore v{};
    v.init(makeConfig(), 8u, 9u, 1u, {kBcmMaxVote, kBcmMaxVote}, {kBcmMaxVote, kBcmMaxVote},
           kAcvEnableMask, kStepAll, 60u);

    // Zero out every client explicitly to prove hard .keepalive and DPU scanout floor invariants.
    for (unsigned i = 0; i < unsigned(Client::Count); ++i)
        v.setClientVote(Client(i), ClientVote{});

    const AggregatedState a60 = v.aggregate();
    assert(a60.mc0.peak >= kMc0Display60Peak && a60.mc0.avg >= kMc0Display60Avg);
    assert(a60.sh0.peak >= 1u);
    assert(a60.sn0.peak >= 1u); // SN0 (qns_gemnoc_sf) MUST never drop to 0!
    assert(a60.sn4.avg == 0u && a60.sn4.peak == 0u);
    assert(a60.ce0.avg == 0u && a60.ce0.peak == 0u);
    assert(a60.cn1.avg == 0u && a60.cn1.peak == 0u);
    assert(a60.mm1.avg == 0u && a60.mm1.peak == 0u);
    assert(a60.cx >= v.cfg.cxMinFloor && a60.mx >= v.cfg.mxMinFloor && a60.gfx >= v.cfg.gfxBootIdx);
    assert(a60.mmcx == v.cfg.mmcxDisplayIdx); // Never drops below SVS_L1 on bright screen!
    assert((a60.acv & kAcvEnableMask) != 0u);

    // Switch panel to 120 Hz -> MC0 floor must rise to 2,929 MB/s (5580 ticks).
    v.refreshDisplay(120u);
    v.setClientVote(Client::Display, ClientVote{});
    const AggregatedState a120 = v.aggregate();
    assert(a120.mc0.peak == kMc0Display120Peak && a120.mc0.avg == kMc0Display120Avg);

    // Unknown refresh (0 Hz) must fail safe to 120 Hz floor.
    v.refreshDisplay(0u);
    assert(v.lastPanelHz == 120u);
    assert(v.aggregate().mc0.peak == kMc0Display120Peak);

    // Verify exact TCS word encodings in planned batches.
    PlannedBatch plan[kMaxPlannedBatches]{};
    const unsigned n = v.planBatches(a120, plan);
    assert(n == 4u);
    bool sawSn = false, sawMem = false, sawMedia = false, sawRails = false;
    for (unsigned i = 0; i < n; ++i) {
        if (plan[i].kind == BatchKind::SystemNoc) {
            sawSn = true;
            assert(plan[i].address[0] == v.cfg.sn0Addr);
            assert(plan[i].address[1] == v.cfg.sn4Addr);
            assert(plan[i].address[2] == v.cfg.ce0Addr);
            // SN0: commit=0, valid=1, vote_x=0, vote_y=1 -> 0x20000001
            assert(plan[i].value[0] == 0x20000001u);
            // SN4 & CE0: commit=1, valid=0, 0, 0 -> 0x40000000
            assert(plan[i].value[1] == 0x40000000u);
            assert(plan[i].value[2] == 0x40000000u);
        } else if (plan[i].kind == BatchKind::CoreMemory) {
            sawMem = true;
            assert((plan[i].value[0] & (kBcmCommitBit | kBcmValidBit)) ==
                   (kBcmCommitBit | kBcmValidBit));
            assert((plan[i].value[0] & kBcmMaxVote) == kMc0Display120Peak);
            assert((plan[i].value[1] & (kBcmCommitBit | kBcmValidBit)) ==
                   (kBcmCommitBit | kBcmValidBit));
            assert((plan[i].value[1] & kBcmMaxVote) >= 1u);
            assert(plan[i].value[2] == (kBcmCommitBit | kBcmValidBit | kAcvEnableMask));
        } else if (plan[i].kind == BatchKind::MediaLower) {
            sawMedia = true;
            // Lowering from uninitialized UEFI boot state to SVS_L1 + 0 clocks:
            // CN1/MM1 MUST drop BEFORE MMCX drops!
            assert(plan[i].address[0] == v.cfg.cn1Addr && plan[i].value[0] == 0x40000000u);
            assert(plan[i].address[1] == v.cfg.mm1Addr && plan[i].value[1] == 0x40000000u);
            assert(plan[i].address[2] == v.cfg.mmcxAddr && plan[i].value[2] == v.cfg.mmcxDisplayIdx);
        } else if (plan[i].kind == BatchKind::CoreRailsLower) {
            sawRails = true;
            // Lowering order: CX before MX, AFTER BCM batches!
            assert(i == n - 1u);
            assert(plan[i].address[0] == v.cfg.cxAddr);
            assert(plan[i].address[1] == v.cfg.mxAddr);
            assert(plan[i].address[2] == v.cfg.gfxAddr);
        }
    }
    assert(sawSn && sawMem && sawMedia && sawRails);
}

void testAllSixClientsMaxAggregation() {
    RscVoterCore v{};
    v.init(makeConfig(), 8u, 9u, 1u, {kBcmMaxVote, kBcmMaxVote}, {kBcmMaxVote, kBcmMaxVote},
           kAcvEnableMask, kStepAll, 60u);
    for (unsigned i = 0; i < unsigned(Client::Count); ++i)
        v.setClientVote(Client(i), ClientVote{});

    // Assign distinct winning resources to each of the 6 clients.
    ClientVote c0{}; c0.gfx = 2u;
    ClientVote c1{}; c1.mmcx = 5u; c1.mc0 = {400u, 3500u};
    ClientVote c2{}; c2.sh0 = {500u, 4000u}; c2.acv = kAcvEnableMask;
    ClientVote c3{}; c3.cn1 = {100u, 200u}; c3.mm1 = {300u, 400u}; c3.mmcx = 7u;
    ClientVote c4{}; c4.cx = 6u; c4.mx = 8u;
    ClientVote c5{}; c5.sn0 = {700u, 800u}; c5.sn4 = {900u, 1000u}; c5.ce0 = {1100u, 1200u};

    v.setClientVote(Client::BootKeepalive, c0);
    v.setClientVote(Client::Display, c1);
    v.setClientVote(Client::Gpu, c2);
    v.setClientVote(Client::IrisVpu, c3);
    v.setClientVote(Client::Uncore, c4);
    v.setClientVote(Client::ScmPas, c5);

    const AggregatedState agg = v.aggregate();
    assert(agg.gfx == 2u);
    assert(agg.mmcx == 7u);
    assert(agg.mc0.avg == 400u && agg.mc0.peak == 3500u);
    assert(agg.sh0.avg == 500u && agg.sh0.peak == 4000u);
    assert(agg.cn1.avg == 100u && agg.cn1.peak == 200u);
    assert(agg.mm1.avg == 300u && agg.mm1.peak == 400u);
    assert(agg.cx == 6u && agg.mx == 8u);
    assert(agg.sn0.avg == 700u && agg.sn0.peak == 800u);
    assert(agg.sn4.avg == 900u && agg.sn4.peak == 1000u);
    assert(agg.ce0.avg == 1100u && agg.ce0.peak == 1200u);
}

void testIrisConcurrentRefcountAndOrdering() {
    RscVoterCore v{};
    v.init(makeConfig(), 8u, 9u, 1u, {kBcmMaxVote, kBcmMaxVote}, {kBcmMaxVote, kBcmMaxVote},
           kAcvEnableMask, kStepMmcx, 60u);

    std::vector<PlannedBatch> sent;
    auto transport = [&](const PlannedBatch &b) -> int {
        sent.push_back(b);
        return 0;
    };

    // Initial sync with Stage 1 (kStepMmcx) only: drops CN1/MM1 -> 0, MMCX -> SVS_L1;
    // MC0/SH0/CX/MX/SN stay untouched (0 extra batches!).
    assert(v.sync(transport) == 0);
    assert(sent.size() == 1u && sent[0].kind == BatchKind::MediaLower);
    assert(sent[0].address[0] == v.cfg.cn1Addr && sent[0].value[0] == 0x40000000u);
    assert(sent[0].address[2] == v.cfg.mmcxAddr && sent[0].value[2] == v.cfg.mmcxDisplayIdx);
    assert(v.committed.mmcx == v.cfg.mmcxDisplayIdx);

    // Dirty-only check: second identical sync emits 0 batches.
    sent.clear();
    assert(v.sync(transport) == 0);
    assert(sent.empty() && v.stats.noopSkips == 1u);

    // Decode acquires Iris (0 -> 1): MMCX MUST rise BEFORE CN1/MM1!
    assert(v.acquireIris());
    assert(v.irisRefCount == 1u);
    assert(v.sync(transport) == 0);
    assert(sent.size() == 1u && sent[0].kind == BatchKind::MediaRaise);
    assert(sent[0].address[0] == v.cfg.mmcxAddr && sent[0].value[0] == v.cfg.mmcxTurboIdx);
    assert(sent[0].address[1] == v.cfg.cn1Addr && sent[0].value[1] == 0x6fffffffu);
    assert(sent[0].address[2] == v.cfg.mm1Addr && sent[0].value[2] == 0x6fffffffu);

    // Concurrent H.264/HEVC encode acquires Iris (1 -> 2): already at TURBO -> 0 batches!
    sent.clear();
    assert(v.acquireIris());
    assert(v.irisRefCount == 2u);
    assert(v.sync(transport) == 0);
    assert(sent.empty());
    assert(v.committed.mmcx == v.cfg.mmcxTurboIdx);

    // Decode finishes (2 -> 1): encode still active -> MMCX MUST remain TURBO, 0 batches!
    assert(v.releaseIris());
    assert(v.irisRefCount == 1u);
    assert(v.sync(transport) == 0);
    assert(sent.empty());
    assert(v.committed.mmcx == v.cfg.mmcxTurboIdx);
    assert(v.committed.cn1.peak == kBcmMaxVote && v.committed.mm1.peak == kBcmMaxVote);

    // Encode finishes (1 -> 0): CN1/MM1 drop BEFORE MMCX drops to SVS_L1!
    assert(v.releaseIris());
    assert(v.irisRefCount == 0u);
    assert(v.sync(transport) == 0);
    assert(sent.size() == 1u && sent[0].kind == BatchKind::MediaLower);
    assert(sent[0].address[0] == v.cfg.cn1Addr && sent[0].value[0] == 0x40000000u);
    assert(sent[0].address[1] == v.cfg.mm1Addr && sent[0].value[1] == 0x40000000u);
    assert(sent[0].address[2] == v.cfg.mmcxAddr && sent[0].value[2] == v.cfg.mmcxDisplayIdx);

    // Underflow rejected cleanly.
    assert(!v.releaseIris());
    assert(v.irisRefCount == 0u);
}

void testSteppedRailUnlockAndDemandCoupling() {
    RscVoterCore v{};
    v.init(makeConfig(), 8u, 9u, 1u, {kBcmMaxVote, kBcmMaxVote}, {kBcmMaxVote, kBcmMaxVote},
           kAcvEnableMask, 0u, 60u);

    std::vector<PlannedBatch> sent;
    auto transport = [&](const PlannedBatch &b) -> int {
        sent.push_back(b);
        return 0;
    };

    // Quiet idle demand: CPU Gear 0 (300/825 MHz, L3 960 MHz), GPU IFPC collapsed, 60 Hz panel.
    UncoreDemand quiet{};
    quiet.nowUs = 1000000ULL;
    quiet.panelHz = 60u;
    quiet.perfValid = true;
    quiet.eKHz = 300000u;
    quiet.pKHz = 825600u;
    quiet.l3KHz = 960000u;
    quiet.eBusyPermille = 30u;
    quiet.pBusyPermille = 10u;
    quiet.gpuLevel = 1u;
    quiet.gpuIfpcActive = true;
    quiet.gpuOobHeld = false;

    // Mask 0x00: boot envelope preserved, 0 TCS batches emitted.
    v.updateDemand(quiet);
    assert(v.sync(transport) == 0 && sent.empty());
    assert(v.committed.cx == 8u && v.committed.mx == 9u &&
           v.committed.mc0.peak == kBcmMaxVote && v.committed.sh0.peak == kBcmMaxVote);

    // Step 1 (0x01): ONLY MMCX/CN1/MM1 unlock.
    v.setStepMask(kStepMmcx);
    assert(v.sync(transport) == 0 && sent.size() == 1u && sent[0].kind == BatchKind::MediaLower);
    assert(v.committed.mmcx == v.cfg.mmcxDisplayIdx);
    assert(v.committed.mc0.peak == kBcmMaxVote && v.committed.cx == 8u && v.committed.mx == 9u);

    // Step 2 (0x03): MC0/SH0 unlock to 60 Hz DPU floor + quiet SH0; CX/MX/SN stay pinned!
    sent.clear();
    quiet.nowUs = 2000000ULL; // past 500 ms down-hysteresis
    v.updateDemand(quiet);
    v.setStepMask(kStepMmcx | kStepMc0Sh0);
    assert(v.sync(transport) == 0 && sent.size() == 1u && sent[0].kind == BatchKind::CoreMemory);
    assert(v.committed.mc0.peak == kMc0Display60Peak);
    assert(v.committed.sh0.peak == kSh0DisplayPeak);
    assert(v.committed.cx == 8u && v.committed.mx == 9u && v.committed.sn0.peak == kBcmMaxVote);
    assert(v.budgetSatisfies(2u, 2u, 1u));

    // Step 3 (0x07): CX + SN0(keepalive 1) + SN4(0) + CE0(0) unlock; MX still pinned!
    sent.clear();
    v.setStepMask(kStepMmcx | kStepMc0Sh0 | kStepCxSn);
    assert(v.sync(transport) == 0 && sent.size() == 2u);
    assert(sent[0].kind == BatchKind::SystemNoc && sent[1].kind == BatchKind::CoreRailsLower);
    assert(v.committed.cx == kCxIdxSvs && v.committed.mx == 9u);
    assert(v.committed.sn0.peak == 1u && v.committed.sn4.peak == 0u && v.committed.ce0.peak == 0u);
    assert(v.budgetSatisfies(2u, 2u, 1u));

    // Step 4 (0x0f): MX unlocks last.
    sent.clear();
    v.setStepMask(kStepMmcx | kStepMc0Sh0 | kStepCxSn | kStepMx);
    assert(v.sync(transport) == 0 && sent.size() == 1u && sent[0].kind == BatchKind::CoreRailsLower);
    assert(v.committed.mx == kMxIdxSvs);
    assert(v.budgetSatisfies(2u, 2u, 1u));

    // Mixed raise+lower monotonicity proof: raise CX (3->5) while lowering MX (9->6)
    // alongside MC0 lowering -> CoreRailsRaise raises CX before MC0 drops, then CoreRailsLower lowers MX after!
    v.committed.mx = 9u;
    v.committed.cx = 3u;
    v.committed.mc0 = {kBcmMaxVote, kBcmMaxVote};
    ClientVote mix{};
    mix.cx = 5u;
    mix.mx = 6u;
    v.setClientVote(Client::Uncore, mix);
    sent.clear();
    assert(v.sync(transport) == 0 && sent.size() == 3u);
    assert(sent[0].kind == BatchKind::CoreRailsRaise && sent[0].value[0] == 9u && sent[0].value[1] == 5u);
    assert(sent[1].kind == BatchKind::CoreMemory);
    assert(sent[2].kind == BatchKind::CoreRailsLower && sent[2].value[0] == 5u && sent[2].value[1] == 6u);
    assert(v.committed.cx == 5u && v.committed.mx == 6u);
    v.updateDemand(quiet);
    assert(v.sync(transport) == 0);

    // ScmPas acquire raises CX/MX BEFORE SN0/SN4/CE0/MC0/SH0!
    sent.clear();
    assert(v.acquireScmPas());
    assert(v.sync(transport) == 0 && sent.size() == 3u);
    assert(sent[0].kind == BatchKind::CoreRailsRaise);
    assert(sent[0].address[0] == v.cfg.mxAddr); // MX raised first!
    assert(v.committed.sn0.peak == kBcmMaxVote && v.committed.sn4.peak == kBcmMaxVote &&
           v.committed.ce0.peak == kBcmMaxVote);

    // ScmPas release restores stepped low rails in clock-before-voltage order!
    sent.clear();
    assert(v.releaseScmPas());
    assert(v.sync(transport) == 0 && sent.size() == 3u);
    assert(sent[2].kind == BatchKind::CoreRailsLower); // Rails lowered LAST!
    assert(v.committed.sn0.peak == 1u && v.committed.sn4.peak == 0u && v.committed.ce0.peak == 0u);

    // Fast ramp-up (0 ms) on heavy CPU burst, hysteresis hold on immediate dip (< 500 ms).
    sent.clear();
    UncoreDemand heavy = quiet;
    heavy.nowUs = 3000000ULL;
    heavy.pKHz = 2688000u;
    heavy.pBusyPermille = 850u;
    v.updateDemand(heavy);
    assert(v.uncoreTier == 3u);
    assert(v.sync(transport) == 0 && !sent.empty());
    assert(v.committed.mc0.peak == mc0PeakVote(10437000u));

    // Brief 100 ms idle dip must hold tier 3 (no oscillation).
    sent.clear();
    quiet.nowUs = 3100000ULL;
    v.updateDemand(quiet);
    assert(v.uncoreTier == 3u);
    assert(v.sync(transport) == 0 && sent.empty());

    // After 500 ms quiet, steps down cleanly.
    quiet.nowUs = 3600000ULL;
    v.updateDemand(quiet);
    assert(v.uncoreTier == 0u);
    assert(v.sync(transport) == 0 && !sent.empty());
    assert(v.committed.mc0.peak == kMc0Display60Peak);

    // Instant rollback to mask 0x00 restores full boot envelope.
    sent.clear();
    v.setStepMask(0u);
    assert(v.sync(transport) == 0 && sent.size() == 4u);
    assert(v.committed.cx == 8u && v.committed.mx == 9u &&
           v.committed.mmcx == v.cfg.mmcxTurboIdx &&
           v.committed.mc0.peak == kBcmMaxVote && v.committed.sh0.peak == kBcmMaxVote &&
           v.committed.sn0.peak == kBcmMaxVote && v.committed.sn4.peak == kBcmMaxVote &&
           v.committed.ce0.peak == kBcmMaxVote);
}

void testPartialFailureAndRecovery() {
    RscVoterCore v{};
    v.init(makeConfig(), 8u, 9u, 1u, {kBcmMaxVote, kBcmMaxVote}, {kBcmMaxVote, kBcmMaxVote},
           kAcvEnableMask, kStepAll, 60u);

    unsigned callIdx = 0;
    int rc = v.sync([&](const PlannedBatch &) -> int {
        return (++callIdx == 2u) ? -52 : 0; // Fail on second batch
    });
    assert(rc == -52);
    assert(v.faulted && v.stats.errors == 1u && v.stats.lastError == -52);
    assert(v.stats.batchesSent == 1u);
    // Budget check MUST fail closed while faulted!
    assert(!v.budgetSatisfies(2u, 2u, 1u));

    // Subsequent sync retries ONLY remaining dirty batches and clears faulted on success.
    unsigned retryCount = 0;
    rc = v.sync([&](const PlannedBatch &) -> int {
        ++retryCount;
        return 0;
    });
    assert(rc == 0 && !v.faulted && retryCount == 3u);
    assert(v.budgetSatisfies(2u, 2u, 1u));
}

void testConcurrentContention() {
    RscVoterCore v{};
    v.init(makeConfig(), 8u, 9u, 1u, {kBcmMaxVote, kBcmMaxVote}, {kBcmMaxVote, kBcmMaxVote},
           kAcvEnableMask, kStepAll, 120u);

    std::mutex mtx;
    std::atomic<uint32_t> txCount{0};
    auto sendOk = [&](const PlannedBatch &b) -> int {
        // Verify SN0/MC0/SH0 keepalive invariant on EVERY single emitted TCS batch!
        if (b.kind == BatchKind::CoreMemory) {
            assert((b.value[0] & kBcmValidBit) && (b.value[0] & kBcmMaxVote) >= kMc0Display60Peak);
            assert((b.value[1] & kBcmValidBit) && (b.value[1] & kBcmMaxVote) >= 1u);
        } else if (b.kind == BatchKind::SystemNoc) {
            assert(!(b.value[0] & kBcmCommitBit) && (b.value[0] & kBcmValidBit) &&
                   (b.value[0] & kBcmMaxVote) >= 1u);
            assert((b.value[1] & kBcmCommitBit) != 0u);
            assert((b.value[2] & kBcmCommitBit) != 0u);
        }
        txCount.fetch_add(1u, std::memory_order_relaxed);
        return 0;
    };

    std::vector<std::thread> threads;
    // 4 Iris decode/encode threads + 2 ScmPas threads + 2 Uncore/Display demand threads.
    for (int t = 0; t < 4; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 150; ++i) {
                {
                    std::lock_guard<std::mutex> g(mtx);
                    assert(v.acquireIris());
                    assert(v.sync(sendOk) == 0);
                    assert(v.committed.mmcx == v.cfg.mmcxTurboIdx);
                }
                {
                    std::lock_guard<std::mutex> g(mtx);
                    assert(v.releaseIris());
                    assert(v.sync(sendOk) == 0);
                }
            }
        });
    }
    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&]() {
            for (int i = 0; i < 150; ++i) {
                {
                    std::lock_guard<std::mutex> g(mtx);
                    assert(v.acquireScmPas());
                    assert(v.sync(sendOk) == 0);
                    assert(v.committed.sn0.peak == kBcmMaxVote);
                    assert(v.committed.sn4.peak == kBcmMaxVote);
                }
                {
                    std::lock_guard<std::mutex> g(mtx);
                    assert(v.releaseScmPas());
                    assert(v.sync(sendOk) == 0);
                }
            }
        });
    }
    for (int t = 0; t < 2; ++t) {
        threads.emplace_back([&, t]() {
            for (int i = 0; i < 150; ++i) {
                std::lock_guard<std::mutex> g(mtx);
                UncoreDemand d{};
                d.nowUs = uint64_t(i + 1) * 600000ULL;
                d.panelHz = (i & 1) ? 60u : 120u;
                d.perfValid = true;
                d.pKHz = (i & 2) ? 2500000u : 825600u;
                d.l3KHz = (i & 2) ? 1689600u : 960000u;
                d.pBusyPermille = (i & 2) ? 750u : 20u;
                d.gpuLevel = (t == 0 && (i & 4)) ? 5u : 1u;
                d.gpuIfpcActive = true;
                d.gpuOobHeld = (d.gpuLevel > 1u);
                v.updateDemand(d);
                assert(v.sync(sendOk) == 0);
            }
        });
    }
    for (auto &th : threads) th.join();

    assert(v.irisRefCount == 0u);
    assert(v.scmPasRefCount == 0u);
    assert(v.stats.irisAcquires == 600u && v.stats.irisReleases == 600u);
    assert(v.stats.pasAcquires == 300u && v.stats.pasReleases == 300u);
    assert(v.stats.errors == 0u && !v.faulted);
    assert(v.committed.mmcx == v.cfg.mmcxDisplayIdx);
    assert(v.committed.sn0.peak >= 1u && v.committed.sn4.peak == 0u && v.committed.ce0.peak == 0u);
    assert(txCount.load() > 0u);
}

void testOrphanGdscPolicy() {
    using namespace gaokun::gdsc;
    // Verify forbidden display/video/USB GDSCs are explicitly blocked.
    assert(isForbiddenGccOffset(0x7d050u));
    assert(isForbiddenGccOffset(0x7d058u));
    assert(isForbiddenGccOffset(0x7d054u));
    assert(isForbiddenGccOffset(0x7d06cu));
    assert(isForbiddenGccOffset(0xab004u));
    assert(!isForbiddenGccOffset(0x75004u));
    assert(!isForbiddenGccOffset(0x77004u));
    assert(!isForbiddenGccOffset(0xaa004u));
    assert(!isForbiddenGccOffset(0xba004u));

    const auto &c = kCandidates[0]; // ufs_card

    // 1. Read-only probe on powered-on unused GDSC -> zero writes, PoweredUnused.
    unsigned writes = 0;
    uint32_t cbcr = kCbcrClkOffBit; // halted, unvoted
    uint32_t gdscr = kGdscPwrOnBit;
    auto r1 = processCandidate(
        c, false,
        [&](uint32_t off) { return off == c.cbcrOff ? cbcr : gdscr; },
        [&](uint32_t, uint32_t) { ++writes; },
        [](unsigned) {});
    assert(r1.status == Status::PoweredUnused && writes == 0u);

    // 2. Collapse on powered-on unused GDSC -> writes SW_COLLAPSE, clears PWR_ON on poll 3.
    unsigned polls = 0;
    writes = 0;
    uint32_t writtenVal = 0;
    auto r2 = processCandidate(
        c, true,
        [&](uint32_t off) {
            if (off == c.cbcrOff) return cbcr;
            if (writes && ++polls >= 3u) return (gdscr | kGdscSwCollapseBit) & ~kGdscPwrOnBit;
            return gdscr;
        },
        [&](uint32_t off, uint32_t val) {
            assert(off == c.gdscrOff);
            writtenVal = val;
            ++writes;
        },
        [](unsigned) {});
    assert(r2.status == Status::Collapsed && writes == 1u &&
           writtenVal == (kGdscPwrOnBit | kGdscSwCollapseBit) && r2.pollCount == 3u &&
           (r2.finalGdscr & kGdscPwrOnBit) == 0u);

    // 3. Branch clock voted active -> MUST refuse collapse (0 writes).
    writes = 0;
    cbcr = kCbcrEnableBit; // clock running
    auto r3 = processCandidate(
        c, true,
        [&](uint32_t off) { return off == c.cbcrOff ? cbcr : gdscr; },
        [&](uint32_t, uint32_t) { ++writes; },
        [](unsigned) {});
    assert(r3.status == Status::SkippedClockActive && writes == 0u);

    // 4. HW_CONTROL=1 -> MUST refuse collapse (0 writes).
    writes = 0;
    cbcr = kCbcrClkOffBit;
    gdscr = kGdscPwrOnBit | kGdscHwControlBit;
    auto r4 = processCandidate(
        c, true,
        [&](uint32_t off) { return off == c.cbcrOff ? cbcr : gdscr; },
        [&](uint32_t, uint32_t) { ++writes; },
        [](unsigned) {});
    assert(r4.status == Status::SkippedHwCtrl && writes == 0u);

    // 5. Already off -> 0 writes.
    writes = 0;
    gdscr = kGdscSwCollapseBit;
    auto r5 = processCandidate(
        c, true,
        [&](uint32_t off) { return off == c.cbcrOff ? cbcr : gdscr; },
        [&](uint32_t, uint32_t) { ++writes; },
        [](unsigned) {});
    assert(r5.status == Status::AlreadyOff && writes == 0u);

    // 6. Collapse timeout bounded at kCollapsePollLimit.
    writes = 0;
    gdscr = kGdscPwrOnBit;
    auto r6 = processCandidate(
        c, true,
        [&](uint32_t off) { return off == c.cbcrOff ? cbcr : gdscr; },
        [&](uint32_t, uint32_t) { ++writes; },
        [](unsigned) {});
    assert(r6.status == Status::CollapseTimeout && writes == 1u &&
           r6.pollCount == kCollapsePollLimit);

    // 7. 0xffffffff bus read -> IoError, 0 writes.
    writes = 0;
    auto r7 = processCandidate(
        c, true,
        [&](uint32_t) { return UINT32_MAX; },
        [&](uint32_t, uint32_t) { ++writes; },
        [](unsigned) {});
    assert(r7.status == Status::IoError && writes == 0u);
}

void testPanelHzUpshiftFailureRollbackAndRetry() {
    RscVoterCore v;
    v.init(makeConfig(), 8u, 9u, 2u, {kBcmMaxVote, kBcmMaxVote},
           {kBcmMaxVote, kBcmMaxVote}, kAcvEnableMask, kStepAll, 60u);
    UncoreDemand quiet{};
    quiet.panelHz = 60u;
    quiet.perfValid = true;
    quiet.eKHz = 300000u;
    quiet.pKHz = 825600u;
    quiet.l3KHz = 960000u;
    quiet.gpuLevel = 1u;
    quiet.gpuIfpcActive = true;
    quiet.gpuOobHeld = false;
    v.updateDemand(quiet);
    assert(v.sync([](const PlannedBatch &) { return 0; }) == 0);
    assert(v.lastPanelHz == 60u && !v.panelSwitchPin120 &&
           v.committed.mc0.avg == kMc0Display60Avg && v.committed.mc0.peak == kMc0Display60Peak);

    // Inject -60 on 60->120 Hz upshift -> roll back pin & lastPanelHz while retaining faulted=true.
    const uint32_t prevHz = v.lastPanelHz;
    const bool prevPin = v.panelSwitchPin120;
    v.notifyPanelHz(120u);
    assert(v.panelSwitchPin120 && v.lastPanelHz == 120u);
    const int rc = v.sync([](const PlannedBatch &) { return -60; });
    assert(rc == -60 && v.faulted && v.stats.lastError == -60);
    v.panelSwitchPin120 = (prevHz == 120u) ? prevPin : false;
    v.refreshDisplay(prevHz);
    assert(!v.panelSwitchPin120 && v.lastPanelHz == 60u);
    assert(v.committed.mc0.avg == kMc0Display60Avg && v.committed.mc0.peak == kMc0Display60Peak);
    assert(!v.budgetSatisfies(0u, 0u, 1u)); // faulted -> fail closed

    // Subsequent clean 120 Hz retry succeeds, clears fault, and commits 469/5580.
    v.notifyPanelHz(120u);
    assert(v.sync([](const PlannedBatch &) { return 0; }) == 0);
    assert(!v.faulted && v.lastPanelHz == 120u && v.panelSwitchPin120);
    assert(v.committed.mc0.avg == kMc0Display120Avg && v.committed.mc0.peak == kMc0Display120Peak);
    assert(v.budgetSatisfies(0u, 0u, 1u));
}

} // namespace

int main() {
    testKeepaliveAndDisplayFloor();
    testAllSixClientsMaxAggregation();
    testIrisConcurrentRefcountAndOrdering();
    testSteppedRailUnlockAndDemandCoupling();
    testPartialFailureAndRecovery();
    testConcurrentContention();
    testOrphanGdscPolicy();
    testPanelHzUpshiftFailureRollbackAndRetry();
    printf("PASS gaokun_rsc_voter_host\n");
    return 0;
}
