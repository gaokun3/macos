// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline DPU8 scanout contract. No register access, identity-map inference or SMMU setup.
// Staging helper integrates the pinned GopFramebuffer and OnePlus headers.
#pragma once
#include "GaokunDpuProbe.h"
#include "NativeDpuBackend.h"
#include "NativeScanReturn.h"
#include "NativeSnapshotPin.h"
#include "OnePlusSlots.h"

namespace gaokun::dpu {

constexpr unsigned kBoot = 2, kStride = 1600 * 4, kLeaves = kStride * 2560 / 4096;
constexpr uint64_t kWindow = (kLeaves + 1ULL) * 4096; // includes invalid guard

// Caller retains all three immutable mappings exclusively through confirmed restore.
// leaves[] is a frozen 4K L3 snapshot, cpu[] the independent ordered 16K page list.
struct Mapping {
    native_dpu::LayerDesc layer;
    const uint64_t *leaves;
    size_t leafCount;
    const uint64_t *cpu;
    size_t cpuCount;
};

inline bool audit(const Mapping &m)
{
    using namespace native_dpu;
    const auto &l = m.layer;
    const auto &s = l.surface;
    constexpr Geometry panel{0, 0, 1600, 2560, 0, 0, 1600, 2560};
    if (!l.active || l.format != kFmtBgra8 || l.ubwc.active || l.video.enabled() ||
        l.stride != kStride || !(l.geom == panel) || !s.mappingSerial || !s.iova ||
        (s.iova & 4095) || s.iova != l.iova || s.iova + kWindow > (1ULL << 32) ||
        s.pages != kLeaves || !m.cpu || m.cpuCount != kLeaves / 4 ||
        !m.leaves || m.leafCount < kLeaves + 1)
        return false;

    unsigned i = 0;
    return checkSurfacePages(s, m.leaves, [&](uint64_t pfn) {
        const unsigned n = i++;
        const uint64_t base = m.cpu[n / 4];
        // Upstream masks output addresses to 36 bits. Reject high PA bits before aliasing.
        if ((m.leaves[n] & 0xfff000000000ULL) || !base || (base & 16383) ||
            base >= (1ULL << 36) || pfn != (base >> 12) + (n % 4))
            return PageProof::NoProof;
        return PageProof::Disjoint;
    }) == PageProof::Disjoint;
}

// One-time preparation, never on the per-frame path. Keep PageIndex off the stack.
inline bool independent(const Mapping (&maps)[3], native_dpu::PageIndex &scratch)
{
    using namespace native_dpu;
    const auto layout = FetchLayout::fromLayers(&maps[kBoot].layer, 1);
    for (const auto &m : maps)
        if (!audit(m) || !layout.matches(FetchLayout::fromLayers(&m.layer, 1))) return false;
    for (unsigned i = 0; i < 3; ++i) {
        const auto &a = maps[i].layer.surface;
        scratch.serial = 0; // never reuse cached evidence from an earlier audit
        if (!scratch.build(a, maps[i].leaves)) return false;
        unsigned distinct = 0;
        for (auto pfn : scratch.page) distinct += pfn != 0;
        if (distinct != kLeaves) return false;
        for (unsigned j = i + 1; j < 3; ++j) {
            const auto &b = maps[j].layer.surface;
            if (a.mappingSerial == b.mappingSerial ||
                (a.iova < b.iova + kWindow && b.iova < a.iova + kWindow)) return false;
            for (size_t p = 0; p < maps[j].cpuCount; ++p) {
                struct Span { uint64_t offset, physical, bytes; };
                const Span span{0, maps[j].cpu[p], 16384};
                if (scratch.overlaps(&span, 1, 0, span.bytes)) return false;
            }
        }
    }
    return true;
}

// #10221/#10424/#10515 show CTL0 fetch bits 16+17, not a single DMA pipe.
// Linux fc0dc32e1664 dpu_hw_ctl.c (fetch_tbl and update_pending_flush_sspp)
// assigns VIG0/1 *flush* bits 0+1. Never substitute the fetch mask here.
constexpr uint32_t kVigFlush = 3U;
// #36496. Linux fc0dc32e1664 mdp_format.c: ARGB8888 in little-endian
// memory is B,G,R,A. dpu_hw_sspp.c packs element[0] into the low byte.
constexpr uint32_t kPanelUnpack = 0x03020001U;
struct Split {
    uint32_t iova, unpack;
};

// Read a frozen, already-mapped DPU0 survey. Do not infer the second address
// from DPU2. Accept an X crop or a shifted base only when both spans agree.
// Linux dpu_hw_sspp.c/.h: SRC_XY=0x08, UNPACK_PATTERN=0x34, x in low 16 bits.
template<class Bus>
Split inspectSplit(Bus &bus)
{
    using namespace GaokunDpuProbe;
    if (bus.read(kCtlBase + kCtlFetchPipeOff) != 0x30000 ||
        bus.read(kCtlBase + kCtlIntfActiveOff) != 6 ||
        bus.read(kCtlBase + kCtlDscActiveOff) != 3) return {};
    constexpr uint32_t half = (2560U << 16) | 800U;
    uint32_t first[2]{};
    for (unsigned i = 0; i < 2; ++i) {
        const auto base = kVigBase + i * kSsppStride;
        const auto src = bus.read(base + kSsppSrc0AddrOff);
        const auto xy = bus.read(base + kSsppSrcXyOff);
        const auto order = bus.read(base + kSsppUnpackOff);
        if (!src || (src & 3) || xy > 800 || src > UINT32_MAX - 4 * xy ||
            bus.read(base + kSsppSrcSizeOff) != half || bus.read(base + kSsppOutSizeOff) != half ||
            (bus.read(base + kSsppYStride0Off) & 65535U) != kStride ||
            bus.read(base + kSsppSrcFmtOff) != 0x237ff ||
            bus.read(base + kSsppOpModeOff) != 0x80000000 ||
            order != kPanelUnpack) return {};
        first[i] = src + 4 * xy;
    }
    if (first[0] + kWindow > (1ULL << 32) || first[1] != first[0] + kStride / 2) return {};
    return {first[0], kPanelUnpack};
}

struct Sample {
    uint32_t intf1, intf2, ctlFlush;
    bool valid;
};

// A programmed slave can report EN=0. Do not substitute the master frame
// counter for a missing secondary, even when CTL0 has cleared both bits.
template<class Bus>
Sample readLatchSample(const Bus &bus)
{
    GaokunDpuProbe::Scan pair{};
    if (!GaokunDpuProbe::readScan(bus, pair) || pair.activeMask != 3U ||
        pair.master != pair.secondary) return {};
    return {pair.master, pair.secondary, pair.flush, true};
}

struct Completion {
    uint64_t sequence, mappingSerial;
    uint32_t fence;
    bool retired, seedStable; // NativePair::retire() and producer's source-seed recheck
};

enum class Result { Waiting, Latched, Restored, Held };

// Serialize on one work loop. The owner must retain all pages on Held, even on timeout.
// No new write lease is issued until the old scanout and all snapshot readers are done.
class Flip {
    enum class Phase { Cold, Idle, Writing, Pending, Restored, Held };
    Phase phase = Phase::Cold;
    NativeDpuBackendOps ops{};
    native_dpu::LayerDesc layers[3]{};
    sm8750dpu::smmu::SlotsN<2> slots{};
    native_display::ScanReturn returns{};
    native_display::SnapshotPin snapshot{};
    uint64_t sequence = 0, confirmed = 0;
    uint32_t mask = 0, fences[2]{}, unpack = 0;
    Sample armed{};

