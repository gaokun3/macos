// SPDX-License-Identifier: BSD-2-Clause-Patent
// Read only the three sleep records. Never enter from an interrupt or PM callback.
#include "GaokunRpmhStats.h"

namespace {
struct RpmhReadBus {
    static constexpr uint64_t base = 0x0c3f0000;
    static constexpr unsigned bytes = 0x400;
    IOMemoryMap *window = nullptr;
    ~RpmhReadBus() { if (window) window->release(); }

    bool map() {
        IODeviceMemory *mem = IODeviceMemory::withRange(base, bytes);
        if (!mem) return false;
        window = mem->map(kIOMapAnywhere | kIOMapInhibitCache | kIOMapReadOnly);
        mem->release();
        return window && window->getVirtualAddress() &&
               window->getPhysicalAddress() == base && window->getLength() == bytes &&
               (window->getMapOptions() & (kIOMapCacheMask | kIOMapReadOnly)) ==
                   (kIOMapInhibitCache | kIOMapReadOnly);
    }

    uint64_t counter() const {
        uint64_t tick;
        __asm__ volatile("dsb oshld\n\tisb\n\tmrs %0, cntvct_el0\n\tisb" : "=r"(tick) :: "memory");
        return tick;
    }

    bool read32(unsigned offset, uint32_t &value) const {
        using namespace GaokunRpmh;
        static_assert(kBase + Modes * kStride <= bytes, "RPMh stats outside SRAM");
        if (!window || offset < kBase || offset >= kBase + Modes * kStride || (offset & 3))
            return false;
        const auto *p = reinterpret_cast<const volatile uint32_t *>(window->getVirtualAddress());
        value = p[offset / 4];
        __asm__ volatile("dmb oshld" ::: "memory");
        return true;
    }
};
} // namespace

extern "C" bool gaokun_desktop_live(void);
extern "C" int gaokun_rpmh_read(char *, size_t);
static __attribute__((noinline)) int rpmhSnapshot(char *text, size_t cap) {
    using namespace GaokunRpmh;
    uint64_t hz;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(hz));
    if (hz != 19200000 || !gaokun_desktop_live()) return 0;
    RpmhReadBus bus;
    Snapshot s{};
    if (!bus.map()) return 0;
    if (!sample(bus, s)) return 0;
    const int n = snprintf(text, cap,
        "v=1 hz=19200000 start=%llu end=%llu aosd=%u/%llu cxsd=%u/%llu ddr=%u/%llu",
        (unsigned long long)s.begin, (unsigned long long)s.end,
        s.mode[Aosd].count, (unsigned long long)s.mode[Aosd].ticks,
        s.mode[Cxsd].count, (unsigned long long)s.mode[Cxsd].ticks,
        s.mode[Ddr].count, (unsigned long long)s.mode[Ddr].ticks);
    return n > 0 && size_t(n) < cap ? n + 1 : 0;
}

// Use the same admission slot as display sampling, sleep and cover recovery.
extern "C" int gaokun_rpmh_read(char *text, size_t cap) {
    thread_t empty = THREAD_NULL;
    if (!gaokun_nap_native() ||
        !__atomic_compare_exchange_n(&napOwner, &empty, current_thread(), false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return 0;
    const auto phase = gNap.phase(0);
    const int n = (phase == GaokunNap::Idle || phase == GaokunNap::Returned)
        ? rpmhSnapshot(text, cap) : 0;
    __atomic_store_n(&napOwner, THREAD_NULL, __ATOMIC_RELEASE);
    return n;
}
