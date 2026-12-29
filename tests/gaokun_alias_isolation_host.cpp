// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline ASan/UBSan host tests for A690 per-mapping physical alias isolation.
// Exercises gkcache::recordAlias, gkcache::retireAliases, and the bitmask
// invariants against a brute-force O(N^2) physical-span oracle on every step.
#include "../gpu/native/GaokunCache.h"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace gkcache {
Counters stats{};
Counters wcAudit{};
bool rotationReads(const void *, uint64_t) { return false; }
} // namespace gkcache

namespace {

struct Span {
    uint64_t physical;
    size_t bytes;
};

struct Memory {
    std::vector<Span> spans;
    bool isImported = true;
    bool isReadOnly = false;
    bool isQuarantined = false;
    bool isWriteCombined = false;
    unsigned refs = 1;
    size_t totalBytes = 0;

    bool imported() const { return isImported; }
    bool readOnly() const { return isReadOnly; }
    bool quarantined() const { return isQuarantined; }
    bool writeCombined() const { return isWriteCombined; }
    size_t bytes() const { return totalBytes; }
    size_t spanCount() const { return spans.size(); }
    unsigned deviceReferences() const { return refs; }
};

struct Mapping {
    Memory *memory = nullptr;
    uint64_t handle = 0;
    uint64_t iova = 0;
    size_t spans = 0;
    size_t mapped_spans = 0;
    unsigned permissions = 3;
    unsigned writeback = 0;
    unsigned shareability = 2;
    unsigned jobs = 0;
    bool coherent = false;
};

static bool spansOverlap(uint64_t a, size_t ab, uint64_t b, size_t bb) {
    return a < b + bb && b < a + ab;
}

static bool memOverlaps(const Memory &a, const Memory &b) {
    for (const auto &sa : a.spans)
        for (const auto &sb : b.spans)
            if (spansOverlap(sa.physical, sa.bytes, sb.physical, sb.bytes))
                return true;
    return false;
}

struct MockVm {
    static constexpr size_t kMaxObjects = 128;
    static constexpr size_t kAliasWords = (kMaxObjects + 31u) / 32u;
    static constexpr size_t kMaxOrderCount = 8; // small to exercise overflow

    Mapping mappings[kMaxObjects]{};
    uint32_t blockers[kMaxObjects]{};
    uint32_t aliased[kAliasWords]{};
    std::vector<Span> fixedRanges;
    unsigned cacheAliases = 0;
    unsigned cacheOverflow = 0;
    size_t high = 0;
    uint64_t nextHandle = 1;

    bool cacheScopedReady() const { return cacheOverflow == 0; }
    bool cacheIsolated() const { return cacheScopedReady() && cacheAliases == 0; }
    bool mappingIsolated(size_t slot) const {
        return cacheScopedReady() && slot < high && mappings[slot].memory != nullptr &&
               !gkcache::aliasBit(aliased, slot);
    }

    // Exact semantic mirror of NativeAdrenoVm::cacheBlocker(memory, self, markAliased).
    uint32_t cacheBlocker(const Memory *memory, const Mapping *self = nullptr,
                          uint32_t *markAliased = nullptr) const {
        const size_t n = memory->spanCount();
        if (!n || n > kMaxOrderCount) return UINT32_MAX;
        uint32_t first = 0;
        if (memory->imported()) {
            // Check fixed CP / scanout ranges first (no removable owner -> UINT32_MAX).
            for (const auto &fr : fixedRanges) {
                for (const auto &s : memory->spans) {
                    if (spansOverlap(s.physical, s.bytes, fr.physical, fr.bytes))
                        return UINT32_MAX;
                }
            }
            for (size_t i = 0; i < high; ++i) {
                if (!mappings[i].memory) continue;
                if (self && &mappings[i] == self) continue;
                if (!memOverlaps(*memory, *mappings[i].memory)) continue;
                if (!markAliased) return uint32_t(i) + 1u;
                gkcache::setAliasBit(markAliased, i);
                if (!first) first = uint32_t(i) + 1u;
            }
        } else {
            // Owned-to-owned pairs always get whole-object maintenance.
            for (size_t i = 0; i < high; ++i) {
                const auto *peer = mappings[i].memory;
                if (!peer || !peer->imported()) continue;
                if (self && &mappings[i] == self) continue;
                if (!memOverlaps(*memory, *peer)) continue;
                if (!markAliased) return uint32_t(i) + 1u;
                gkcache::setAliasBit(markAliased, i);
                if (!first) first = uint32_t(i) + 1u;
            }
        }
        return first;
    }

