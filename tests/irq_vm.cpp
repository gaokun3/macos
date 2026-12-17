// SPDX-License-Identifier: BSD-2-Clause-Patent
// Dedicated HVF kernel ONLY. QTest drives seven unassigned external GIC
// inputs, 160..166. The IRQ controller and ArmCpu paths run in the guest.
// A single synthetic RBBM status exercises the level acknowledgement.
#include <IOKit/IOLib.h>
#include "GaokunIrq.h"

extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);
extern "C" void gaokun_irq_vm(void);
extern "C" { uint32_t gaokun_irq_sample[10]; }

namespace {
using namespace gaokun;
constexpr uint32_t firstId = 192; // external SPI 160, INTID 192
Events e;
struct Sink { void (*call)(void *); void *arg; unsigned index; };
Sink sinks[lineCount];
uint32_t keep;

void signal(void *cookie) {
    auto &s = *static_cast<Sink *>(cookie);
    s.call(s.arg);
    __atomic_store_n(&gaokun_irq_sample[4], e.completed, __ATOMIC_RELAXED);
    __atomic_store_n(&gaokun_irq_sample[5], e.failed, __ATOMIC_RELAXED);
    __atomic_store_n(&gaokun_irq_sample[6], e.first, __ATOMIC_RELAXED);
    __atomic_store_n(&gaokun_irq_sample[7], e.masked, __ATOMIC_RELAXED);
    __atomic_fetch_add(&gaokun_irq_sample[8], 1u, __ATOMIC_RELAXED);
    __atomic_fetch_or(&gaokun_irq_sample[1], 1u << s.index, __ATOMIC_RELEASE);
}
int attach(uint32_t id, bool edge, void (*call)(void *), void *arg, uint32_t *r, uint64_t *router) {
    for (unsigned i=0;i<lineCount;++i) {
        if (gicIds[i]!=id) continue;
        sinks[i]={call,arg,i};
        return armcpu_spi_attach(firstId+i, edge, signal, &sinks[i], r, router);
    }
    return -1;
}
int mask(uint32_t id, bool disabled) {
    for (unsigned i=0;i<lineCount;++i) {
        if (gicIds[i]!=id) continue;
        if (!disabled || armcpu_spi_mask(firstId+i,true)) return -1;
        __atomic_fetch_or(&gaokun_irq_sample[2], 1u << i, __ATOMIC_RELEASE);
        return 0;
    }
    return -1;
}
int readReg(void *cookie, size_t off, uint32_t *v) {
    if (!keep) return -1;
    if (cookie==&e.gmu && off==4*0x9310) { *v=0; return 0; }
    if (cookie==&e.gpu && off==4*0x201) { *v=1u<<20; return 0; }
    return -1;
}
int writeReg(void *cookie, size_t off, uint32_t v) {
    if (cookie==&e.gmu && off==4*0x50c3 && v <= 1) {
        gaokun_irq_sample[9] = keep = v;
        return 0;
    }
    if (cookie!=&e.gpu || off!=4*0x37 || v!=(1u<<20) || !keep) return -1;
    // QTest keeps this virtual pin high until the host observes completion.
    if (mask(gicIds[0],true)) return -1;
    __atomic_fetch_add(&gaokun_irq_sample[3],1u,__ATOMIC_RELEASE);
    return 0;
}
int barrier(void *) { __asm__ volatile("dsb sy" ::: "memory"); return 0; }
}
extern "C" void gaokun_irq_vm(void) {
    e.gpu={&e.gpu,0x40000,readReg,nullptr,writeReg,nullptr,barrier};
    e.gmu={&e.gmu,0x26000,readReg,nullptr,writeReg,nullptr,barrier};
    e.mask=mask;
    e.attach=attach;
    int rc = armEvents(e,Step::Translation);
    if (!rc) rc=armEvents(e,Step::Gmu);
    if (!rc) rc=armEvents(e,Step::CpPrepare);
    __atomic_store_n(&gaokun_irq_sample[0],rc ? uint32_t(rc) : e.installed,__ATOMIC_RELEASE);
    IOLog("GaokunA690: HVF IRQ routes=%x rc=%d\n",e.installed,rc);
}
