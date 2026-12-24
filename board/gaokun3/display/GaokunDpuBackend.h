// SPDX-License-Identifier: BSD-2-Clause-Patent
// Fixed-layout SC8280XP fast flip only. No live MMIO binding or SMMU setup.
// The owner must pin the maps, reserve both VIGs and serialize this work loop
// through confirmed restore. On Held, retain the entire lease until reset.
#pragma once
#include "GaokunDpuFlip.h"

namespace gaokun::dpu {

// CB0 output begins AFTER the NativeMetal completion page. These snapshots
// are for 4K stage-one leaves only. A nested route needs a separate proof.
struct GpuOutput {
    uint64_t iova, serial;
    const uint64_t *leaves;
    size_t count;
};

// Bind an actual mode-6 Presenter to two independently obtained translation
// snapshots. The allocation starts with a private 16 KiB completion page.
// No snapshot may fetch either marker, even through the firmware plane.
// This is a prerequisite, never permission to assume a Stage-2 mapping.
template<class Presenter>
bool matchesRotation(const Presenter &job, const Mapping (&maps)[3], const GpuOutput (&gpu)[2])
{
    constexpr uint64_t markerBytes = 16384;
    constexpr uint64_t allocation = markerBytes + kLeaves * 4096ULL;
    if (!job.paired || !job.armed || job.linear != 3 || job.coherent ||
        !job.writeHandle || !job.backHandle || job.writeHandle == job.backHandle) return false;
    for (unsigned i = 0; i < 2; ++i) {
        const auto &memory = i ? job.back : job.rw;
        const auto *span = memory.spans();
        if (memory.quarantined() || memory.bytes() != allocation ||
            memory.spanCount() != 1 || !span || !span->physical || span->offset ||
            span->bytes != allocation || span->physical % markerBytes ||
            span->physical > (1ULL << 32) - allocation ||
            gpu[i].iova != job.pixelsAt(i) || gpu[i].serial != maps[i].layer.surface.mappingSerial)
            return false;
        for (unsigned n = 0; n <= kBoot; ++n) {
            const auto &m = maps[n];
            if (!m.cpu || m.cpuCount != kLeaves / 4) return false;
            for (size_t p = 0; p < m.cpuCount; ++p) {
                if (m.cpu[p] == span->physical) return false;
                if (i == n && m.cpu[p] != span->physical + (p + 1) * markerBytes)
                    return false;
            }
        }
    }
    return true;
}

inline bool sameOutput(const Mapping &display, const GpuOutput &gpu)
{
    // S1 descriptors produced by UniXNU ArmSmmu4KLive.c:descriptor().
    // Both devices must see the same pages in order. GPU RW, display RO,
    // both XN. Matching attribute indexes alone cannot prove MAIR equality.
    constexpr uint64_t address = (1ULL << 36) - 4096;
    constexpr uint64_t xn = 3ULL << 53, ro = 1U << 7;
    constexpr uint64_t required = xn | (1U << 10) | 3U;
    constexpr uint64_t allowed = address | xn | 0xfffU;
    if (!gpu.iova || (gpu.iova & 16383) || gpu.iova > (1ULL << 34) - kWindow ||
        !gpu.serial || gpu.serial != display.layer.surface.mappingSerial ||
        !gpu.leaves || gpu.count < kLeaves + 1 || (gpu.leaves[kLeaves] & 1) ||
        !display.leaves || display.leafCount < kLeaves + 1 || (display.leaves[kLeaves] & 1))
        return false;
    for (unsigned p = 0; p < kLeaves; ++p) {
        auto g = gpu.leaves[p], d = display.leaves[p];
        if (((g | d) & ~allowed) || (g & (required | ro)) != required ||
            (d & (required | ro)) != (required | ro) || !(g & address) ||
            ((g ^ d) & address)) return false;
    }
    return true;
}

// Adapter to GopFramebuffer 53f49cd5. The private callbacks are called only
// by Flip, which checks the fence, sequence and the post-arm dual frame edge.
// owns() covers exclusive pipe access, stable translations, matching memory
// types and device visibility. A DPU5 route observation grants none of these.
template<class Io>
class SplitBackend {
    Io &io;
    Flip flip;
    native_dpu::LayerDesc layers[3]{};
    uint64_t token = 0, output[2]{};
    unsigned shown = kBoot, staged = 3;
    bool stopped = false;

    bool owned() const { return !stopped && token && io.owns(token); }

    bool matches(unsigned n) const
    {
        using namespace GaokunDpuProbe;
        if (!owned() || n > kBoot) return false;
        // #36924 has the same base on both VIGs. Reject a different split,
        // even one that would display the same pixels before this flip.
        const auto base = layers[n].iova;
        return inspectSplit(io).iova == base &&
               io.read(kVigBase + kSsppSrc0AddrOff) == base &&
               io.read(kVigBase + kSsppStride + kSsppSrc0AddrOff) == base &&
               io.read(kVigBase + kSsppSrcXyOff) == 0 &&
               io.read(kVigBase + kSsppStride + kSsppSrcXyOff) == 800;
    }

