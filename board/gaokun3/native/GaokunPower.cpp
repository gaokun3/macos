// SPDX-License-Identifier: BSD-2-Clause-Patent
// Follow UniXNU-sheng/package/BootReset.c's platform callback registration.
// Use the pinned BootPower dispatch table, without sheng's PMIC windows.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>
#include "BootPower.h"
#include "GaokunPowerPolicy.h"

extern "C" void gaokun_power_install(void);
extern "C" void gaokun_log_transition(const char *);
extern "C" __attribute__((weak)) void gaokun_perf_notify_pm_policy(void) {}
extern "C" __attribute__((weak)) void gaokun_cover_notify_pm_policy(void) {}
extern "C" __attribute__((weak)) void gaokun_nvme_notify_pm_policy(void) {}
extern "C" __attribute__((weak)) void sheng_wifi_wake(void) {}

namespace {
uint32_t gPmP0InitState = 0u; // 0=uninit, 1=initing, 2=ready
uint32_t gPmP0BootOff   = 0u;
uint32_t gPmP0Mask      = gaokun::power_p0::kPmAllP0;
uint32_t gPmP0UsbIdleMs = gaokun::power_p0::kUsbDefaultIdleMaxMs;

void ensurePmP0Init() {
    if (__builtin_expect(__atomic_load_n(&gPmP0InitState, __ATOMIC_ACQUIRE) == 2u, 1))
        return;
    uint32_t expected = 0u;
    if (__atomic_compare_exchange_n(&gPmP0InitState, &expected, 1u, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        unsigned off = 0u;
        (void)PE_parse_boot_argn("gk-pm-off", &off, sizeof(off));
        const uint32_t bootOff = gaokun::power_p0::sanitizeMask(off);
        const uint32_t mask = gaokun::power_p0::computeInitialMask(bootOff);
        __atomic_store_n(&gPmP0BootOff, bootOff, __ATOMIC_RELEASE);
        __atomic_store_n(&gPmP0Mask, mask, __ATOMIC_RELEASE);
        __atomic_store_n(&gPmP0UsbIdleMs, gaokun::power_p0::kUsbDefaultIdleMaxMs, __ATOMIC_RELEASE);
        __atomic_store_n(&gPmP0InitState, 2u, __ATOMIC_RELEASE);
        if (bootOff != 0u) {
            IOLog("GK3PowerP0: gk-pm-off=0x%x active_mask=0x%x\n",
                  unsigned(bootOff), unsigned(mask));
        }
        return;
    }
    while (__atomic_load_n(&gPmP0InitState, __ATOMIC_ACQUIRE) != 2u) {
        __asm__ volatile("yield" ::: "memory");
    }
}
} // namespace

extern "C" void gaokun_pm_p0_init(void) {
    ensurePmP0Init();
}

extern "C" uint32_t gaokun_pm_p0_mask(void) {
    ensurePmP0Init();
    return __atomic_load_n(&gPmP0Mask, __ATOMIC_ACQUIRE);
}

extern "C" uint32_t gaokun_pm_p0_boot_off(void) {
    ensurePmP0Init();
    return __atomic_load_n(&gPmP0BootOff, __ATOMIC_ACQUIRE);
}

extern "C" int gaokun_pm_p0_set_mask(uint32_t mask) {
    ensurePmP0Init();
    if (mask > gaokun::power_p0::kPmAllP0) return EINVAL;
    const uint32_t prev = __atomic_exchange_n(&gPmP0Mask, mask, __ATOMIC_ACQ_REL);
    if (prev != mask) {
        const uint32_t diff = prev ^ mask;
        if (diff & (gaokun::power_p0::kPmUsbEmptyGate |
                    gaokun::power_p0::kPmUsbIdleBackoff |
                    gaokun::power_p0::kPmUsbNoBlindU3)) {
            gaokun_cover_notify_pm_policy();
        }
        if (diff & gaokun::power_p0::kPmWifiMsiBackoff) {
            sheng_wifi_wake();
        }
        if (diff & gaokun::power_p0::kPmEpssQuietFloor) {
            gaokun_perf_notify_pm_policy();
        }
        if (diff & gaokun::power_p0::kPmNvmeIdleThrottle) {
            gaokun_nvme_notify_pm_policy();
        }
        IOLog("GK3PowerP0: mask 0x%x -> 0x%x\n", unsigned(prev), unsigned(mask));
    }
    return 0;
}

extern "C" uint32_t gaokun_pm_p0_usb_idle_ms(void) {
    ensurePmP0Init();
    return __atomic_load_n(&gPmP0UsbIdleMs, __ATOMIC_ACQUIRE);
}

extern "C" int gaokun_pm_p0_set_usb_idle_ms(uint32_t ms) {
    ensurePmP0Init();
    if (ms < gaokun::power_p0::kUsbMinIdleMaxMs || ms > gaokun::power_p0::kUsbMaxIdleMaxMs)
        return EINVAL;
    const uint32_t prev = __atomic_exchange_n(&gPmP0UsbIdleMs, ms, __ATOMIC_ACQ_REL);
    if (prev != ms) {
        gaokun_cover_notify_pm_policy();
        IOLog("GK3PowerP0: usb_idle_ms %u -> %u\n", unsigned(prev), unsigned(ms));
    }
    return 0;
}

extern "C" int gaokun_pm_p0_info_read(char *out, size_t size) {
    if (!out || size < 32u) return 0;
    ensurePmP0Init();
    const uint32_t m = __atomic_load_n(&gPmP0Mask, __ATOMIC_ACQUIRE);
    const uint32_t off = __atomic_load_n(&gPmP0BootOff, __ATOMIC_ACQUIRE);
    const uint32_t usbMs = __atomic_load_n(&gPmP0UsbIdleMs, __ATOMIC_ACQUIRE);
    const unsigned wifiFb = gaokun::power_p0::wifiFallbackMs(m);
    const unsigned hudS = (m & gaokun::power_p0::kPmNvmeIdleThrottle) ? 60u : 2u;
    const unsigned smartS = unsigned(gaokun::power_p0::nvmeSmartIntervalUs(m) / 1000000ULL);
    const int n = snprintf(
        out, size,
        "mask=0x%02x boot_off=0x%02x usb_empty=%u usb_idle=%u(%ums) usb_nou3=%u "
        "wifi_fb=%ums epss_q=%u nvme_hud=%us nvme_smart=%us",
        unsigned(m), unsigned(off),
        (m & gaokun::power_p0::kPmUsbEmptyGate) ? 1u : 0u,
        (m & gaokun::power_p0::kPmUsbIdleBackoff) ? 1u : 0u,
        unsigned(usbMs),
        (m & gaokun::power_p0::kPmUsbNoBlindU3) ? 1u : 0u,
        wifiFb,
        (m & gaokun::power_p0::kPmEpssQuietFloor) ? 1u : 0u,
        hudS, smartS);
    return (n > 0 && static_cast<size_t>(n) < size) ? (n + 1) : 0;
}

namespace {
bool canOff,canRestart;
int32_t firmware(uint32_t function,uint32_t argument) {
    register uint64_t x0 __asm__("x0")=function;
    register uint64_t x1 __asm__("x1")=argument;
    register uint64_t x2 __asm__("x2")=0, x3 __asm__("x3")=0;
    __asm__ volatile("dsb sy\n\tsmc #0" : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3)
        :: "cc","memory","x4","x5","x6","x7","x8","x9","x10","x11","x12",
           "x13","x14","x15","x16","x17");
    return static_cast<int32_t>(x0);
}
int transition(uint32_t function) {
    if(function!=BootPowerOff && function!=BootPowerReset)return -1;
    gaokun_log_transition(function==BootPowerOff?"system-off":"system-reset");
    // Successful firmware transitions do not return. Leave XNU's existing
    // shutdown watchdog in place for a rejected or stalled transition.
    const int rc=firmware(function,0);
    IOLog("GK3Power: firmware returned function=%x rc=%d\n",function,rc);
    gaokun_log_transition("firmware-returned");
    return -1;
}
int haltRestart(unsigned type) {
    // Respect the original panic policy. Only serve an explicit, normal
    // halt or restart after XNU completes the platform notifications.
    if(type!=kPEHaltCPU && type!=kPEUPSDelayHaltCPU && type!=kPERestartCPU)return 0;
    return boot_power_dispatch(type,canOff,canRestart,transition);
}
}
extern "C" void gaokun_power_install(void) {
    ensurePmP0Init();
    auto *node=IORegistryEntry::fromPath("/psci",gIODTPlane);
    auto *method=node?OSDynamicCast(OSData,node->getProperty("method")):nullptr;
    bool smc=method && method->getLength()==4 && !memcmp(method->getBytesNoCopy(),"smc",4);
    OSSafeReleaseNULL(node);
    if(!smc) {IOLog("GK3Power: no PSCI SMC conduit\n");return;}
    constexpr uint32_t features=0x8400000au;
    canOff=firmware(features,BootPowerOff)>=0;
    canRestart=firmware(features,BootPowerReset)>=0;
    int (*empty)(unsigned)=nullptr;
    bool installed=(canOff || canRestart) &&
        __atomic_compare_exchange_n(&PE_halt_restart,&empty,&haltRestart,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    IOLog("GK3Power: installed=%u off=%u restart=%u\n",unsigned(installed),unsigned(canOff),unsigned(canRestart));
}
