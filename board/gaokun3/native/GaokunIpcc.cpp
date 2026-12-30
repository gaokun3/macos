// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single-TU kernel owner of SC8280XP Qualcomm IPCC (0x00408000, INTID 261)
// multi-client doorbell demux and APPS-serialized TCSR mutex 3 (0x01F43000).
//
// Invariants:
//   - Lazy-mapped on first client/mutex use: zero MMIO maps, writes, or SPI
//     attachments during daily boots without DSP attach or Stage 1 read-only surveys.
//   - Single armcpu_spi_attach(261, false, ...) + single 0x00408000 map shared
//     across LPASS (ADSP), SLPI, and any future MPROC clients.
//   - Primary-IRQ dispatch is 100% lock-free and allocation-free.
//   - Every MMIO access uses a single arm64 ldr/str instruction without writeback
//     (Gunyah hypervisor ISV=1 rule; verified by check-mmio-access.py).
#include "GaokunIpcc.h"

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOReturn.h>
#include <sys/errno.h>

extern "C" IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *),
                                      void *context, uint32_t *readback, uint64_t *router);

namespace {

using namespace gaokun::ipcc;

static_assert(EINVAL == 22 && EBUSY == 16, "freestanding Demux errno parity");

// Gunyah-safe single-instruction MMIO accessors (matching ArmCpu.cpp).
struct KernelMmioIo {
    uintptr_t base;
    size_t len;

    uint32_t read32(uint32_t off) const {
        if (!base || (off & 3U) != 0U || static_cast<size_t>(off) + 4U > len) {
            return UINT32_MAX;
        }
        uint32_t val = 0U;
        __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(base + off) : "memory");
        return val;
    }

    void write32(uint32_t off, uint32_t val) const {
        if (!base || (off & 3U) != 0U || static_cast<size_t>(off) + 4U > len) {
            return;
        }
        __asm__ volatile("str %w0, [%1]" :: "r"(val), "r"(base + off) : "memory");
    }

    static void barrier() {
        __asm__ volatile("dsb sy" ::: "memory");
    }

    static void delayUs(unsigned us) {
        IODelay(us);
    }
};

struct KernelIOLock {
    IOLock *handle;
    void lock() const { IOLockLock(handle); }
    void unlock() const { IOLockUnlock(handle); }
};

IOLock *gIpccLock = nullptr;
IOLock *gTcsrLock = nullptr;
IOMemoryMap *gIpccMap = nullptr;
IOMemoryMap *gTcsrMap = nullptr;
uintptr_t gIpccVa = 0U;
uintptr_t gTcsrVa = 0U;
bool gIrqAttached = false;

Demux gDemux{};
TcsrMutex gTcsr{};

// Race-free lazy IOLock allocation (matches ArmCpu.cpp spiRegistrationLock).
IOLock *ensureLock(IOLock **slot) {
    IOLock *lock = __atomic_load_n(slot, __ATOMIC_ACQUIRE);
    if (lock != nullptr) return lock;
    IOLock *candidate = IOLockAlloc();
    if (candidate == nullptr) return nullptr;
    if (!__atomic_compare_exchange_n(slot, &lock, candidate, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        IOLockFree(candidate);
        return lock;
    }
    return candidate;
}

bool mapDevicePage(IOMemoryMap *&mapOut, uint64_t pa, size_t len) {
    if (mapOut != nullptr) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, len);
    IOMemoryMap *m = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!m || !m->getVirtualAddress() || m->getLength() != len ||
        m->getPhysicalAddress() != pa ||
        (m->getMapOptions() & kIOMapCacheMask) != kIOMapInhibitCache) {
        OSSafeReleaseNULL(m);
        return false;
    }
    mapOut = m;
    return true;
}

uintptr_t ensureTcsrMapped(IOLock *lock) {
    uintptr_t va = __atomic_load_n(&gTcsrVa, __ATOMIC_ACQUIRE);
    if (va != 0U) return va;
    IOLockLock(lock);
    va = __atomic_load_n(&gTcsrVa, __ATOMIC_RELAXED);
    if (va == 0U && mapDevicePage(gTcsrMap, kTcsrMutex3Base, kTcsrMutexLen)) {
        va = static_cast<uintptr_t>(gTcsrMap->getVirtualAddress());
        __atomic_store_n(&gTcsrVa, va, __ATOMIC_RELEASE);
    }
    IOLockUnlock(lock);
    return va;
}

