// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunRscSleep.h"

namespace GaokunRscSleep {
struct Bus {
    const volatile uint32_t *regs;
    __attribute__((noinline)) bool read(unsigned offset,uint32_t &out) const {
        if (!allowed(offset)) return false;
        out=regs[offset/4];
        __asm__ volatile("dmb oshld" ::: "memory");
        return true;
    }
};
static __attribute__((noinline)) bool capture(Sample &sample) {
    auto *mem=IODeviceMemory::withRange(Base,Bytes);
    if (!mem) return false;
    auto *map=mem->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly);
    mem->release();
    if (!map) return false;
    Bus bus{reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress())};
    const bool ok=bus.regs && map->getPhysicalAddress()==Base && map->getLength()==Bytes &&
        (map->getMapOptions()&(kIOMapCacheMask|kIOMapReadOnly))==(kIOMapInhibitCache|kIOMapReadOnly) &&
        snapshot(bus,sample);
    map->release();
    return ok;
}
}

// ArmCpu caches feature queries during diagnostics or an SMC nap trial. An unanswered
// query has no bearing on feature support. Never invoke firmware here.
extern "C" volatile int32_t armcpu_psci[4];
extern "C" uint32_t gaokun_resume_check;
extern "C" int gaokun_rsc_sleep_read(char *,size_t);
extern "C" int gaokun_rsc_sleep_read(char *text,size_t cap) {
    thread_t empty=THREAD_NULL;
    if (!gaokun_nap_native() ||
        !__atomic_compare_exchange_n(&napOwner,&empty,current_thread(),false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 0;
    const auto phase=gNap.phase(0);
    GaokunRscSleep::Sample s{};
    const bool ok=(phase==GaokunNap::Idle || phase==GaokunNap::Returned) &&
        gaokun_desktop_live() && GaokunRscSleep::capture(s);
    const unsigned resume=__atomic_load_n(&gaokun_resume_check,__ATOMIC_ACQUIRE);
    __atomic_store_n(&napOwner,THREAD_NULL,__ATOMIC_RELEASE);
    if (!ok) return 0;
    const auto *e=s.enable;
    const int queried=armcpu_psci[0];
    const int n=snprintf(text,cap,
        "v=1 solver=%u active=%x/%x sleep=%x/%x/%x wake=%x/%x/%x "
        "psci_queries=%d version=%d suspend=%d set_mode=%d spi_words=%u resume=%x",
        s.solver,e[0],e[1],e[2],e[3],e[4],e[5],e[6],e[7],queried,
        queried>=1 ? armcpu_psci[1] : -999,queried==2 ? armcpu_psci[2] : -999,
        queried==2 ? armcpu_psci[3] : -999,resume>>16,resume&65535u);
    return n>0 && size_t(n)<cap ? n+1 : 0;
}
