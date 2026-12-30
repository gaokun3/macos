// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (gaokun3) Phase L1 staged LLCC slice & Adreno 690 GBIF CX activation.
//
// - Opt-in only via boot-arg `gk-llcc=<0|1|2|3>` (default `0` = 0 B daily args delta,
//   zero MMIO maps, zero reads, zero writes).
// - All RO accesses map 1x 4 KiB page via `gaokun::ReadBus` (`kIOMapReadOnly` +
//   `kIOMapInhibitCache`) checked against `isAllowedLlccRoPage`/`isAllowedLlccRoOffset`.
// - RW accesses (`mode >= 1` only) map 1x 4 KiB page via stack-scoped RAII `LlccRwBus`
//   (`kIOMapInhibitCache`), strictly checked against stage-gated
//   `isAllowedLlccRwPage`/`isAllowedLlccRwWriteOffset`, and unmap immediately on return.
// - Atomic one-shot init (`0 -> 1 -> 2`) guarantees order-independent serialization
//   between `gaokun_session_start()` and GPU `startHardware()`: GPU GBIF CX writes
//   (`0x3c01`/`0x3c02`) can NEVER run before LLCC slice 12 (`LLCC_GPU`) is verified ACTIVE.
// - Post-IFPC GPU readback (`gaokun_llcc_gpu_ifpc`) is strictly O(1) lock-free RO with
//   zero writes, zero locks, zero allocations, and zero IOLog on the GPU wake path.
#include "GaokunLlcc.h"
#include "GaokunReadBus.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <pexpert/pexpert.h>

extern "C" {
int      gaokun_llcc_sysctl_anchor(void);
uint32_t gaokun_llcc_mode(void);
void     gaokun_llcc_start(void);
void     gaokun_llcc_gpu_cold(int (*read32)(void *, uint32_t, uint32_t *),
                              int (*write32)(void *, uint32_t, uint32_t),
                              void *cookie);
void     gaokun_llcc_gpu_ifpc(int (*read32)(void *, uint32_t, uint32_t *),
                              void *cookie, uint32_t gxOff);
int      gaokun_llcc_read(char *out, size_t cap);
}

namespace {
using namespace gaokun::llcc;

constexpr uint32_t kModeUninit = 0xffffffffu;
volatile uint32_t gCachedMode = kModeUninit;

// Single-shot publication states: 0 = empty, 1 = writing, 2 = published.
volatile uint32_t gLlccState    = 0u;
volatile uint32_t gGpuColdState = 0u;
volatile uint32_t gGpuIfpcState = 0u;

LlccState     gLlccData{};
GpuGbifState  gGpuColdData{};
GpuIfpcSample gGpuIfpcData{};

uint8_t loadMode() {
    uint32_t cached = __atomic_load_n(&gCachedMode, __ATOMIC_ACQUIRE);
    if (cached != kModeUninit)
        return uint8_t(cached);
    uint32_t raw = 0u;
    const uint8_t mode = PE_parse_boot_argn("gk-llcc", &raw, sizeof(raw))
                             ? sanitizeMode(raw)
                             : kModeOff;
    __atomic_store_n(&gCachedMode, uint32_t(mode), __ATOMIC_RELEASE);
    return mode;
}

// Stack-scoped RAII 4 KiB RW window for llcc_broadcast_base pages only (unmapped immediately).
struct LlccRwBus {
    IOMemoryMap *window = nullptr;
    volatile uint32_t *regs = nullptr;
    ~LlccRwBus() {
        if (window) window->release();
    }
    bool map(uint32_t pagePa) {
        IODeviceMemory *mem = IODeviceMemory::withRange(pagePa, kPageBytes);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        if (!window || !window->getVirtualAddress() ||
            window->getPhysicalAddress() != pagePa ||
            window->getLength() != kPageBytes ||
            (window->getMapOptions() & kIOMapCacheMask) != kIOMapInhibitCache)
            return false;
        regs = reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress());
        return true;
    }
    void write(uint32_t offInPage, uint32_t val) const {
        regs[offInPage / 4u] = val;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

bool readLlccRo(void *, uint32_t pagePa, uint32_t offInPage, uint32_t *val) {
    if (!val || (pagePa & (kPageBytes - 1u)) != 0u)
        return false;
    if (!isAllowedLlccRoPage(pagePa) || !isAllowedLlccRoOffset(pagePa, offInPage))
        return false;
    gaokun::ReadBus bus;
    if (!bus.map(pagePa, kPageBytes))
        return false;
    *val = bus.read(offInPage);
    return true;
}

bool writeLlccRw(void *, uint8_t mode, uint32_t pagePa, uint32_t offInPage, uint32_t val) {
    if ((pagePa & (kPageBytes - 1u)) != 0u)
        return false;
    if (!isAllowedLlccRwPage(mode, pagePa) || !isAllowedLlccRwWriteOffset(mode, pagePa, offInPage))
        return false;
    LlccRwBus bus;
    if (!bus.map(pagePa))
        return false;
    bus.write(offInPage, val);
    return true;
}

void delayUs(void *, uint32_t us) {
    if (us) IODelay(us);
}

// Order-independent one-shot LLCC activation serialized across session & GPU boot threads.
bool ensureLlccInitialized(uint8_t mode) {
    if (mode == kModeOff)
        return false;
    if (__atomic_load_n(&gLlccState, __ATOMIC_ACQUIRE) == 2u)
        return true;
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&gLlccState, &expected, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
        const LlccIo io{nullptr, readLlccRo, writeLlccRw, delayUs};
        (void)activateLlcc(mode, io, gLlccData);
        __atomic_store_n(&gLlccState, 2u, __ATOMIC_RELEASE);
        return true;
    }
    // Wait up to 200 ms for the winning boot thread to finish (<1 ms typical).
    for (unsigned tries = 0u; tries < 200u; ++tries) {
        if (__atomic_load_n(&gLlccState, __ATOMIC_ACQUIRE) == 2u)
            return true;
        IOSleep(1);
    }
    return __atomic_load_n(&gLlccState, __ATOMIC_ACQUIRE) == 2u;
}

Snapshot captureSnapshot() {
    Snapshot snap{};
    snap.mode = loadMode();
    if (__atomic_load_n(&gLlccState, __ATOMIC_ACQUIRE) == 2u)
        snap.llcc = gLlccData;
    if (__atomic_load_n(&gGpuColdState, __ATOMIC_ACQUIRE) == 2u)
        snap.gpu = gGpuColdData;
    if (__atomic_load_n(&gGpuIfpcState, __ATOMIC_ACQUIRE) == 2u)
        snap.ifpc = gGpuIfpcData;
    return snap;
}

} // namespace