    // Map into lowest free slot; if simulateFail is true, runs pre-map cacheBlocker
    // and aborts before commit (must leave alias state untouched).
    size_t map(Memory *mem, bool simulateFail = false) {
        uint32_t blocker = cacheBlocker(mem);
        if (simulateFail) return kMaxObjects;
        size_t slot = kMaxObjects;
        for (size_t i = 0; i < kMaxObjects; ++i) {
            if (!mappings[i].memory) {
                slot = i;
                break;
            }
        }
        assert(slot < kMaxObjects);
        if (high < slot + 1) high = slot + 1;
        mappings[slot].memory = mem;
        mappings[slot].handle = nextHandle++;
        mappings[slot].iova = 0x20000000ULL + slot * 0x2000000ULL;
        mappings[slot].spans = mem->spanCount();
        mappings[slot].mapped_spans = mem->spanCount();
        if (blocker && blocker != UINT32_MAX)
            blocker = cacheBlocker(mem, &mappings[slot], aliased);
        gkcache::recordAlias(blockers, aliased, cacheAliases, cacheOverflow, slot, blocker);
        return slot;
    }

    void unmap(size_t slot) {
        assert(slot < kMaxObjects && mappings[slot].memory != nullptr);
        mappings[slot] = {};
        if (cacheAliases || gkcache::aliasBit(aliased, slot)) {
            gkcache::retireAliases(blockers, aliased, cacheAliases, cacheOverflow,
                slot, mappings, high, kMaxObjects,
                [this](const Mapping &m, uint32_t *mark) {
                    return cacheBlocker(m.memory, &m, mark);
                });
        }
        while (high && !mappings[high - 1].memory) --high;
    }

