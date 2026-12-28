// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure helpers for A690 physical-segment stepping (BoImport/BoAlloc) and
// zero-overlap exclusive SMMU mapping promotion (BoMap).
// Tested standalone under ASan/UBSan in tests/gaokun_vm_fastpath_host.cpp.
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace gkvm {

// Compute the largest 4 KiB-aligned contiguous step from a single
// IOMemoryDescriptor::getPhysicalSegment() result within [offset, bytes)
// and within the SMMU output physical address limit.
inline bool stepSegment(size_t offset, size_t bytes, uint64_t physical,
                        uint64_t length, uint64_t limit, size_t &stepOut) {
    stepOut = 0;
    if (offset >= bytes || ((offset | bytes) & 4095u)) return false;
    if (!physical || (physical & 4095u) || length < 4096u) return false;
    const size_t left = bytes - offset;
    const uint64_t clamped = length > left ? uint64_t(left) : length;
    const size_t step = size_t(clamped) & ~size_t(4095u);
    if (step < 4096u || physical >= limit || uint64_t(step) > limit - physical)
        return false;
    stepOut = step;
    return true;
}

// Coalesce or append a validated contiguous physical run into a span array.
// Produces the exact same span array as 4 KiB-by-4 KiB stepping.
template <class Span>
inline bool appendSpan(Span *spans, size_t &count, size_t capacity,
                       size_t offset, uint64_t physical, size_t step) {
    if (!spans || !step || (step & 4095u)) return false;
    if (count) {
        auto &prev = spans[count - 1];
        if (prev.offset + prev.bytes == offset &&
            prev.physical + prev.bytes == physical) {
            prev.bytes += step;
            return true;
        }
    }
    if (count >= capacity) return false;
    spans[count++] = {offset, physical, step};
    return true;
}

// When NativeAdrenoVm::cacheBlocker(memory) returns 0 for an imported BO
// (with a prepared cacheOrder_ scratch buffer), it has already checked every
// live range in both lower and upper regions (all classes, owned/imported,
// fixed CP and scanout) and proved zero physical overlap. That satisfies the
// ArmSmmu4KLiveMapContextBatchExclusive precondition (self-aliases within
// the new mapping remain checked by ArmSmmu4KLive).
constexpr bool promoteExclusive(bool baseExclusive, bool hasCacheIndex,
                                bool imported, uint32_t blocker) {
    return baseExclusive || (hasCacheIndex && imported && blocker == 0u);
}

} // namespace gkvm
