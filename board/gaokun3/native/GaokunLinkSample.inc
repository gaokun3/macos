// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunLinkSample.h"

namespace GaokunLink {
struct Port {
    IOMemoryMap *map;
    volatile const uint32_t *regs;
    bool open(uint64_t physical) {
        auto *memory=IODeviceMemory::withRange(physical,0x1000);
        if (!memory) return false;
        map=memory->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly);
        memory->release();
        if (!map || map->getPhysicalAddress()!=physical || map->getLength()!=0x1000 ||
            (map->getMapOptions()&(kIOMapCacheMask|kIOMapReadOnly))!=(kIOMapInhibitCache|kIOMapReadOnly))
            return false;
        regs=reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress());
        return regs!=nullptr;
    }
    __attribute__((noinline)) uint32_t read(unsigned offset) const {
        if (offset!=Debug0 && offset!=Debug1) return UINT32_MAX;
        const uint32_t v=regs[offset/4];
        __asm__ volatile("dmb oshld" ::: "memory");
        return v;
    }
};
static Port ports[2];
static uint32_t state;

static __attribute__((noinline)) unsigned pair() {
    const unsigned nvme=stable(ports[0]);
    const unsigned wlan=stable(ports[1]);
    return nvme | (wlan<<8);
}

// Invoked only from a root request while napOwner is held. Pin the maps
// until reboot so the final CPU has no resource management work to do.
static bool arm() {
    if (__atomic_load_n(&state,__ATOMIC_ACQUIRE)) return false;
    if (ports[0].open(GaokunNvme::kDbi) && ports[1].open(0x30000000ULL)) {
        const unsigned v=pair();
        if (online(v&255) && online(v>>8)) {
            __atomic_store_n(&state,v,__ATOMIC_RELEASE);
            return true;
        }
    }
    for (auto &port:ports) {
        if (port.map) port.map->release();
        port={};
    }
    return false;
}

static __attribute__((noinline)) void capture() {
    const unsigned v=__atomic_load_n(&state,__ATOMIC_ACQUIRE);
    if (v && v<=0xffffu) __atomic_store_n(&state,v|(pair()<<16),__ATOMIC_RELEASE);
}
}
