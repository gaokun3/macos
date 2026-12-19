// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <stdint.h>

namespace gaokun {
struct ReadBus {
    ReadBus()=default;
    ReadBus(const ReadBus &)=delete;
    ReadBus &operator=(const ReadBus &)=delete;
    IOMemoryMap *window = nullptr;
    ~ReadBus() {
        if (window) window->release();
    }
    bool map(uint32_t address, uint32_t length) {
        if (window) {
            window->release();
            window = nullptr;
        }
        IODeviceMemory *mem = IODeviceMemory::withRange(address, length);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly) : nullptr;
        if (mem) mem->release();
        return window && window->getVirtualAddress() && window->getPhysicalAddress()==address &&
               window->getLength()==length && (window->getMapOptions() & kIOMapReadOnly) &&
               (window->getMapOptions() & kIOMapCacheMask)==kIOMapInhibitCache;
    }
    uint32_t read(unsigned offset) const {
        if (!window || (offset & 3U) || uint64_t(offset)+4 > window->getLength()) return UINT32_MAX;
        const auto v=reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
};
} // namespace gaokun