    bool active(int slot) const
    {
        native_dpu::SurfaceKey keys[native_dpu::kMaxLayers]{};
        const auto &key = keys[0];
        const auto &s = layers[slot].surface;
        return ops.activeScanoutKeys(ops.context, keys, native_dpu::kMaxLayers) == 1 &&
               key.mappingSerial == s.mappingSerial && key.iova == s.iova &&
               key.pages == s.pages && key.first == s.first &&
               key.middle == s.middle && key.last == s.last;
    }

    static bool advanced(uint32_t after, uint32_t before)
    {
        return after != before && after - before < 0x80000000U;
    }

    bool hold() { phase = Phase::Held; return false; }

    template<class Read>
    bool present(Read read)
    {
        const auto *next = &layers[slots.pending];
        if (!active(slots.shown) || !ops.canScanout(ops.context, next, 1) ||
            !ops.present(ops.context, next, 1, true, nullptr)) return hold();
        armed = read(); // sample AFTER programming. A previous vblank cannot retire this flip.
        if (!armed.valid) return hold();
        returns.taken(sequence, next);
        phase = Phase::Pending;
        return true;
    }

public:
    Flip() = default;
    Flip(const Flip &) = delete; // upstream keys point into layers[]
    Flip &operator=(const Flip &) = delete;

