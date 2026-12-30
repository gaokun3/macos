// SPDX-License-Identifier: BSD-2-Clause-Patent
// Level-high GICv3 interrupts. Follow Linux a6xx_irq's keepalive, GMU
// fence and RBBM clear order. The primary handler never completes a DMA
// fence itself. Only NativeAdrenoRing can retire a timestamp from memory.
#include "GaokunIrq.h"
#include "GaokunGpuIfpc.h"
#if GK3_DEVICE
#include "GaokunWait.inc"
extern "C" void gaokun_gpu_note_fault(void);
#endif
namespace gaokun {
namespace {
constexpr unsigned bit(Line l) { return 1u << unsigned(l); }
constexpr uint32_t iommu = bit(Line::Global0) | bit(Line::Global1) | bit(Line::Cb0) | bit(Line::Cb1);
constexpr uint32_t micro = bit(Line::Gmu) | bit(Line::Hfi);
constexpr uint32_t flush = 1u << 20;
constexpr uint32_t normal = flush | 0xe000u; // IB2, IB1 and RB
constexpr uint32_t enabled = 0x03d0e242u; // A690, no CP preemption
uint32_t load(const uint32_t &v) { return __atomic_load_n(&v, __ATOMIC_ACQUIRE); }
void mark(uint32_t &v, uint32_t mask) { __atomic_fetch_or(&v, mask, __ATOMIC_RELEASE); }
void maskOne(Route &route) {
    auto &e = *route.owner;
    if (e.mask(route.intid, true) == 0) mark(e.masked, bit(route.source));
    else mark(e.failed, bit(route.source));
}
void fail(Route &route) {
    auto &e = *route.owner;
    uint32_t none = 0;
    const bool first = __atomic_compare_exchange_n(&e.first, &none, route.intid, false, __ATOMIC_RELEASE, __ATOMIC_RELAXED);
    mark(e.failed, bit(route.source));
    maskOne(route);
    if (first) {
        if (e.onFault) e.onFault(e.onFaultCtx);
#if GK3_DEVICE
        else gaokun_gpu_note_fault();
#endif
    }
}
bool read(const ArmSmmu4KIo &io, unsigned reg, uint32_t &v) {
    return !io.read32(io.cookie, size_t(reg)*4, &v) && !io.barrier(io.cookie) && v != UINT32_MAX;
}
bool write(const ArmSmmu4KIo &io, unsigned reg, uint32_t v) {
    return !io.write32(io.cookie, size_t(reg)*4, v) && !io.barrier(io.cookie);
}
void primary(void *ctx) {
    auto &route = *static_cast<Route *>(ctx);
    auto &e = *route.owner;
    __atomic_fetch_add(&route.count, 1u, __ATOMIC_RELAXED);
    struct Active {
        Events &events;
        ~Active() { __atomic_fetch_sub(&events.handlers,1u,__ATOMIC_RELEASE); }
    } active{e};
    __atomic_fetch_add(&e.handlers,1u,__ATOMIC_SEQ_CST);
    if (__atomic_load_n(&e.paused,__ATOMIC_SEQ_CST)) return;
    if (faulted(e)) { maskOne(route); return; }
    // SMMU IRQs are all faults. GMU/HFI enable only the fatal AO and CM3
    // sources during this polling bring-up. Do not consume an OOB/HFI ACK,
    // clear a context owned elsewhere, or read a possibly fenced GX window.
    if (route.source != Line::Gpu) { fail(route); return; }
    uint32_t fence = 0, status = 0;
    if (!write(e.gmu, 0x50c3, 1)) { fail(route); return; }
    bool fenceOk = false;
    if (e.pollFence) {
        fenceOk = ifpc::irqPollFence(
            [&](uint32_t &f) { return read(e.gmu, 0x9310, f); },
            [&](unsigned us) { if (e.delayUs) e.delayUs(us); },
            e.fencePolls, e.fenceTimeouts);
    } else {
        fenceOk = read(e.gmu, 0x9310, fence) && !fence;
    }
    bool ok = fenceOk && !faulted(e) && read(e.gpu, 0x201, status);
    // A level interrupt can still be pending at the GIC after the
    // preceding clear. Confirm an empty status under the same keepalive.
    // A stale delivery is not a flush. Bound consecutive empty IRQs so
    // a stuck line still trips the existing fault path.
    if (ok && !status) ok = read(e.gpu, 0x201, status);
    if (ok && !status) {
        __atomic_fetch_add(&e.emptyIrqs,1u,__ATOMIC_RELAXED);
        ok = __atomic_add_fetch(&e.emptyStreak,1u,__ATOMIC_RELAXED) <= 2u;
    } else if (ok) {
        __atomic_store_n(&e.emptyStreak,0u,__ATOMIC_RELAXED);
        mark(e.seen, status);
        const uint32_t cpSw = load(e.preemptEnabled) ? 1u << 8 : 0u;
        const uint32_t asserted = status & (enabled | cpSw);
        ok = asserted && write(e.gpu, 0x37, asserted) && !(asserted & ~(normal | cpSw));
        if (ok && (asserted & cpSw))
            __atomic_fetch_add(&e.preemptIrqs, 1u, __ATOMIC_RELEASE);
    }
    if (!write(e.gmu, 0x50c3, 0) || !ok) {
        __atomic_store_n(&e.fatalStatus,status,__ATOMIC_RELEASE);
        fail(route);
        return;
    }
    if ((status & flush) && !faulted(e)) {
        __atomic_fetch_add(&e.completed, 1u, __ATOMIC_RELEASE);
#if GK3_DEVICE
        signalFlush();
#endif
    }
}
} // namespace
bool faulted(const Events &e) { return load(e.failed) || load(e.stopping); }

void stopEvents(Events &e) {
    mark(e.stopping, 1);
    for (auto &r : e.line)
        if (r.owner && (load(e.installed) & bit(r.source)) && !(load(e.masked) & bit(r.source)))
            maskOne(r);
}

int armEvents(Events &e, Step phase) {
    if (!e.attach || !e.mask || faulted(e)) return -100;
    unsigned expected = 0, group = iommu;
    if (phase == Step::Gmu) { expected = iommu; group = micro; }
    else if (phase == Step::CpPrepare) {
        expected = iommu | micro;
        group = bit(Line::Gpu);
        if (!e.gpu.read32 || !e.gpu.write32 || !e.gpu.barrier || !e.gmu.read32 ||
            !e.gmu.write32 || !e.gmu.barrier || e.gpu.register_bytes != 0x40000 ||
            e.gmu.register_bytes != 0x26000) return -101;
    } else if (phase != Step::Translation) return -102;
    if (load(e.installed) != expected) return -103;
    for (unsigned i=0; i<lineCount; ++i) {
        if (!(group & (1u<<i))) continue;
        auto &r=e.line[i];
        r.owner=&e;
        r.source=Line(i);
        r.intid=gicIds[i];
        if (e.attach(r.intid, false, primary, &r, &r.readback, &r.router)) {
            // Failed or conflicting routes do not belong to us.
            stopEvents(e);
            return -104;
        }
        mark(e.installed, 1u<<i);
        // IGROUPR may be RAZ/WI from non-secure EL1. Verify enable and level.
        if ((r.readback & 6) != 2 || faulted(e)) {
            stopEvents(e);
            return -105;
        }
    }
    return 0;
}
} // namespace gaokun
