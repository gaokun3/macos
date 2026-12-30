// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline ASan/UBSan host tests for R4-b:
//   - GaokunPresentProof Stream::regular() narrowed NewHandle veto (scanout target ring)
//   - Non-scanout child IOSurface NewHandle churn during live resize preserves GK_POST grants
//   - Unseen/recreated scanout target, >4-buffer thrash, RingGap, and ineligible frames still veto
//   - gk-post-resize=0 (target=0) preserves exact legacy global watermark behavior
#include "../gpu/native/GaokunPresentProof.h"
#include "../gpu/native/GaokunCache.h"
#include <cassert>
#include <cstdint>
#include <cstdio>

namespace {

void testResizeChildNewHandleDoesNotVetoScanout() {
    using namespace gkproof;
    constexpr uint64_t kScan0 = 1001u, kScan1 = 1002u;
    Stream targetStream{};
    Stream legacyStream{};

    uint64_t now = 1000000u;
    uint64_t fence = 10u;
    uint64_t nextHandle = 5000u;
    unsigned targetGrants = 0;
    unsigned legacyGrants = 0;

    // 20 frames of live resize (finder_like): WS alternates {kScan0, kScan1}
    // with producer advancing +2/frame while child IOSurface creation bumps
    // vm.nextHandle() by +6 every single frame!
    for (unsigned f = 0; f < 20u; ++f) {
        const uint64_t scan = (f & 1u) ? kScan1 : kScan0;
        nextHandle += 6u;
        const bool tOk = targetStream.regular(now, fence, nextHandle, true, scan);
        const bool lOk = legacyStream.regular(now, fence, nextHandle, true, 0u);
        if (tOk) ++targetGrants;
        if (lOk) ++legacyGrants;
        now += 35000u; // 35 ms/frame (~28 FPS resize; 4 frames = 140 ms >= 125 ms cooldown)
        fence += 2u;
    }
    // Legacy watermark never grants once during continuous child IOSurface creation.
    assert(legacyGrants == 0u);
    // Target-scoped mode learns kScan0 (f=0), kScan1 (f=1), then proves 4 steady frames
    // (f=2,3,4,5) and grants continuously on f=5..19 (15/20 frames)!
    assert(targetGrants == 15u);

    // Triple-buffered scanout {H0, H1, H2} also stabilizes and grants under +6/frame churn.
    Stream triple{};
    const uint64_t ring3[3] = {2001u, 2002u, 2003u};
    unsigned tripleGrants = 0;
    now = 2000000u; fence = 100u; nextHandle = 8000u;
    for (unsigned f = 0; f < 20u; ++f) {
        nextHandle += 6u;
        if (triple.regular(now, fence, nextHandle, true, ring3[f % 3u])) ++tripleGrants;
        now += 35000u;
        fence += 2u;
    }
    // Learns H0(f=0), H1(f=1), H2(f=2), proves 4 steady frames (f=3,4,5,6), grants f=6..19 (14).
    assert(tripleGrants == 14u);
}

void testScanoutRecreationAndThrashVeto() {
    using namespace gkproof;
    constexpr uint64_t kScan0 = 3001u, kScan1 = 3002u, kScanNew = 3099u;
    Stream s{};
    uint64_t now = 1000000u, fence = 10u, next = 4000u;

    // Warm up to steady state on {kScan0, kScan1}.
    bool granted = false;
    for (unsigned f = 0; f < 8u; ++f) {
        next += 4u;
        granted = s.regular(now, fence, next, true, (f & 1u) ? kScan1 : kScan0);
        now += 35000u;
        fence += 2u;
    }
    assert(granted);
    assert(s.hasTarget(kScan0) && s.hasTarget(kScan1) && !s.hasTarget(kScanNew));

    // Swapchain recreates scanout target to unseen kScanNew -> MUST veto immediately!
    assert(!s.regular(now, fence, ++next, true, kScanNew));
    assert(s.hasTarget(kScanNew));
    assert(s.run == 0u);
    now += 35000u; fence += 2u;

    // Must complete full 4-frame + >=125 ms re-proof before granting again!
    for (unsigned r = 0; r < 3u; ++r) {
        assert(!s.regular(now, fence, ++next, true, (r & 1u) ? kScanNew : kScan0));
        now += 35000u; fence += 2u;
    }
    assert(s.regular(now, fence, ++next, true, kScan0));

    // Rotating across 5 distinct scanout handles (> targetCap=4) NEVER grants!
    Stream thrash{};
    now = 5000000u; fence = 10u; next = 9000u;
    for (unsigned f = 0; f < 30u; ++f) {
        const uint64_t h = 4000u + (f % 5u);
        assert(!thrash.regular(now, fence, ++next, true, h));
        now += 40000u;
        fence += 2u;
    }
}

void testRingGapAndIneligibleVetoPreserved() {
    using namespace gkproof;
    constexpr uint64_t kScan0 = 5001u, kScan1 = 5002u, kUnverified = 5999u;
    Stream s{};
    uint64_t now = 1000000u, fence = 10u, next = 6000u;

    // Warm up to steady state.
    bool steady = false;
    for (unsigned f = 0; f < 8u; ++f) {
        steady = s.regular(now, fence, ++next, true, (f & 1u) ? kScan1 : kScan0);
        now += 35000u; fence += 2u;
    }
    assert(steady);

    // Foreign per-process GPU submit inserts a RingGap (+3 instead of +2) -> MUST veto!
    fence += 1u; // total delta = +3 from previous
    assert(!s.regular(now, fence, ++next, true, kScan0));
    assert(s.run == 0u);
    now += 35000u; fence += 2u;
    // Needs 4 clean gap-free frames (>=125 ms) to recover.
    for (unsigned r = 0; r < 3u; ++r) {
        assert(!s.regular(now, fence, ++next, true, (r & 1u) ? kScan0 : kScan1));
        now += 35000u; fence += 2u;
    }
    assert(s.regular(now, fence, ++next, true, kScan1));
    now += 35000u; fence += 2u;

    // Ineligible frame (e.g. failed panelMapping / recovery.permits) MUST veto and NEVER
    // add an unverified handle to targets[].
    assert(!s.regular(now, fence, ++next, false, kUnverified));
    assert(!s.hasTarget(kUnverified));
    assert(s.last == 0u && s.run == 0u);

    // Corrupt >UINT32_MAX fence MUST veto and NEVER record target.
    now += 35000u;
    assert(!s.regular(now, uint64_t(UINT32_MAX) + 1u, ++next, true, kUnverified));
    assert(!s.hasTarget(kUnverified));
}

void testQualifyIntegrationWithTargetStream() {
    using namespace gkproof;
    constexpr uint64_t kVa0 = frameBase;
    constexpr uint64_t kVa1 = frameBase + bytes;
    constexpr uint64_t kH0 = 7001u, kH1 = 7002u;

    gkcache::Manifest manifest{};
    gkcache::Plan plan{};
    manifest.flags = 3u;
    manifest.count = 2u;
    // Entry 0: child IOSurface (read-only, 4 MiB)
    manifest.entries[0] = {1u, 0u, 0x40000000u | 1024u};
    // Entry 1: scanout target (write, full 32 MiB = bytes/4096 pages)
    manifest.entries[1] = {2u, 0u, 0x80000000u | uint32_t(bytes / 4096u)};
    plan.count = 2u;
    plan.handles[0] = 9000u;

    Stream s{};
    uint64_t now = 1000000u, fence = 20u, next = 9000u;
    unsigned grants = 0;
    for (unsigned f = 0; f < 10u; ++f) {
        const uint64_t h = (f & 1u) ? kH1 : kH0;
        const uint64_t va = (f & 1u) ? kVa1 : kVa0;
        manifest.sequence = f + 1u;
        plan.handles[0] = ++next; // brand-new child IOSurface handle every frame!
        plan.handles[1] = h;
        uint64_t selected = 0;
        const Result why = qualify({fence, va}, fence, fence, f + 1u, manifest, plan,
            [&](uint64_t candH, uint64_t candVa) {
                if (candH == h && candVa == va) {
                    selected = candH;
                    return true;
                }
                return false;
            });
        assert(why == Eligible && selected == h);
        if (s.regular(now, fence, next, why == Eligible, selected)) ++grants;
        now += 35000u;
        fence += 2u;
    }
    assert(grants == 5u); // learns H0(0), H1(1), proves 2,3,4,5 -> grants 5..9 (5 frames)

    // Legacy 4-argument call (gk-post-resize=0) preserves exact global watermark behavior.
    Stream legacy{};
    now = 1000000u;
    for (unsigned i = 0; i < 4; ++i)
        assert(!legacy.regular(now + i * 35000u, 10 + 2 * i, 99u, true));
    assert(legacy.regular(now + 4 * 35000u, 18u, 99u, true));
    assert(!legacy.regular(now + 5 * 35000u, 20u, 100u, true));
}

} // namespace

int main() {
    testResizeChildNewHandleDoesNotVetoScanout();
    testScanoutRecreationAndThrashVeto();
    testRingGapAndIneligibleVetoPreserved();
    testQualifyIntegrationWithTargetStream();
    std::puts("PASS gaokun_present_proof_host");
    return 0;
}
