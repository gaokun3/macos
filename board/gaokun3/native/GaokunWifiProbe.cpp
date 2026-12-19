// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunWifiProbe.cpp: Kernel wrapper for W1 read-only WCN6855 PCIe4 / MHI / BHI
// probe on Huawei MateBook E Go (SC8280XP). Strictly boot-arg gated:
//   gaokun-wifi=1  -> pure read-only probe (existing ATU mappings only)
// No temporary ATU fallback. Mode 2 is reserved and not reachable here.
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

// Share the checked PCIe identity, but never call W2 from this W1 worker.
static_assert(GaokunWifi::Smmu::kWifiSid == GaokunWifi::kExpectedSid);
static_assert(GaokunWifi::Smmu::kWifiL1 == 0x601U);

char gInventory[96] = {};
GaokunWifi::Report gReport = {};
const char *gStatus = nullptr;
constexpr char kPending[] = "pending";
char gSummary[256] = {};

void wifiProbeWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gaokun-wifi-w1");
    {
        gaokun::ReadBus bus;
        gaokun_wifi_inventory(gInventory,sizeof(gInventory));
        const char *result = GaokunWifi::probeReadOnly(bus, gReport);
        GaokunWifi::formatLine(result, gReport, gSummary, sizeof(gSummary));
        IOLog("[GAOKUN-WIFI] %s\n", gSummary);
        __atomic_store_n(&gStatus, result, __ATOMIC_RELEASE);
    }
    thread_terminate(current_thread());
}

} // namespace

extern "C" void gaokun_wifi_w1_probe(void);
extern "C" unsigned gaokun_wifi_w1_rows(char (*)[96]);
extern "C" void gaokun_wifi_w1_probe(void) {
    unsigned mode = 0U;
    if (!PE_parse_boot_argn("gaokun-wifi", &mode, sizeof(mode)) || mode != 1U)
        return;
    const char *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gStatus, &expected, kPending, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;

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
