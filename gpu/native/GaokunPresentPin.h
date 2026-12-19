// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun::pin {

// Track A1.2: Submit-time fence capture & post-scanout surface pin/release.
//
// Design goals:
//   - Zero dynamic allocation, zero STL, safe in XNU kernel context.
//   - Decouples surface/BO lifetime from synchronous global-ring waits by
//     tracking per-surface GPU in-flight refs and display scanout pins.
//   - Caller holds a short metadata lock for table mutations and executes any
//     physical memory reclaim OFF-LOCK when `outReclaimNow` is returned true.
//   - Strictly guarantees at-most-once reclaim per closed surface and never
//     reclaims a quarantined surface.

constexpr size_t kMaxTrackedSurfaces = 64;
// Same bound as NativeAdrenoSubmit::jobs_. One entry per distinct writer.
constexpr size_t kMaxWriters = 8;

enum Status : uint32_t {
    Ok = 0,
    Disabled = 1,
    InvalidHandle = 2,
    NotFound = 3,
    CapacityFull = 4,
    RefOverflow = 5,
    RefUnderflow = 6,
    AlreadyClosing = 7,
    Quarantined = 8,
    WriterMismatch = 9,
    ScanoutBusy = 10,
};

enum Metric : size_t {
    PinSubmit = 0,
    RetireSubmit = 1,
    PinScanout = 2,
    ReleaseScanout = 3,
    CloseImmediate = 4,
    CloseDeferred = 5,
    ReclaimIssued = 6,
    CapacityMiss = 7,
    QuarantineCount = 8,
    MetricCount = 9,
};

struct Counters {
    uint32_t enabled;
    uint64_t totals[MetricCount];

    void reset(bool enable = false) {
        __atomic_store_n(&enabled, enable ? 1U : 0U, __ATOMIC_RELEASE);
        for (size_t i = 0; i < MetricCount; ++i) {
            __atomic_store_n(&totals[i], 0ULL, __ATOMIC_RELAXED);
        }
    }

    bool isEnabled() const {
        return __atomic_load_n(&enabled, __ATOMIC_ACQUIRE) != 0U;
    }

    void add(Metric m, uint64_t delta = 1ULL) {
        __atomic_fetch_add(&totals[m], delta, __ATOMIC_RELAXED);
    }

    uint64_t read(Metric m) const {
        return __atomic_load_n(&totals[m], __ATOMIC_ACQUIRE);
    }
};

struct SurfaceSlot {
    bool inUse;
    bool closeRequested;
    bool quarantined;
    uint64_t surfaceId;
    uint64_t lastWriterTicket; // (generation << 32) | fence from submit time
    uint32_t gpuRefs;
    uint32_t scanoutRefs;
    uint64_t writers[kMaxWriters];

    void clear() {
        inUse = false;
        closeRequested = false;
        quarantined = false;
        surfaceId = 0ULL;
        lastWriterTicket = 0ULL;
        gpuRefs = 0U;
        scanoutRefs = 0U;
        for (auto &ticket : writers) ticket = 0;
    }
};

class PresentPinTable {
  public:
    void reset(bool enable = false) {
        stats_.reset(enable);
        activeCount_ = 0U;
        for (size_t i = 0; i < kMaxTrackedSurfaces; ++i) {
            slots_[i].clear();
        }
    }

    bool isEnabled() const { return stats_.isEnabled(); }
    size_t activeCount() const { return activeCount_; }
    const Counters &counters() const { return stats_; }

    // Records a GPU submission touching `surfaceId` with its submit-time
    // monotonic `fenceTicket` (generation << 32 | fence).
    Status pinForSubmit(uint64_t surfaceId, uint64_t fenceTicket) {
        if (!stats_.isEnabled()) {
            return Disabled;
        }
        if (surfaceId == 0ULL || fenceTicket == 0ULL) {
            return InvalidHandle;
        }
        SurfaceSlot *slot = findOrAlloc(surfaceId);
        if (!slot) {
            stats_.add(CapacityMiss);
            return CapacityFull;
        }
        if (slot->quarantined) {
            return Quarantined;
        }
        if (slot->closeRequested) {
            return AlreadyClosing;
        }
        if (slot->scanoutRefs) return ScanoutBusy;
        if (fenceTicket <= slot->lastWriterTicket) return WriterMismatch;
        if (slot->gpuRefs >= kMaxWriters) {
            return RefOverflow;
        }
        slot->writers[slot->gpuRefs] = fenceTicket;
        slot->gpuRefs += 1U;
        if (fenceTicket > slot->lastWriterTicket) {
            slot->lastWriterTicket = fenceTicket;
        }
        stats_.add(PinSubmit);
        return Ok;
    }

    // Retires one GPU submission ref. If the surface was already closed and no
    // scanout or GPU refs remain, clears the slot and sets `*outReclaimNow = true`.
    Status retireSubmit(uint64_t surfaceId, uint64_t retiredTicket, bool *outReclaimNow) {
        if (outReclaimNow) {
            *outReclaimNow = false;
        }
        if (!stats_.isEnabled()) {
            return Disabled;
        }
        if (surfaceId == 0ULL) {
            return InvalidHandle;
        }
        SurfaceSlot *slot = find(surfaceId);
        if (!slot) {
            return NotFound;
        }
        if (slot->gpuRefs == 0U) {
            return RefUnderflow;
        }
        // A duplicate/unknown ticket cannot retire another live writer.
        unsigned i=0;
        while(i<slot->gpuRefs && slot->writers[i]!=retiredTicket) ++i;
        if(i==slot->gpuRefs)return WriterMismatch;
        for(++i;i<slot->gpuRefs;++i)slot->writers[i-1]=slot->writers[i];
        slot->writers[--slot->gpuRefs]=0;
        stats_.add(RetireSubmit);
        maybeCompleteReclaim(slot, outReclaimNow);
        return Ok;
    }