void ipccIrqEntry(void *) {
    const uintptr_t va = __atomic_load_n(&gIpccVa, __ATOMIC_ACQUIRE);
    if (va == 0U) return;
    KernelMmioIo io{va, kIpccLen};
    (void)gDemux.handleIrq(io);
}

} // namespace

namespace gaokun::ipcc {

int registerClient(uint16_t client, ClientHandler handler, void *ctx) {
    if (client >= kMaxClients || handler == nullptr) return -EINVAL;
    IOLock *lock = ensureLock(&gIpccLock);
    if (!lock) return -ENOMEM;

    IOLockLock(lock);
    uintptr_t va = __atomic_load_n(&gIpccVa, __ATOMIC_RELAXED);
    if (va == 0U) {
        if (!mapDevicePage(gIpccMap, kIpccBase, kIpccLen)) {
            IOLockUnlock(lock);
            return -ENOMEM;
        }
        va = static_cast<uintptr_t>(gIpccMap->getVirtualAddress());
        __atomic_store_n(&gIpccVa, va, __ATOMIC_RELEASE);
    }

    bool fresh = false;
    const int rc = gDemux.registerClientLocked(client, handler, ctx, &fresh);
    if (rc != 0) {
        IOLockUnlock(lock);
        return rc;
    }

    if (!gIrqAttached) {
        if (armcpu_spi_attach(kIpccIntId, false, ipccIrqEntry, nullptr, nullptr, nullptr) !=
            kIOReturnSuccess) {
            if (fresh) gDemux.rollbackClientLocked(client);
            IOLockUnlock(lock);
            return -EIO;
        }
        gIrqAttached = true;
    }

    IOLockUnlock(lock);
    return 0;
}

bool enableSignal(uint16_t client, uint16_t signal) {
    const uintptr_t va = __atomic_load_n(&gIpccVa, __ATOMIC_ACQUIRE);
    if (va == 0U) return false;
    KernelMmioIo io{va, kIpccLen};
    return gDemux.enableSignal(io, client, signal);
}

bool disableSignal(uint16_t client, uint16_t signal) {
    const uintptr_t va = __atomic_load_n(&gIpccVa, __ATOMIC_ACQUIRE);
    if (va == 0U) return false;
    KernelMmioIo io{va, kIpccLen};
    return gDemux.disableSignal(io, client, signal);
}

bool send(uint16_t proto, uint16_t client, uint16_t signal) {
    const uintptr_t va = __atomic_load_n(&gIpccVa, __ATOMIC_ACQUIRE);
    if (va == 0U) return false;
    KernelMmioIo io{va, kIpccLen};
    return gDemux.send(io, proto, client, signal);
}

bool ensureSmemMutex() {
    IOLock *lock = ensureLock(&gTcsrLock);
    if (!lock) return false;
    return ensureTcsrMapped(lock) != 0U;
}

bool lockSmemMutex() {
    IOLock *lock = ensureLock(&gTcsrLock);
    if (!lock) return false;
    const uintptr_t va = ensureTcsrMapped(lock);
    if (va == 0U) return false;
    KernelIOLock guard{lock};
    KernelMmioIo io{va, kTcsrMutexLen};
    return gTcsr.lock(guard, io);
}

void unlockSmemMutex() {
    IOLock *lock = __atomic_load_n(&gTcsrLock, __ATOMIC_ACQUIRE);
    const uintptr_t va = __atomic_load_n(&gTcsrVa, __ATOMIC_ACQUIRE);
    if (!lock || va == 0U) return;
    KernelIOLock guard{lock};
    KernelMmioIo io{va, kTcsrMutexLen};
    gTcsr.unlock(guard, io);
}

void getStats(Stats &out, uint16_t client) {
    out.irqCalls = __atomic_load_n(&gDemux.irqCalls, __ATOMIC_RELAXED);
    out.drained = __atomic_load_n(&gDemux.drained, __ATOMIC_RELAXED);
    out.unclaimed = __atomic_load_n(&gDemux.unclaimed, __ATOMIC_RELAXED);
    out.clientIrqs = gDemux.clientIrqCount(client);
    out.tcsrLocks = __atomic_load_n(&gTcsr.locks, __ATOMIC_RELAXED);
    out.tcsrTimeouts = __atomic_load_n(&gTcsr.timeouts, __ATOMIC_RELAXED);
}

} // namespace gaokun::ipcc