    bool start(const NativeDpuBackendOps &backend, const Mapping (&maps)[3],
               native_dpu::PageIndex &scratch, uint32_t ownedFlushMask, Split boot)
    {
        if (phase != Phase::Cold || !nativeDpuBackendOpsValid(&backend) ||
            !(backend.capabilities & native_dpu::kCapFastFlip) || !backend.canScanout ||
            !backend.present || !backend.pollLatched || !backend.activeScanoutKeys ||
            (ownedFlushMask & kVigFlush) != kVigFlush || boot.unpack != kPanelUnpack ||
            boot.iova != maps[kBoot].layer.iova || !independent(maps, scratch)) return false;
        ops = backend;
        mask = ownedFlushMask;
        unpack = boot.unpack;
        for (unsigned i = 0; i < 3; ++i) {
            layers[i] = maps[i].layer;
            if (!ops.canScanout(ops.context, &layers[i], 1)) return false;
            if (i < kBoot) slots.take(i, &layers[i], &layers[i].surface, nullptr, kLeaves);
        }
        if (!active(kBoot)) return false;
        slots.shown = kBoot;
        phase = Phase::Idle;
        return true;
    }

    bool beginSnapshot()
    {
        return phase == Phase::Idle && snapshot.begin(slots.shown, &layers[slots.shown]);
    }
    void endSnapshot() { snapshot.end(); }

    int acquire(uint64_t seq)
    {
        if (phase != Phase::Idle || snapshot.active() || seq <= sequence) return -1;
        if (!active(slots.shown)) { hold(); return -1; }
        const int slot = slots.victim();
        if (slot < 0) return -1;
        sequence = seq;
        slots.pending = slot;
        phase = Phase::Writing;
        return slot;
    }

    template<class Read>
    bool submit(Completion c, Read read)
    {
        if (phase != Phase::Writing || c.sequence != sequence) return false;
        const int i = slots.pending;
        if (!c.retired || !c.seedStable || !c.fence ||
            c.mappingSerial != layers[i].surface.mappingSerial ||
            (fences[i] && !advanced(c.fence, fences[i]))) return hold();
        fences[i] = c.fence;
        return present(read);
    }

    template<class Read>
    bool restore(uint64_t seq, Read read)
    {
        if (phase != Phase::Idle || snapshot.active() || seq <= sequence || slots.shown == kBoot)
            return false;
        sequence = seq;
        slots.pending = kBoot;
        return present(read);
    }

    template<class ReadSplit>
    Result poll(Sample now, ReadSplit readSplit, bool timedOut = false)
    {
        if (phase == Phase::Writing && timedOut) hold();
        if (phase == Phase::Held) return Result::Held;
        if (phase == Phase::Restored) return Result::Restored;
        if (phase != Phase::Pending) return Result::Waiting;
        if (!timedOut && now.valid) {
            if ((now.ctlFlush & mask) || !advanced(now.intf1, armed.intf1) ||
                !advanced(now.intf2, armed.intf2)) return Result::Waiting;
            uint64_t time = 0;
            if (!ops.pollLatched(ops.context, &time)) return Result::Waiting;
            const auto *old = slots.shown == kBoot ? nullptr : &layers[slots.shown];
            const auto split = readSplit(); // only after backend confirmation
            if (time > confirmed && split.iova == layers[slots.pending].iova &&
                split.unpack == unpack && active(slots.pending) && returns.retired(sequence) == old) {
                confirmed = time;
                slots.shown = slots.pending;
                slots.pending = -1;
                phase = slots.shown == kBoot ? Phase::Restored : Phase::Idle;
                return slots.shown == kBoot ? Result::Restored : Result::Latched;
            }
        }
        hold();
        return Result::Held;
    }
};

} // namespace gaokun::dpu
