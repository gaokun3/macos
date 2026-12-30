// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included once by GaokunDesktop.cpp. The journal worker owns the samples.
// No vote, keepalive, selector change, IRQ acknowledgement or CP packet.
#include "GaokunResources.h"
#include "GaokunDcvs.h"
#include <mach/mach_time.h>
extern "C" uint32_t gaokun_table_fences[16];
extern "C" unsigned gaokun_gpuss_temperature(int *);
extern "C" unsigned gaokun_gpu_telemetry(char (*)[96],bool);

namespace gaokun::telemetry {
// Linux sc8280xp.dtsi and a6xx_gmu.h GMU_BYTE_OFFSET. A6xx XML indices
// are dwords from the GPU base, while p.io[2] starts at the GMU window.
constexpr unsigned gmuBase = (windows[2].pa - windows[7].pa) / 4;
static_assert(gmuBase == 0x1a800);
constexpr unsigned power = 0x1f8d0 - gmuBase;
constexpr unsigned countEnable = 0x1f840 - gmuBase;
constexpr unsigned countSelect = 0x1f841 - gmuBase;
constexpr unsigned busyLo = 0x1f844 - gmuBase;
constexpr unsigned alwaysLo = 0x1f888 - gmuBase;
constexpr unsigned ahbFence = 0x9310; // Same GMU-relative index as GaokunIrq.
constexpr unsigned gxOff = 0xc0; // GMU_SPTPRAC_PWR_CLK_STATUS, A650Gmu.c
constexpr unsigned cpSelect = 0x08d0, cpControl = 0x0500, cpLo = 0x0400;
static_assert((ahbFence + 1) * 4 <= windows[2].visible &&
              (cpSelect + 1) * 4 <= windows[7].visible);

static bool word(const ArmSmmu4KIo &io, unsigned index, uint32_t &value) {
    return io.read32 && io.barrier && !io.read32(io.cookie, index * 4, &value) &&
           !io.barrier(io.cookie) && value != UINT32_MAX;
}

static bool pair(const ArmSmmu4KIo &io, unsigned lo, uint64_t &out) {
    uint32_t first, low, second;
    // Drop a torn observation. No retry or wait in the journal thread.
    if (!word(io, lo + 1, first) || !word(io, lo, low) ||
        !word(io, lo + 1, second) || first != second) return false;
    out = (uint64_t(first) << 32) | low;
    return true;
}

static bool accessible(const Platform &p, bool needGx = true) {
    uint32_t status = 0, fence = 0;
    return p.held && p.clocksAllowed && p.gpuAllowed && !faulted(p.events) &&
           p.device && p.device->step == Step::CpVerified && !p.device->poisoned &&
           p.device->retain && p.device->gx.gx_on && p.rsc.stage == Rsc::Ready &&
           !p.device->owner.healthy(p.device->owner.cookie) &&
           (!needGx || (word(p.io[2], power, status) && !(status & gxOff) &&
                        word(p.io[2], ahbFence, fence) && !fence)) &&
           !faulted(p.events);
}

static unsigned readCounters(const Platform &p, Counters &sample, bool includeCP=true) {
    lifecycle::Access access;
    if(lifecycle::blocked())return 1;
    const auto &gmu = p.io[2];
    const auto &gpu = p.io[7];
    if (!accessible(p, includeCP)) return 1;
    uint32_t enable, select;
    // GaokunGx programs CP0=PERF_CP_ALWAYS_COUNT and XOCLK0=GPU busy.
    if (!word(gmu, countEnable, enable) || !(enable & 1) ||
        !word(gmu, countSelect, select) || (select & 0xff) != 0x20) return 2;
    if (!accessible(p, includeCP)) return 1;
    if (includeCP && (!word(gpu, cpControl, enable) || !(enable & 1) ||
        !word(gpu, cpSelect, select) || select != 0)) return 3;
    uint64_t before, after;
    if (!pair(gmu, alwaysLo, before) || !pair(gmu, busyLo, sample.busy)) return 4;
    if (!accessible(p, includeCP)) return 1;
    if (includeCP && __atomic_load_n(&gaokun_table_fences[0], __ATOMIC_ACQUIRE)) {
        auto *s = __atomic_load_n(&published, __ATOMIC_ACQUIRE);
        // Bracket the CP read with the independent, GPU-written reset
        // marker. Never use the marker to retire work.
        uint32_t firstDone, first, second;
        if (!s || !s->ring || s->ring->counterProgress(&firstDone, &first) ||
            !pair(gpu, cpLo, sample.cp) ||
            s->ring->counterProgress(&sample.done, &second) ||
            second < first || sample.done < firstDone) return 4;
        // One forward transition can straddle the MMIO reads. Discard
        // that CP value and sample the new epoch once within the same
        // XO window. A second transition or any I/O error fails closed.
        if (first != second) {
            uint32_t done, epoch;
            if (!pair(gpu, cpLo, sample.cp) ||
                s->ring->counterProgress(&done, &epoch) ||
                epoch != second || done < sample.done) return 4;
            sample.done = done;
        }
        for (const auto &fence : gaokun_table_fences)
            sample.observeTable(__atomic_load_n(&fence, __ATOMIC_ACQUIRE), second);
        if (!sample.confirmsReset(second)) return 4;
    } else if (includeCP && !pair(gpu, cpLo, sample.cp)) return 4;
    if (!pair(gmu, alwaysLo, after)) return 4;
    if (!accessible(p, includeCP)) return 1;
    // 19.2 MHz. Discard a window stretched past 1 ms by preemption.
    if (!before || after <= before || after - before > 19200) return 5;
    sample.skew = after - before;
    sample.xo = before + sample.skew / 2;
    return 0;
}
} // namespace gaokun::telemetry

#include "GaokunDcvs.inc"

extern "C" unsigned gaokun_gpu_telemetry(char (*rows)[96],bool control) {
    if(gaokun::lifecycle::blocked())return 0;
    auto *s = __atomic_load_n(&gaokun::published, __ATOMIC_ACQUIRE);
    if (!s || !s->device || !s->platform) return 0;
    int peak = 0;
    unsigned mask = gaokun_gpuss_temperature(&peak);
    gaokun::telemetry::Counters v{};
    uint64_t start = mach_absolute_time();
    unsigned rc = gaokun::telemetry::readCounters(*s->platform, v, !gaokun_ifpc_active());
    uint64_t end = mach_absolute_time(), ns = 0, elapsed = 0;
    absolutetime_to_nanoseconds(end - start, &elapsed);
    if (!rc && elapsed > 1000000) rc = 5;
    absolutetime_to_nanoseconds(start + (end - start) / 2, &ns);
    snprintf(rows[0], 96, "A1 rc=%u bootKHz=%u mask=%u temp_dC=%d cpuUs=%llu table=%u", rc,
             unsigned(s->device->request.gpu_hz / 1000), mask, peak,
             (unsigned long long)(ns / 1000), v.table);
    unsigned count=1;
    if (!rc) snprintf(rows[count++], 96, "A1 xo=%llu cp=%llu busy=%llu",
                      (unsigned long long)v.xo, (unsigned long long)v.cp, (unsigned long long)v.busy);
    if (control)
        count+=gaokun::dcvs::sample(*s->platform,rows+count,rc,mask,peak,v,ns/1000);
    return count;
}
