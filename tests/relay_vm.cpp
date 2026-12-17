// SPDX-License-Identifier: BSD-2-Clause-Patent
// Only compiled for this HVF test. The host transfers ONE fixed PM4 workload
// to p12's MSM driver and returns a 4 KiB result via the virtual machine.
// No physical GPU registers, firmware, EFI, or user submissions.
#include <IOKit/IOLib.h>
#include <kern/clock.h>
#include <kern/sched_prim.h>
#include <mach/mach_time.h>
#include "GaokunResources.h"
#include "pm4_relay.h"

extern "C" IOReturn armcpu_spi_attach(uint32_t, bool, void (*)(void *), void *, uint32_t *, uint64_t *);
extern "C" IOReturn armcpu_spi_mask(uint32_t, bool);
extern "C" { uint32_t gaokun_relay_state[10]; }

namespace {
constexpr uint32_t line = 192; // QEMU virt only, external pin 160
void complete(void *) {
    const auto ok = armcpu_spi_mask(line,true)==kIOReturnSuccess;
    __atomic_store_n(&gaokun_relay_state[5],ok ? 1u : 2u,__ATOMIC_RELEASE);
    thread_wakeup(event_t(gaokun_relay_state));
}
void state(uint32_t code) {
    __atomic_store_n(&gaokun_relay_state[0],code,__ATOMIC_RELEASE);
}
} // namespace

namespace gaokun {
void relayVm(const Device &d);
void relayVm(const Device &d) {
    const auto &c=d.in.command;
    if (d.step!=Step::Prepared || d.claimed || c.bytes!=commandBytes ||
        !d.bank[0].audit.complete || !d.bank[1].audit.complete) { state(10); return; }
    const uint64_t at=scratchVa-ringVa;
    Span commands{c.cpu,c.pa,32768};
    Span scratch{static_cast<uint8_t *>(c.cpu)+at,c.pa+at,4096};
    auto *program=static_cast<GkBatch *>(commands.cpu);
    auto *page=static_cast<volatile uint32_t *>(scratch.cpu);
    const uint32_t tag=uint32_t(mach_absolute_time() & 0xffffff) | 1;
    if (relay_encode(program,tag)) { state(11); return; }
    gk_seed(page);
    if (syncOwned(d.in,commands,false) || syncOwned(d.in,scratch,false)) { state(12); return; }
    uint32_t bits=0;
    if (armcpu_spi_attach(line,false,complete,nullptr,&bits,nullptr) || (bits&6)!=2) {
        state(13); return;
    }
    auto *s=gaokun_relay_state;
    s[1]=uint32_t(c.pa);
    s[2]=uint32_t(c.pa>>32);
    s[3]=tag;
    s[4]=sizeof(GkBatch);
    uint64_t deadline=0;
    clock_interval_to_deadline(45,1000000000,&deadline);
    if (assert_wait_deadline(event_t(s),THREAD_UNINT,deadline)!=THREAD_WAITING) { state(14);return; }
    state(1);
    if (thread_block(THREAD_CONTINUE_NULL)!=THREAD_AWAKENED ||
        __atomic_load_n(&s[5],__ATOMIC_ACQUIRE)!=1) {
        armcpu_spi_mask(line,true);
        state(15); return;
    }
    if (syncOwned(d.in,scratch,true)) { state(16);return; }
    GkCheck check{};
    const int bad=relay_verify(page,tag,&check);
    s[6]=check.src_errors;
    s[7]=check.dst_errors;
    s[8]=check.guard_errors;
    s[9]=page[GkDst];
    IOLog("GaokunA690: relay tag=%x words=%u errors=%u/%u/%u first=%x\n",
          tag,GkWords,s[6],s[7],s[8],s[9]);
    state(bad ? 17u : 2u);
}
} // namespace gaokun
