// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunRscEdge.h"
#include "GaokunLinkSample.inc"
#include "GaokunPciePower.inc"
#include "GaokunWakeMsi.h"

namespace GaokunWakeMsi {
struct Bank {
    volatile const uint32_t *regs;
    __attribute__((noinline)) uint32_t read(unsigned off) const {
        if (!allowed(off)) return UINT32_MAX;
        const uint32_t value=regs[off/4];
        __asm__ volatile("dmb oshld" ::: "memory");
        return value;
    }
};
static uint32_t state;
static Bank wifi;
static bool arm() {
    if (__atomic_load_n(&state,__ATOMIC_ACQUIRE)) return false;
    // pcpm owns this read-only mapping until reboot. Never read endpoint
    // config or a radio BAR here, including on the early resume path.
    if (!__atomic_load_n(&GaokunPciePower::state,__ATOMIC_ACQUIRE)) return false;
    const Bank bank{GaokunPciePower::windows[2].regs};
    if (!bank.regs) return false;
    const unsigned v=sample(bank);
    if (v==Invalid) return false;
    wifi=bank;
    __atomic_store_n(&state,v,__ATOMIC_RELEASE);
    return true;
}
static __attribute__((noinline)) void capture(bool after) {
    const unsigned old=__atomic_load_n(&state,__ATOMIC_ACQUIRE);
    if (!old) return;
    const unsigned next=advance(wifi,old,after);
    if (next!=old) __atomic_store_n(&state,next,__ATOMIC_RELEASE);
}
}


namespace GaokunRscSleep {
struct EdgeBus {
    volatile const uint32_t *regs;
    __attribute__((noinline)) bool read(unsigned offset,uint32_t &out) const {
        if (!edgeAllowed(offset)) return false;
        out=regs[offset/4];
        __asm__ volatile("dmb oshld" ::: "memory");
        return true;
    }
};
// The mapping is intentionally pinned until reboot. No IOKit calls or
// allocation on the CPU_OFF or physical reset paths.
static IOMemoryMap *edgeMap;
static EdgeBus edgeBus;
static uint32_t edgeStatus;

static bool prepareEdge() {
    if (edgeMap) return false;
    auto *mem=IODeviceMemory::withRange(Base,Bytes);
    if (!mem) return false;
    auto *map=mem->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly);
    mem->release();
    if (!map) return false;
    EdgeBus bus{reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress())};
    if (!bus.regs || map->getPhysicalAddress()!=Base || map->getLength()!=Bytes ||
        (map->getMapOptions()&(kIOMapCacheMask|kIOMapReadOnly))!=(kIOMapInhibitCache|kIOMapReadOnly) ||
        edgeSample(bus)==Invalid) {
        map->release();
        return false;
    }
    edgeMap=map;
    edgeBus=bus;
    __atomic_store_n(&edgeStatus,1u,__ATOMIC_RELEASE);
    return true;
}
}
extern "C" uint32_t gaokun_domain_check;
extern "C" int gaokun_tcs_request(int);
extern "C" int gaokun_tcs_request(int mode) {
    using namespace GaokunRscSleep;
    if (!mode) return int(__atomic_load_n(&edgeStatus,__ATOMIC_ACQUIRE));
    thread_t empty=THREAD_NULL;
    if (mode!=1 || !gaokun_nap_native() ||
        !__atomic_compare_exchange_n(&napOwner,&empty,current_thread(),false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return -1;
    const bool ok=__atomic_load_n(&gaokun_domain_check,__ATOMIC_ACQUIRE)==3 &&
        gNap.phase(0)==GaokunNap::Idle && !gNap.previous() &&
        (unsigned(gaokun_alarm_action(0))&0xffffffu)==3 && gaokun_desktop_live() && prepareEdge();
    __atomic_store_n(&napOwner,THREAD_NULL,__ATOMIC_RELEASE);
    return ok ? 0 : -1;
}

extern "C" int gaokun_links_request(int);
extern "C" int gaokun_links_request(int mode) {
    if (!mode) return int(__atomic_load_n(&GaokunLink::state,__ATOMIC_ACQUIRE));
    thread_t empty=THREAD_NULL;
    if (mode!=1 || !gaokun_nap_native() ||
        !__atomic_compare_exchange_n(&napOwner,&empty,current_thread(),false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return -1;
    const bool ok=__atomic_load_n(&gaokun_domain_check,__ATOMIC_ACQUIRE)==3 &&
        gNap.phase(0)==GaokunNap::Idle && !gNap.previous() &&
        (unsigned(gaokun_alarm_action(0))&0xffffffu)==3 && gaokun_desktop_live() &&
        gaokun_tcs_request(0)==1 && GaokunLink::arm();
    __atomic_store_n(&napOwner,THREAD_NULL,__ATOMIC_RELEASE);
    return ok ? 0 : -1;
}

extern "C" int gaokun_pcpm_request(int);
extern "C" int gaokun_pcpm_request(int mode) {
    if (!mode) return int(__atomic_load_n(&GaokunPciePower::state,__ATOMIC_ACQUIRE));
    thread_t empty=THREAD_NULL;
    if (mode!=1 || !gaokun_nap_native() ||
        !__atomic_compare_exchange_n(&napOwner,&empty,current_thread(),false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return -1;
    const bool ok=__atomic_load_n(&gaokun_domain_check,__ATOMIC_ACQUIRE)==3 &&
        gNap.phase(0)==GaokunNap::Idle && !gNap.previous() &&
        (unsigned(gaokun_alarm_action(0))&0xffffffu)==3 && gaokun_desktop_live() &&
        gaokun_tcs_request(0)==1 && gaokun_links_request(0)>0 && GaokunPciePower::arm();
    __atomic_store_n(&napOwner,THREAD_NULL,__ATOMIC_RELEASE);
    return ok ? 0 : -1;
}

extern "C" int gaokun_wmsi_request(int);
extern "C" int gaokun_wmsi_request(int mode) {
    if (!mode) return int(__atomic_load_n(&GaokunWakeMsi::state,__ATOMIC_ACQUIRE));
    thread_t empty=THREAD_NULL;
    if (mode!=1 || !gaokun_nap_native() ||
        !__atomic_compare_exchange_n(&napOwner,&empty,current_thread(),false,
                                     __ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE)) return -1;
    const bool ok=__atomic_load_n(&gaokun_domain_check,__ATOMIC_ACQUIRE)==3 &&
        gNap.phase(0)==GaokunNap::Idle && !gNap.previous() &&
        (unsigned(gaokun_alarm_action(0))&0xffffffu)==3 && gaokun_desktop_live() &&
        gaokun_tcs_request(0)==1 && gaokun_links_request(0)>0 && GaokunWakeMsi::arm();
    __atomic_store_n(&napOwner,THREAD_NULL,__ATOMIC_RELEASE);
    return ok ? 0 : -1;
}

extern "C" void gaokun_tcs_edge(unsigned);
extern "C" __attribute__((noinline)) void gaokun_tcs_edge(unsigned after) {
    using namespace GaokunRscSleep;
    const unsigned s=__atomic_load_n(&edgeStatus,__ATOMIC_ACQUIRE);
    if (after ? (s<Valid || s>Invalid) : s!=1) return;
    if (!after) {
        GaokunLink::capture();
        GaokunPciePower::capture();
        queueTrace.capture();
    }
    GaokunWakeMsi::capture(after!=0);
    const unsigned result=edgeSample(edgeBus);
    __atomic_store_n(&edgeStatus,after ? s|(result<<16) : result,__ATOMIC_RELEASE);
}