extern "C" uint32_t gaokun_llcc_mode(void) {
    return uint32_t(loadMode());
}

extern "C" void gaokun_llcc_start(void) {
    (void)gaokun_llcc_sysctl_anchor();
    const uint8_t mode = loadMode();
    if (mode == kModeOff)
        return;
    (void)ensureLlccInitialized(mode);
    char line[kFormatBufBytes];
    if (gaokun_llcc_read(line, sizeof(line)) > 0)
        IOLog("GaokunLlcc: %s\n", line);
}

extern "C" void gaokun_llcc_gpu_cold(int (*read32)(void *, uint32_t, uint32_t *),
                                     int (*write32)(void *, uint32_t, uint32_t),
                                     void *cookie) {
    const uint8_t mode = loadMode();
    if (mode == kModeOff)
        return;
    const bool llccReady = ensureLlccInitialized(mode);
    const bool gpuSliceActive = llccReady && isSliceVerifiedActive(gLlccData, kScidGpu);
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gGpuColdState, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    const GpuIo io{cookie, read32, write32};
    (void)configureGpuGbif(mode, gpuSliceActive, io, gGpuColdData);
    __atomic_store_n(&gGpuColdState, 2u, __ATOMIC_RELEASE);
    char line[kFormatBufBytes];
    if (gaokun_llcc_read(line, sizeof(line)) > 0)
        IOLog("GaokunLlcc: %s\n", line);
}

extern "C" void gaokun_llcc_gpu_ifpc(int (*read32)(void *, uint32_t, uint32_t *),
                                     void *cookie, uint32_t gxOff) {
    if (loadMode() == kModeOff || gxOff == 0u)
        return;
    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gGpuIfpcState, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_RELAXED))
        return;
    // Pure O(1) read + store: no writes, no locks, no allocations, no IOLog on GPU wake path.
    (void)sampleGpuPostIfpc(read32, cookie, gxOff, gGpuIfpcData);
    __atomic_store_n(&gGpuIfpcState, 2u, __ATOMIC_RELEASE);
}

extern "C" int gaokun_llcc_read(char *out, size_t cap) {
    const Snapshot snap = captureSnapshot();
    return formatStatus(out, cap, snap);
}