    // Brute-force O(N^2) ground-truth oracle checking every invariant.
    void verifyAgainstOracle() const {
        unsigned expectedNonZeroBlockers = 0;
        unsigned expectedOverflowBlockers = 0;
        bool oracleAnyOverflow = false;
        for (size_t i = 0; i < kMaxObjects; ++i) {
            if (!mappings[i].memory) {
                assert(blockers[i] == 0);
                assert(!gkcache::aliasBit(aliased, i));
                continue;
            }
            if (blockers[i] != 0) ++expectedNonZeroBlockers;
            if (blockers[i] == UINT32_MAX) ++expectedOverflowBlockers;
            const auto *m = mappings[i].memory;
            if (m->spanCount() == 0 || m->spanCount() > kMaxOrderCount) {
                oracleAnyOverflow = true;
            } else if (m->imported()) {
                for (const auto &fr : fixedRanges)
                    for (const auto &s : m->spans)
                        if (spansOverlap(s.physical, s.bytes, fr.physical, fr.bytes))
                            oracleAnyOverflow = true;
            }
        }
        assert(cacheAliases == expectedNonZeroBlockers);
        assert(cacheOverflow == expectedOverflowBlockers);
        assert((cacheOverflow > 0) == oracleAnyOverflow);
        assert(cacheScopedReady() == !oracleAnyOverflow);

        for (size_t i = 0; i < high; ++i) {
            const auto *mi = mappings[i].memory;
            if (!mi) continue;
            bool oracleOverlaps = false;
            for (size_t j = 0; j < high; ++j) {
                if (i == j || !mappings[j].memory) continue;
                const auto *mj = mappings[j].memory;
                // Only pairs involving at least one imported BO participate.
                if (!mi->imported() && !mj->imported()) continue;
                if (memOverlaps(*mi, *mj)) {
                    oracleOverlaps = true;
                    break;
                }
            }
            if (oracleAnyOverflow || oracleOverlaps) {
                // Soundness: NEVER report isolated if any overlap or VM overflow exists!
                assert(!mappingIsolated(i));
            } else {
                // Exactness: disjoint mappings MUST stay isolated even while
                // unrelated pairs remain aliased!
                assert(mappingIsolated(i));
            }
        }
    }
};

Memory makeBo(std::vector<Span> spans, bool imported = true, size_t overrideBytes = 0) {
    Memory m;
    m.spans = std::move(spans);
    m.isImported = imported;
    size_t sum = 0;
    for (const auto &s : m.spans) sum += s.bytes;
    m.totalBytes = overrideBytes ? overrideBytes : sum;
    return m;
}

void testDeterministicCases() {
    MockVm vm;
    vm.fixedRanges.push_back({0x090000000ULL, 0x10000});

    // 1. Disjoint display scanout stays isolated when two unrelated imports alias.
    Memory scanout = makeBo({{0x200000000ULL, 2560u * 1600 * 8}}, true);
    Memory w1 = makeBo({{0x100000000ULL, 0x10000}}, true);
    Memory w2 = makeBo({{0x100004000ULL, 0x10000}}, true); // overlaps w1
    const size_t sScan = vm.map(&scanout);
    const size_t sW1 = vm.map(&w1);
    const size_t sW2 = vm.map(&w2);
    vm.verifyAgainstOracle();
    assert(vm.cacheScopedReady());
    assert(!vm.cacheIsolated());       // VM has 1 aliased pair
    assert(vm.mappingIsolated(sScan)); // display scanout is still isolated!
    assert(!vm.mappingIsolated(sW1));  // earlier half of pair marked aliased
    assert(!vm.mappingIsolated(sW2));  // later half of pair marked aliased

    // Failed map of an overlapping BO must not corrupt alias state of scanout!
    Memory badOverlap = makeBo({{0x200000000ULL, 0x4000}}, true);
    assert(vm.map(&badOverlap, /*simulateFail=*/true) == MockVm::kMaxObjects);
    vm.verifyAgainstOracle();
    assert(vm.mappingIsolated(sScan));

    // 2. Second independent alias pair (X, Y); unmap W2 while (X, Y) stays live.
    //    W1 must immediately recover isolation!
    Memory x = makeBo({{0x120000000ULL, 0x8000}}, true);
    Memory y = makeBo({{0x120004000ULL, 0x8000}}, true);
    const size_t sX = vm.map(&x);
    const size_t sY = vm.map(&y);
    vm.verifyAgainstOracle();
    vm.unmap(sW2);
    vm.verifyAgainstOracle();
    assert(vm.mappingIsolated(sW1));
    assert(vm.mappingIsolated(sScan));
    assert(!vm.mappingIsolated(sX) && !vm.mappingIsolated(sY));

    // 3. Star overlap: M overlaps BOTH A and B; unmap A keeps M & B aliased,
    //    then unmap M restores B even while (X, Y) remains aliased.
    Memory a = makeBo({{0x140000000ULL, 0x4000}}, true);
    Memory b = makeBo({{0x140004000ULL, 0x4000}}, true);
    Memory m = makeBo({{0x140000000ULL, 0x8000}}, true);
    const size_t sA = vm.map(&a);
    const size_t sB = vm.map(&b);
    const size_t sM = vm.map(&m);
    vm.verifyAgainstOracle();
    assert(!vm.mappingIsolated(sA) && !vm.mappingIsolated(sB) && !vm.mappingIsolated(sM));
    vm.unmap(sA);
    vm.verifyAgainstOracle();
    assert(!vm.mappingIsolated(sB) && !vm.mappingIsolated(sM));
    vm.unmap(sM);
    vm.verifyAgainstOracle();
    assert(vm.mappingIsolated(sB));

    // 4. Mutual triangle overlap (blocker cycle) + full drain.
    Memory t1 = makeBo({{0x160000000ULL, 0x8000}}, true);
    Memory t2 = makeBo({{0x160004000ULL, 0x8000}}, true);
    Memory t3 = makeBo({{0x160000000ULL, 0xc000}}, true);
    const size_t sT1 = vm.map(&t1);
    const size_t sT2 = vm.map(&t2);
    const size_t sT3 = vm.map(&t3);
    vm.verifyAgainstOracle();
    vm.unmap(sT1);
    vm.verifyAgainstOracle();
    vm.unmap(sT2);
    vm.verifyAgainstOracle();
    assert(vm.mappingIsolated(sT3));
    vm.unmap(sT3);
    vm.verifyAgainstOracle();

    // 5. Owned BO overlapping imported BO (both orders).
    Memory owned = makeBo({{0x180000000ULL, 0x4000}}, false);
    Memory imp = makeBo({{0x180000000ULL, 0x4000}}, true);
    const size_t sOwn = vm.map(&owned);
    const size_t sImp = vm.map(&imp);
    vm.verifyAgainstOracle();
    assert(!vm.mappingIsolated(sOwn) && !vm.mappingIsolated(sImp));
    vm.unmap(sOwn);
    vm.verifyAgainstOracle();
    assert(vm.mappingIsolated(sImp));
    // Reverse order: imported already live, owned mapped second.
    const size_t sOwn2 = vm.map(&owned);
    vm.verifyAgainstOracle();
    assert(!vm.mappingIsolated(sImp) && !vm.mappingIsolated(sOwn2));
    vm.unmap(sOwn2);
    vm.verifyAgainstOracle();
    assert(vm.mappingIsolated(sImp));

    // 6. Fixed-range overlap & span-count overflow force VM-wide fallback,
    //    and unmapping them restores per-mapping isolation cleanly.
    Memory fixedHit = makeBo({{0x090004000ULL, 0x4000}}, true);
    const size_t sFix = vm.map(&fixedHit);
    vm.verifyAgainstOracle();
    assert(!vm.cacheScopedReady());
    assert(!vm.mappingIsolated(sScan));
    vm.unmap(sFix);
    vm.verifyAgainstOracle();
    assert(vm.cacheScopedReady());
    assert(vm.mappingIsolated(sScan));

    std::vector<Span> manySpans;
    for (unsigned k = 0; k < MockVm::kMaxOrderCount + 1; ++k)
        manySpans.push_back({0x300000000ULL + k * 0x8000ULL, 0x4000});
    Memory bigBo = makeBo(std::move(manySpans), true);
    const size_t sBig = vm.map(&bigBo);
    vm.verifyAgainstOracle();
    assert(!vm.cacheScopedReady());
    assert(!vm.mappingIsolated(sScan));
    vm.unmap(sBig);
    vm.verifyAgainstOracle();
    assert(vm.cacheScopedReady());
    assert(vm.mappingIsolated(sScan));

    // Clean up all remaining live slots and verify complete zero state.
    for (size_t i = 0; i < MockVm::kMaxObjects; ++i)
        if (vm.mappings[i].memory) vm.unmap(i);
    vm.verifyAgainstOracle();
    assert(vm.cacheIsolated());
    assert(vm.cacheAliases == 0 && vm.cacheOverflow == 0 && vm.high == 0);
}

void testRandomizedOracleFuzz() {
    MockVm vm;
    vm.fixedRanges.push_back({0x090000000ULL, 0x8000});

    uint64_t rng = 0x243f6a8885a308d3ULL;
    auto next = [&]() {
        rng ^= rng << 13;
        rng ^= rng >> 7;
        rng ^= rng << 17;
        return rng;
    };

    std::vector<Memory *> liveMem(MockVm::kMaxObjects, nullptr);
    std::vector<size_t> liveSlots;

    // 24 shared physical page slots (so aliases happen constantly) + disjoint pool + fixed/overflow.
    for (unsigned step = 0; step < 5000; ++step) {
        const bool doMap = liveSlots.empty() ||
                           (liveSlots.size() < 40 && (next() % 100) < 55);
        if (doMap) {
            const bool imported = (next() % 100) < 75;
            const unsigned kind = unsigned(next() % 100);
            std::vector<Span> spans;
            if (kind < 4) {
                // Span overflow BO (> kMaxOrderCount)
                const size_t cnt = MockVm::kMaxOrderCount + 1 + (next() % 3);
                for (size_t k = 0; k < cnt; ++k)
                    spans.push_back({0x400000000ULL + (next() % 32) * 0x4000ULL, 0x4000});
            } else if (kind < 8) {
                // Fixed-range overlap candidate
                spans.push_back({0x090000000ULL + (next() % 2) * 0x4000ULL, 0x4000});
            } else if (kind < 50) {
                // Shared pool (high probability of single, multi-peer, and partial overlaps)
                const size_t cnt = 1 + (next() % 4);
                for (size_t k = 0; k < cnt; ++k) {
                    const uint64_t pa = 0x100000000ULL + (next() % 24) * 0x4000ULL;
                    const size_t len = (1 + (next() % 2)) * 0x4000ULL;
                    spans.push_back({pa, len});
                }
            } else {
                // Strictly disjoint BOs (like normal IOSurfaces / scanout surfaces)
                const uint64_t base = 0x500000000ULL + uint64_t(step) * 0x20000ULL;
                const size_t cnt = 1 + (next() % 3);
                for (size_t k = 0; k < cnt; ++k)
                    spans.push_back({base + k * 0x8000ULL, 0x4000});
            }
            Memory *mem = new Memory(makeBo(std::move(spans), imported));
            const size_t slot = vm.map(mem);
            liveMem[slot] = mem;
            liveSlots.push_back(slot);
        } else {
            const size_t idx = size_t(next() % liveSlots.size());
            const size_t slot = liveSlots[idx];
            liveSlots[idx] = liveSlots.back();
            liveSlots.pop_back();
            vm.unmap(slot);
            delete liveMem[slot];
            liveMem[slot] = nullptr;
        }
        vm.verifyAgainstOracle();
    }

    // Drain everything and verify clean empty VM state.
    for (size_t slot : liveSlots) {
        vm.unmap(slot);
        delete liveMem[slot];
        liveMem[slot] = nullptr;
    }
    vm.verifyAgainstOracle();
    assert(vm.cacheIsolated());
    assert(vm.cacheAliases == 0 && vm.cacheOverflow == 0 && vm.high == 0);
}

} // namespace

int main() {
    testDeterministicCases();
    testRandomizedOracleFuzz();
    std::puts("PASS gaokun_alias_isolation_host");
    return 0;
}