    // Pins `surfaceId` for display scanout and outputs its latest captured
    // submit-time writer fence ticket (0 if already retired or no GPU writer).
    Status pinForScanout(uint64_t surfaceId, uint64_t *outWriterTicket) {
        if (outWriterTicket) {
            *outWriterTicket = 0ULL;
        }
        if (!stats_.isEnabled()) {
            return Disabled;
        }
        if (surfaceId == 0ULL) {
            return InvalidHandle;
        }
        SurfaceSlot *slot = findOrAlloc(surfaceId);
        if (!slot) {
            stats_.add(CapacityMiss);
            return CapacityFull;
        }
        if (slot->quarantined) {
            return Quarantined;
        }
        if (slot->closeRequested) {
            return AlreadyClosing;
        }
        // This board has one scanout consumer. Without a per-reader token
        // a duplicate release could otherwise drain a different reader.
        if (slot->scanoutRefs) return ScanoutBusy;
        slot->scanoutRefs += 1U;
        if (outWriterTicket) {
            *outWriterTicket = slot->gpuRefs ? slot->writers[slot->gpuRefs-1] : 0;
        }
        stats_.add(PinScanout);
        return Ok;
    }

    // Releases one display scanout pin after the frame copy / flip finishes.
    Status releaseAfterScanout(uint64_t surfaceId, bool *outReclaimNow) {
        if (outReclaimNow) {
            *outReclaimNow = false;
        }
        if (!stats_.isEnabled()) {
            return Disabled;
        }
        if (surfaceId == 0ULL) {
            return InvalidHandle;
        }
        SurfaceSlot *slot = find(surfaceId);
        if (!slot) {
            return NotFound;
        }
        if (slot->scanoutRefs == 0U) {
            return RefUnderflow;
        }
        slot->scanoutRefs -= 1U;
        stats_.add(ReleaseScanout);
        maybeCompleteReclaim(slot, outReclaimNow);
        return Ok;
    }

    // Marks `surfaceId` for reclamation on user close/destroy.
    // Returns `*outReclaimNow = true` immediately if tracked and idle;
    // otherwise defers reclamation until the last GPU/scanout ref drains.
    Status requestClose(uint64_t surfaceId, bool *outReclaimNow) {
        if (outReclaimNow) {
            *outReclaimNow = false;
        }
        if (!stats_.isEnabled()) {
            if (outReclaimNow) {
                *outReclaimNow = true;
            }
            return Disabled;
        }
        if (surfaceId == 0ULL) {
            return InvalidHandle;
        }
        SurfaceSlot *slot = find(surfaceId);
        if (!slot) {
            return NotFound;
        }
        if (slot->quarantined) {
            slot->closeRequested = true;
            return Quarantined;
        }
        if (slot->closeRequested) {
            return AlreadyClosing;
        }
        slot->closeRequested = true;
        if (slot->gpuRefs == 0U && slot->scanoutRefs == 0U) {
            freeSlot(slot);
            if (outReclaimNow) {
                *outReclaimNow = true;
            }
            stats_.add(CloseImmediate);
            stats_.add(ReclaimIssued);
            return Ok;
        }
        stats_.add(CloseDeferred);
        return Ok;
    }

    // Conservatively quarantines a surface after a fault or uncertain sync so
    // its backing pages are never reclaimed while hardware might still touch them.
    Status quarantine(uint64_t surfaceId) {
        if (!stats_.isEnabled()) {
            return Disabled;
        }
        if (surfaceId == 0ULL) {
            return InvalidHandle;
        }
        SurfaceSlot *slot = findOrAlloc(surfaceId);
        if (!slot) {
            stats_.add(CapacityMiss);
            return CapacityFull;
        }
        if (!slot->quarantined) {
            slot->quarantined = true;
            stats_.add(QuarantineCount);
        }
        return Ok;
    }

  private:
    SurfaceSlot *find(uint64_t surfaceId) {
        for (size_t i = 0; i < kMaxTrackedSurfaces; ++i) {
            if (slots_[i].inUse && slots_[i].surfaceId == surfaceId) {
                return &slots_[i];
            }
        }
        return nullptr;
    }

    SurfaceSlot *findOrAlloc(uint64_t surfaceId) {
        SurfaceSlot *freeCandidate = nullptr;
        for (size_t i = 0; i < kMaxTrackedSurfaces; ++i) {
            if (slots_[i].inUse) {
                if (slots_[i].surfaceId == surfaceId) {
                    return &slots_[i];
                }
            } else if (!freeCandidate) {
                freeCandidate = &slots_[i];
            }
        }
        if (!freeCandidate) {
            return nullptr;
        }
        freeCandidate->clear();
        freeCandidate->inUse = true;
        freeCandidate->surfaceId = surfaceId;
        activeCount_ += 1U;
        return freeCandidate;
    }

    void freeSlot(SurfaceSlot *slot) {
        slot->clear();
        if (activeCount_ > 0U) {
            activeCount_ -= 1U;
        }
    }

    void maybeCompleteReclaim(SurfaceSlot *slot, bool *outReclaimNow) {
        if (slot->quarantined) {
            return;
        }
        // Keep the idle slot until close. The owner must supply a fresh
        // lifetime ID if the same physical surface is subsequently reused.
        if (slot->closeRequested && slot->gpuRefs == 0U && slot->scanoutRefs == 0U) {
            freeSlot(slot);
            if (outReclaimNow) *outReclaimNow = true;
            stats_.add(ReclaimIssued);
        }
    }

    Counters stats_{};
    size_t activeCount_{0U};
    SurfaceSlot slots_[kMaxTrackedSurfaces]{};
};

} // namespace gaokun::pin
