// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunWifiProbe.cpp: Kernel wrapper for W1/W2 WCN6855 PCIe4 / MHI / BHI
// probe on Huawei MateBook E Go (SC8280XP). Strictly boot-arg gated:
//   gaokun-wifi=1  -> pure read-only probe (zero writes, existing ATU only)
//   gaokun-wifi=2  -> reversible EP MSE-only toggle (BME=0, zero DMA/SMMU/ATU
//                     writes) to read BAR0 MHI/BHI, then restores EP command.
// Default off (0). Never sets BME, never allocates DMA, never modifies BAR0/ASPM.
#include "GaokunWifiProbe.h"
#include "GaokunWifiSmmu.h"
#include "GaokunReadBus.h"
extern "C" void gaokun_wifi_inventory(char *,size_t);
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

namespace {

static_assert(GaokunWifi::Smmu::kWifiSid == GaokunWifi::kExpectedSid);
static_assert(GaokunWifi::Smmu::kWifiL1 == 0x601U);

// Strictly scoped CFG0 command-register writer for W2 (gaokun-wifi=2).
// Can ONLY map kCfgBase/kCfgSize and ONLY write offset 0x04 with BME=0.
struct CfgCommandBus {
    IOMemoryMap *window = nullptr;
    ~CfgCommandBus() {
        if (window) window->release();
    }
    bool map(uint32_t address, uint32_t length) {
        if (address != GaokunWifi::kCfgBase || length != GaokunWifi::kCfgSize) return false;
        if (window) {
            window->release();
            window = nullptr;
        }
        IODeviceMemory *mem = IODeviceMemory::withRange(address, length);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        return window && window->getVirtualAddress() && window->getPhysicalAddress() == address &&
               window->getLength() == length &&
               (window->getMapOptions() & kIOMapCacheMask) == kIOMapInhibitCache;
    }
    uint32_t read(unsigned offset) const {
        if (!window || (offset & 3U) || uint64_t(offset) + 4 > window->getLength()) return UINT32_MAX;
        const auto v = reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void write(unsigned offset, uint32_t value) {
        // Hard hardware-enforced guard: only PCI Command (0x04), never BME, never upper bits.
        if (!window || offset != 0x04U || (value & GaokunWifi::kCmdBme) || (value & ~0xffffU)) return;
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset / 4U] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

// Strictly scoped DBI ATU0 writer for W2 (gaokun-wifi=2).
// Can ONLY map kDbiBase/kDbiSize and ONLY write ATU0 offsets [0x1000, 0x1024].
struct DbiAtu0Bus {
    IOMemoryMap *window = nullptr;
    ~DbiAtu0Bus() {
        if (window) window->release();
    }
    bool map(uint32_t address, uint32_t length) {
        if (address != GaokunWifi::kDbiBase || length != GaokunWifi::kDbiSize) return false;
        if (window) {
            window->release();
            window = nullptr;
        }
        IODeviceMemory *mem = IODeviceMemory::withRange(address, length);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        return window && window->getVirtualAddress() && window->getPhysicalAddress() == address &&
               window->getLength() == length &&
               (window->getMapOptions() & kIOMapCacheMask) == kIOMapInhibitCache;
    }
    uint32_t read(unsigned offset) const {
        if (!window || (offset & 3U) || uint64_t(offset) + 4 > window->getLength()) return UINT32_MAX;
        const auto v = reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void write(unsigned offset, uint32_t value) {
        // Hard guard: ATU0 region only (0x1000..0x1024), never ATU1..7 or RC command.
        if (!window || (offset & 3U) || offset < 0x1000U || offset > 0x1024U) return;
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset / 4U] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool enabled(bool want) const {
        for (unsigned i = 0; i < 100U; ++i) {
            if (bool(read(0x1004U) & GaokunWifi::kOn) == want) return true;
            IODelay(10);
        }
        return false;
    }
};

char gInventory[96] = {};
GaokunWifi::Report gReport = {};
const char *gStatus = nullptr;
unsigned gMode = 0U;
constexpr char kPending[] = "pending";
char gSummary[256] = {};

void wifiProbeWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), gMode == 2U ? "gaokun-wifi-w2" : "gaokun-wifi-w1");
    {
        gaokun::ReadBus bus;
        gaokun_wifi_inventory(gInventory,sizeof(gInventory));
        const char *result = nullptr;
        if (gMode == 2U) {
            DbiAtu0Bus dbiAtu0;
            CfgCommandBus cfgWrite;
            result = GaokunWifi::probeWithEpMem(bus, dbiAtu0, cfgWrite, gReport);
        } else {
            result = GaokunWifi::probeReadOnly(bus, gReport);
        }
        GaokunWifi::formatLine(result, gReport, gSummary, sizeof(gSummary));
        IOLog("[GAOKUN-WIFI] mode=%u %s\n", gMode, gSummary);
        __atomic_store_n(&gStatus, result, __ATOMIC_RELEASE);
    }
    thread_terminate(current_thread());
}

} // namespace

extern "C" void gaokun_wifi_w1_probe(void);
extern "C" unsigned gaokun_wifi_w1_rows(char (*)[96]);
extern "C" void gaokun_wifi_w1_probe(void) {
    unsigned mode = 0U;
    if (!PE_parse_boot_argn("gaokun-wifi", &mode, sizeof(mode)) || (mode != 1U && mode != 2U))
        return;
    const char *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gStatus, &expected, kPending, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    gMode = mode;

    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(wifiProbeWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        __atomic_store_n(&gStatus, "thread", __ATOMIC_RELEASE);
    }
}

extern "C" unsigned gaokun_wifi_w1_rows(char (*rows)[96]) {
    const char *st = __atomic_load_n(&gStatus, __ATOMIC_ACQUIRE);
    if (!st) return 0;
    if (st == kPending) {
        snprintf(rows[0],96,"WIFI1 end=pending");
        return 1;
    }
    const auto &r=gReport;
    snprintf(rows[0],96,"WIFI1 end=%s pwr=%x clk=%x pins=%x rc=%x ep=%x",
             st,r.power,r.halted,r.pins,r.rcCommand,r.epCommand);
    snprintf(rows[1],96,"WIFI1 cfg=%x off=%x entry=%x link=%x atu=%x id=%x",
             r.sidCfg,r.sidOffset,r.sidEntry,r.link,r.windows,r.id);
    snprintf(rows[2],96,"WIFI1 bar=%x pa=%x bytes=%x ver=%x stat=%x",
             r.bar,r.mapped,r.mapLen,r.mhiVer,r.mhiStat);
    snprintf(rows[3],96,"WIFI1 bhi=%x ee=%x status=%x soc=%x tempAtu=%u",
             r.bhiOff,r.bhiEe,r.bhiStat,r.tcsrSoc,r.temporary);
    if (!gInventory[0]) return 4;
    snprintf(rows[4],96,"%s",gInventory);
    return 5;
}
