// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline ASan/UBSan host tests for A690 BoImport/BoAlloc contiguous segment
// stepping and BoMap cacheBlocker()==0 exclusive-map promotion.
#include "../gpu/native/GaokunVmFastpath.h"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <vector>

namespace {

struct Span {
    size_t offset;
    uint64_t physical;
    size_t bytes;
};

struct VmRange {
    uint64_t iova;
    uint64_t physical;
    size_t bytes;
    unsigned cls;
    bool fixed;
};

// Reference 4 KiB-stepping algorithm (original NativeAdrenoMemory loop).
bool reference4k(const std::vector<std::pair<uint64_t, uint64_t>> &segs,
                 size_t bytes, uint64_t limit, std::vector<Span> &out) {
    out.clear();
    // Flatten segments into 4K pages + segment remaining length.
    size_t segIdx = 0;
    uint64_t segPos = 0;
    for (size_t offset = 0; offset < bytes; offset += 4096) {
        while (segIdx < segs.size() && segPos >= segs[segIdx].second) {
            segPos -= segs[segIdx].second;
            ++segIdx;
        }
        if (segIdx >= segs.size()) return false;
        const uint64_t pa = segs[segIdx].first + segPos;
        const uint64_t rem = segs[segIdx].second - segPos;
        if (!pa || (pa & 4095u) || rem < 4096u || pa >= limit || 4096u > limit - pa)
            return false;
        if (!out.empty() && pa == out.back().physical + out.back().bytes)
            out.back().bytes += 4096;
        else
            out.push_back({offset, pa, 4096});
        segPos += 4096;
    }
    return true;
}

// Fast segment-stepping algorithm using gkvm::stepSegment + gkvm::appendSpan.
bool fastSegmentWalk(const std::vector<std::pair<uint64_t, uint64_t>> &segs,
                     size_t bytes, uint64_t limit, std::vector<Span> &out,
                     unsigned &calls) {
    out.assign(bytes / 4096, {});
    size_t count = 0;
    calls = 0;
    size_t segIdx = 0;
    uint64_t segPos = 0;
    for (size_t offset = 0; offset < bytes;) {
        while (segIdx < segs.size() && segPos >= segs[segIdx].second) {
            segPos -= segs[segIdx].second;
            ++segIdx;
        }
        if (segIdx >= segs.size()) return false;
        ++calls;
        const uint64_t pa = segs[segIdx].first + segPos;
        const uint64_t rem = segs[segIdx].second - segPos;
        size_t step = 0;
        if (!gkvm::stepSegment(offset, bytes, pa, rem, limit, step))
            return false;
        if (!gkvm::appendSpan(out.data(), count, out.size(), offset, pa, step))
            return false;
        offset += step;
        segPos += step;
    }
    out.resize(count);
    return true;
}

bool rangesOverlap(uint64_t a, uint64_t ab, uint64_t b, uint64_t bb) {
    return a < b + bb && b < a + ab;
}

// Mirror NativeAdrenoVm::cacheBlocker() semantics for an imported BO against
// all live ranges (lower + upper, all classes, owned + imported + fixed).
uint32_t mockCacheBlocker(const std::vector<Span> &spans,
                          const std::vector<VmRange> &liveRanges,
                          bool hasCacheOrder, size_t maxOrderCount) {
    if (!hasCacheOrder || spans.empty() || spans.size() > maxOrderCount)
        return UINT32_MAX;
    if (liveRanges.empty()) return 0u;
    for (size_t i = 0; i < liveRanges.size(); ++i) {
        const auto &r = liveRanges[i];
        for (const auto &s : spans) {
            if (rangesOverlap(s.physical, s.bytes, r.physical, r.bytes))
                return r.fixed ? UINT32_MAX : uint32_t(i + 1u);
        }
    }
    return 0u;
}

bool hasConflictingAlias(const std::vector<Span> &spans, unsigned myCls,
                         const std::vector<VmRange> &liveRanges) {
    for (const auto &r : liveRanges) {
        if (r.cls == myCls) continue;
        for (const auto &s : spans) {
            if (rangesOverlap(s.physical, s.bytes, r.physical, r.bytes))
                return true;
        }
    }
    return false;
}

void testSegmentEdgeCases() {
    size_t step = 999;
    constexpr uint64_t limit = uint64_t(1) << 36;

    // Exact 16 KiB page inside 64 KiB import
    assert(gkvm::stepSegment(0, 65536, 0x100000000ULL, 16384, limit, step));
    assert(step == 16384);

    // Oversized length clamped to bytes - offset (e.g. hostBytes(4096) == 16384)
    assert(gkvm::stepSegment(0, 4096, 0x100000000ULL, 16384, limit, step));
    assert(step == 4096);

    // Non-4K-multiple length rounded down to 4K multiple
    assert(gkvm::stepSegment(0, 65536, 0x100000000ULL, 12287, limit, step));
    assert(step == 8192);
    assert(gkvm::stepSegment(0, 65536, 0x100000000ULL, 4097, limit, step));
    assert(step == 4096);

    // Rejections
    assert(!gkvm::stepSegment(0, 4096, 0, 4096, limit, step));                // null PA
    assert(!gkvm::stepSegment(0, 4096, 0x100000001ULL, 4096, limit, step));   // unaligned PA
    assert(!gkvm::stepSegment(0, 4096, 0x100000000ULL, 4095, limit, step));   // short length
    assert(!gkvm::stepSegment(0, 4096, limit, 4096, limit, step));            // at limit
    assert(!gkvm::stepSegment(0, 8192, limit - 4096, 8192, limit, step));     // crosses limit
    assert(gkvm::stepSegment(0, 8192, limit - 4096, 4096, limit, step));      // exact top page OK
    assert(step == 4096);
    assert(!gkvm::stepSegment(4096, 4096, 0x100000000ULL, 4096, limit, step));// offset == bytes
    assert(!gkvm::stepSegment(0, 0, 0x100000000ULL, 4096, limit, step));      // zero bytes
    assert(!gkvm::stepSegment(0, 4096, UINT64_MAX - 4095, 4096, limit, step));// overflow guard
    assert(!gkvm::stepSegment(0, 4096, 0x100000000ULL, UINT64_MAX, limit, step) ||
           step == 4096); // clamped to left before masking -> valid 4096
    assert(step == 4096);

    // appendSpan capacity and non-adjacent offset guard
    Span arr[2]{};
    size_t cnt = 0;
    assert(gkvm::appendSpan(arr, cnt, 2, 0, 0x80000000ULL, 16384));
    assert(cnt == 1 && arr[0].bytes == 16384);
    // Coalesce adjacent physical + logical offset
    assert(gkvm::appendSpan(arr, cnt, 2, 16384, 0x80004000ULL, 16384));
    assert(cnt == 1 && arr[0].bytes == 32768);
    // Discontiguous physical starts a new span
    assert(gkvm::appendSpan(arr, cnt, 2, 32768, 0x90000000ULL, 4096));
    assert(cnt == 2);
    // Exceeding capacity fails cleanly
    assert(!gkvm::appendSpan(arr, cnt, 2, 36864, 0xa0000000ULL, 4096));
    assert(!gkvm::appendSpan(static_cast<Span *>(nullptr), cnt, 2, 0, 0x80000000ULL, 4096));
}

void testRandomizedEquivalence() {
    uint64_t rng = 0x9e3779b97f4a7c15ULL;
    auto next = [&]() {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    };
    constexpr uint64_t limit = uint64_t(1) << 36;
    uint64_t total4kCalls = 0, totalFastCalls = 0;

    for (unsigned trial = 0; trial < 500; ++trial) {
        const size_t totalPages = 1 + (next() % 128); // 4 KiB .. 512 KiB
        const size_t totalBytes = totalPages * 4096;
        std::vector<std::pair<uint64_t, uint64_t>> segs;
        size_t covered = 0;
        uint64_t cursor = 0x80000000ULL + ((next() & 0xffffu) << 12);
        while (covered < totalBytes) {
            const size_t leftPages = (totalBytes - covered) / 4096;
            const size_t runChoice[] = {1, 4, 4, 4, 16, 32, 64};
            size_t pages = std::min(leftPages, runChoice[next() % 7]);
            // Occasionally split an adjacent run into two separate segments
            // or jump to a discontiguous physical address.
            if (next() % 3 != 0)
                cursor += (1 + (next() % 16)) * 16384ULL;
            // Occasionally add extra descriptor tail past totalBytes on final segment.
            uint64_t segLen = uint64_t(pages) * 4096;
            if (covered + segLen == totalBytes && (next() % 4 == 0))
                segLen += 12288;
            segs.push_back({cursor, segLen});
            cursor += uint64_t(pages) * 4096;
            covered += pages * 4096;
        }
        std::vector<Span> ref, fast;
        unsigned calls = 0;
        const bool okRef = reference4k(segs, totalBytes, limit, ref);
        const bool okFast = fastSegmentWalk(segs, totalBytes, limit, fast, calls);
        assert(okRef && okFast);
        assert(ref.size() == fast.size());
        for (size_t i = 0; i < ref.size(); ++i) {
            assert(ref[i].offset == fast[i].offset);
            assert(ref[i].physical == fast[i].physical);
            assert(ref[i].bytes == fast[i].bytes);
        }
        total4kCalls += totalPages;
        totalFastCalls += calls;
    }
    assert(totalFastCalls < total4kCalls / 3);

    // Mid-segment limit crossing must fail in BOTH reference and fast path.
    std::vector<std::pair<uint64_t, uint64_t>> oob = {{limit - 8192, 16384}};
    std::vector<Span> ref, fast;
    unsigned calls = 0;
    assert(!reference4k(oob, 16384, limit, ref));
    assert(!fastSegmentWalk(oob, 16384, limit, fast, calls));
}

void testExclusivePromotionContract() {
    // Direct truth-table checks
    static_assert(gkvm::promoteExclusive(true, false, false, UINT32_MAX));
    static_assert(gkvm::promoteExclusive(true, true, true, 7u));
    static_assert(gkvm::promoteExclusive(false, true, true, 0u));
    static_assert(!gkvm::promoteExclusive(false, true, true, 1u));
    static_assert(!gkvm::promoteExclusive(false, true, true, UINT32_MAX));
    static_assert(!gkvm::promoteExclusive(false, false, true, 0u));
    static_assert(!gkvm::promoteExclusive(false, true, false, 0u));

    // Realistic multi-class WindowServer VM: RW scanout (cls 6), RO NoCopy (cls 4),
    // fixed CP/scanout range (upper region, cls 14).
    const std::vector<VmRange> live = {
        {0x20000000ULL, 0x100000000ULL, 0x1000000, 6, false}, // RW import
        {0x21000000ULL, 0x102000000ULL, 0x0040000, 4, false}, // RO import
        {0x22000000ULL, 0x104000000ULL, 0x0010000, 6, false}, // owned BO
        {0xfffff0000000ULL, 0x090000000ULL, 0x0020000, 14, true}, // fixed upper CP
    };

    // 1. Disjoint imported IOSurface -> baseExclusive=false (multi-class VM),
    //    cacheBlocker==0 -> safely promotes to exclusive!
    const std::vector<Span> disjoint = {
        {0, 0x110000000ULL, 0x40000},
        {0x40000, 0x112000000ULL, 0x40000},
    };
    const uint32_t bDisjoint = mockCacheBlocker(disjoint, live, true, 65536);
    assert(bDisjoint == 0u);
    assert(gkvm::promoteExclusive(false, true, true, bDisjoint));
    assert(!hasConflictingAlias(disjoint, 4, live));
    assert(!hasConflictingAlias(disjoint, 6, live));

    // 2. Alias against different-class peer -> blocker != 0 -> MUST NOT promote;
    //    fallback preflight catches the conflicting alias.
    const std::vector<Span> diffAlias = {{0, 0x100010000ULL, 0x10000}};
    const uint32_t bDiff = mockCacheBlocker(diffAlias, live, true, 65536);
    assert(bDiff == 1u);
    assert(!gkvm::promoteExclusive(false, true, true, bDiff));
    assert(hasConflictingAlias(diffAlias, 4, live));

    // 3. Alias against same-class peer -> blocker != 0 -> does NOT promote
    //    (conservative fallback to preflight + UpdateContextBatch allows same class).
    assert(!hasConflictingAlias(diffAlias, 6, live));
    assert(!gkvm::promoteExclusive(false, true, true, bDiff));

    // 4. Alias against fixed upper CP/scanout range -> blocker == UINT32_MAX -> MUST NOT promote.
    const std::vector<Span> fixedAlias = {{0, 0x090004000ULL, 0x4000}};
    const uint32_t bFixed = mockCacheBlocker(fixedAlias, live, true, 65536);
    assert(bFixed == UINT32_MAX);
    assert(!gkvm::promoteExclusive(false, true, true, bFixed));
    assert(hasConflictingAlias(fixedAlias, 6, live));

    // 5. Missing cacheOrder_ or span count > cacheOrderCount -> MUST NOT promote.
    assert(mockCacheBlocker(disjoint, live, false, 65536) == UINT32_MAX);
    assert(!gkvm::promoteExclusive(false, false, true, 0u));
    const uint32_t bOverflow = mockCacheBlocker(disjoint, live, true, 1);
    assert(bOverflow == UINT32_MAX);
    assert(!gkvm::promoteExclusive(false, true, true, bOverflow));

    // 6. Empty VM -> blocker == 0 -> promotes safely.
    assert(mockCacheBlocker(disjoint, {}, true, 65536) == 0u);
    assert(gkvm::promoteExclusive(false, true, true, 0u));
}

} // namespace

int main() {
    testSegmentEdgeCases();
    testRandomizedEquivalence();
    testExclusivePromotionContract();
    std::puts("PASS gaokun_vm_fastpath_host");
    return 0;
}
