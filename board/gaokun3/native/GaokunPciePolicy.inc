// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunPciePolicy.h"

namespace GaokunPciePolicy {
// Same debug counters as qcom_pcie_link_transition_count in pcie-qcom.c.
// Access these only on an explicit desktop read, never during early wake.
struct Bus {
    volatile const uint32_t *regs;
    bool counters;
    __attribute__((noinline)) uint32_t read(unsigned reg) const {
        if (!allowed(reg,counters)) return UINT32_MAX;
        const uint32_t value=regs[reg/4];
        __asm__ volatile("dmb oshld" ::: "memory");
        return value;
    }
};
static __attribute__((noinline)) bool capture(bool wifi,bool counters,Sample &s) {
    const uint64_t base=counters ? (wifi ? 0x01c03000u : 0x01c23000u)
                                 : (wifi ? 0x30000000u : GaokunNvme::kDbi);
    auto *mem=IODeviceMemory::withRange(base,0x1000);
    if (!mem) return false;
    auto *map=mem->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly);
    mem->release();
    if (!map) return false;
    Bus bus{reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress()),counters};
    const bool ok=bus.regs && map->getPhysicalAddress()==base && map->getLength()==0x1000 &&
        (map->getMapOptions()&(kIOMapCacheMask|kIOMapReadOnly))==(kIOMapInhibitCache|kIOMapReadOnly) &&
        (counters ? transitions(bus,s) : root(bus,wifi,s));
    map->release();
    return ok;
}

static unsigned observe(bool wifi,Sample &s) {
    if (!capture(wifi,false,s)) return 0;
    if (!capture(wifi,true,s)) return 1;
    return 2;
}
}
extern "C" int gaokun_pcie_read(char *,size_t);
extern "C" int gaokun_pcie_read(char *text,size_t cap) {
    using namespace GaokunPciePolicy;
    thread_t empty=THREAD_NULL;
    if (!gaokun_nap_native() ||
        !__atomic_compare_exchange_n(&napOwner,&empty,current_thread(),false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return 0;
    const auto phase=gNap.phase(0);
    const bool ready=(phase==GaokunNap::Idle || phase==GaokunNap::Returned) && gaokun_desktop_live();
    Sample n{},w{};
    const unsigned a=ready ? observe(false,n) : 0;
    const unsigned b=ready ? observe(true,w) : 0;
    __atomic_store_n(&napOwner,THREAD_NULL,__ATOMIC_RELEASE);
    if (!ready) return 0;
    const int len=snprintf(text,cap,"v=1 nvme=%u aspm=%u sub=%u link=%u counts=%u/%u/%u/%u "
        "wifi=%u aspm=%u sub=%u link=%u counts=%u/%u/%u/%u",
        a,n.aspm,n.sub,n.ltssm,n.l1,n.l11,n.l12,n.l2,
        b,w.aspm,w.sub,w.ltssm,w.l1,w.l11,w.l12,w.l2);
    return len>0 && size_t(len)<cap ? len+1 : 0;
}
