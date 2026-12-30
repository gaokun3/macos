// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunPciePower.h"

namespace GaokunPciePower {
struct Window {
    IOMemoryMap *map;
    volatile const uint32_t *regs;
    bool bridge;

    bool open(uint64_t physical, bool root) {
        bridge=root;
        const unsigned bytes=bridge ? 0x2000 : 0x1000;
        auto *mem=IODeviceMemory::withRange(physical,bytes);
        if (!mem) return false;
        map=mem->map(kIOMapAnywhere|kIOMapInhibitCache|kIOMapReadOnly);
        mem->release();
        if (!map || map->getPhysicalAddress()!=physical || map->getLength()!=bytes ||
            (map->getMapOptions()&(kIOMapCacheMask|kIOMapReadOnly))!=(kIOMapInhibitCache|kIOMapReadOnly))
            return false;
        regs=reinterpret_cast<const volatile uint32_t *>(map->getVirtualAddress());
        return regs!=nullptr;
    }
    __attribute__((noinline)) uint32_t read(unsigned offset) const {
        if (!allowed(offset,bridge)) return UINT32_MAX;
        const uint32_t value=regs[offset/4];
        __asm__ volatile("dmb oshld" ::: "memory");
        return value;
    }
};
static Window windows[4];
static uint32_t state;
static constexpr uint32_t WifiDbi=0x30000000, WifiCfg=0x30100000;

static __attribute__((noinline)) uint32_t snapshot() {
    const uint32_t n=sample(windows[0],windows[1],false,GaokunNvme::kCfg);
    const uint32_t w=sample(windows[2],windows[3],true,WifiCfg);
    return n|(w<<16);
}

// One-shot. No mapping, logging, allocation or polling on the last CPU.
// A clear Transactions Pending bit alone cannot prove DMA quiescence.
static __attribute__((noinline)) bool arm() {
    if (__atomic_load_n(&state,__ATOMIC_ACQUIRE)) return false;
    if (windows[0].open(GaokunNvme::kDbi,true) && windows[1].open(GaokunNvme::kCfg,false) &&
        windows[2].open(WifiDbi,true) && windows[3].open(WifiCfg,false)) {
        const uint32_t initial=snapshot();
        if ((initial&0xc3c3c3c3u)==0x40404040u) {
            __atomic_store_n(&state,initial,__ATOMIC_RELEASE);
            return true;
        }
    }
    for (auto &w:windows) {
        if (w.map) w.map->release();
        w={};
    }
    return false;
}

static __attribute__((noinline)) void capture() {
    if (__atomic_load_n(&state,__ATOMIC_ACQUIRE))
        __atomic_store_n(&state,snapshot(),__ATOMIC_RELEASE);
}
}