    unsigned find(const native_dpu::LayerDesc *layer, uint32_t count) const
    {
        if (!owned() || !layer || count != 1) return 3;
        for (unsigned i = 0; i <= kBoot; ++i)
            if (layer->iova == layers[i].iova &&
                layer->surface.mappingSerial == layers[i].surface.mappingSerial) return i;
        return 3;
    }

    bool program(unsigned n)
    {
        using namespace GaokunDpuProbe;
        if (n > kBoot || n == shown || staged != 3 || !matches(shown)) return false;
        const auto before = readLatchSample(io);
        if (!before.valid || (before.ctlFlush & kVigFlush) || !owned()) return false;
        // ShengDpu9Backend 358df514adf2 fast path, with DPU8 offsets and
        // CTL0 bits from Linux fc0dc32e1664 dpu_hw_sspp.c / dpu_hw_ctl.c.
        // Do not copy the fetch bitmap or replay unrelated CTL flush bits.
        const auto base = layers[n].iova;
        if (!io.write(kVigBase + kSsppSrc0AddrOff, base) || !owned() ||
            !io.write(kVigBase + kSsppStride + kSsppSrc0AddrOff, base)) return false;
        io.barrier();
        if (!owned() || !io.write(kCtlBase + kCtlFlushRegOff, kVigFlush)) return false;
        io.barrier();
        staged = n;
        return true;
    }

    bool confirm(uint64_t *time)
    {
        using namespace GaokunDpuProbe;
        if (staged > kBoot || !matches(staged) ||
            (io.read(kCtlBase + kCtlFlushRegOff) & kVigFlush) || !owned()) {
            stopped = true;
            return false;
        }
        *time = io.nowAbs();
        shown = staged;
        staged = 3;
        return true;
    }

    Sample sample() const { return owned() ? readLatchSample(io) : Sample{}; }

public:
    explicit SplitBackend(Io &bus) : io(bus) {}

    template<class Presenter>
    bool startRotation(uint64_t lease, const Presenter &job, const Mapping (&maps)[3],
                       const GpuOutput (&gpu)[2], native_dpu::PageIndex &index)
    {
        return matchesRotation(job, maps, gpu) && start(lease, maps, gpu, index);
    }

    bool start(uint64_t lease, const Mapping (&maps)[3], const GpuOutput (&gpu)[2],
               native_dpu::PageIndex &index)
    {
        if (stopped || token || !lease || !io.owns(lease)) return false;
        for (unsigned i = 0; i < 2; ++i) {
            if (!sameOutput(maps[i], gpu[i])) return false;
            output[i] = gpu[i].iova;
        }
        if (output[0] < output[1] + kWindow && output[1] < output[0] + kWindow) return false;
        token = lease;
        for (unsigned i = 0; i <= kBoot; ++i) layers[i] = maps[i].layer;
        const auto initial = sample();
        if (!initial.valid || (initial.ctlFlush & kVigFlush) || !matches(kBoot)) {
            stopped = true;
            return false;
        }
        NativeDpuBackendOps ops{};
        ops.abiVersion = native_dpu::kBackendAbiVersion;
        ops.structSize = sizeof(ops);
        ops.name = "Gaokun3 DPU8 split";
        ops.capabilities = native_dpu::kCapFastFlip;
        ops.context = this;
        ops.canScanout = [](void *p, const native_dpu::LayerDesc *l, uint32_t n) {
            return static_cast<SplitBackend *>(p)->find(l, n) <= kBoot;
        };
        ops.present = [](void *p, const native_dpu::LayerDesc *l, uint32_t n, bool fast, uint64_t *) {
            auto &b = *static_cast<SplitBackend *>(p);
            return fast && b.program(b.find(l, n));
        };
        ops.pollLatched = [](void *p, uint64_t *t) {
            return static_cast<SplitBackend *>(p)->confirm(t);
        };
        ops.activeScanoutKeys = [](void *p, native_dpu::SurfaceKey *out, uint32_t cap) {
            auto &b = *static_cast<SplitBackend *>(p);
            if (!cap || !out || !b.matches(b.shown)) return 0U;
            *out = b.layers[b.shown].surface;
            return 1U;
        };
        if (!owned() || !flip.start(ops, maps, index, kVigFlush, inspectSplit(io))) stopped = true;
        return !stopped;
    }

    // Only expose the leased CB0 output, never the current scanout.
    uint64_t acquire(uint64_t sequence, uint64_t &serial)
    {
        serial = 0;
        const int n = flip.acquire(sequence);
        if (n < 0) return 0;
        serial = layers[n].surface.mappingSerial;
        return output[n];
    }
    bool beginSnapshot() { return owned() && flip.beginSnapshot(); }
    void endSnapshot() { flip.endSnapshot(); }
    bool submit(Completion done) { return flip.submit(done, [&] { return sample(); }); }
    bool restore(uint64_t sequence) { return flip.restore(sequence, [&] { return sample(); }); }
    Result poll(bool timeout = false)
    {
        if (!owned()) { stopped = true; return Result::Held; }
        const auto result = flip.poll(timeout ? Sample{} : sample(),
                                      [&] { return owned() ? inspectSplit(io) : Split{}; }, timeout);
        if (stopped || result == Result::Held) { stopped = true; return Result::Held; }
        return result;
    }
};

} // namespace gaokun::dpu
