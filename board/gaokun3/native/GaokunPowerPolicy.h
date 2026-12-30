// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (gaokun3) Power P0-A runtime policy (pure freestanding C++17, zero FP/heap).
// Controls non-GPU wakeup & DVFS idle power cuts with zero daily boot-args growth:
//   - All P0-A controls default ON (mask = 0x3F).
//   - Emergency boot-arg override `gk-pm-off=<hex|dec>` clears bits at boot (0 B daily).
//   - Live same-boot A/B toggling via `kern.gaokun_pm_mask` and `kern.gaokun_pm_usb_ms`.
#pragma once
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
namespace gaokun::power_p0 {

// Bitmask of Power P0-A optimizations (all default ON).
constexpr uint32_t kPmUsbEmptyGate     = 1u << 0; // 0x01: empty external USB-C CCS==0 -> 250 ms sleep
constexpr uint32_t kPmUsbIdleBackoff   = 1u << 1; // 0x02: active USB idle backoff 2 -> 8 -> 16 ms + doorbell snap
constexpr uint32_t kPmUsbNoBlindU3     = 1u << 2; // 0x04: disable 250 ms blind U3 resume (keep doorbell U3 resume)
constexpr uint32_t kPmWifiMsiBackoff   = 1u << 3; // 0x08: WCN6855 MSI-live fallback sweep 50 ms -> 2000 ms
constexpr uint32_t kPmEpssQuietFloor   = 1u << 4; // 0x10: EPSS G0 hardware row 0 + L3 floor unlock + quiet HID boost
constexpr uint32_t kPmNvmeIdleThrottle = 1u << 5; // 0x20: post-boot idle NVMe HUD 2s->60s & SMART 10s->60s
constexpr uint32_t kPmAllP0            = 0x3Fu;

// P0-A2 USB watcher cadences (ms).
constexpr unsigned kUsbEmptySleepMs      = 250u;
constexpr unsigned kUsbDefaultIdleMaxMs  = 16u;
constexpr unsigned kUsbMinIdleMaxMs      = 2u;
constexpr unsigned kUsbMaxIdleMaxMs      = 50u;
constexpr unsigned kUsbSpinPolls         = 16u;
constexpr unsigned kUsbFastPolls         = 64u;
constexpr unsigned kUsbWarmPolls         = 188u; // ~250 ms at 2 ms after 48 ms fast window
constexpr unsigned kUsbMidPolls          = 280u; // ~736 ms at 8 ms before deep idle cap

// P0-A3 Wi-Fi MSI fallback poll intervals (ms).
constexpr unsigned kWifiLegacyFallbackMs = 50u;
constexpr unsigned kWifiIdleFallbackMs   = 2000u;

// P0-A5 NVMe HUD & SMART idle intervals.
constexpr uint32_t kNvmeBootHudMinCommits  = 30u;
constexpr uint64_t kNvmeBootHudMinUptimeMs = 60000ULL;
constexpr uint64_t kNvmeHudActiveMs        = 2000ULL;
constexpr uint64_t kNvmeHudIdleMs          = 60000ULL;
constexpr uint64_t kNvmeSmartActiveUs      = 10000000ULL;  // 10 s
constexpr uint64_t kNvmeSmartIdleUs        = 60000000ULL;  // 60 s
constexpr uint64_t kNvmeSmartActiveStaleUs = 35000000ULL;  // 35 s (3.5x)
constexpr uint64_t kNvmeSmartIdleStaleUs   = 150000000ULL; // 150 s (2.5x)

constexpr uint32_t sanitizeMask(uint32_t raw) {
    return raw & kPmAllP0;
}

constexpr uint32_t computeInitialMask(uint32_t bootOffMask) {
    return kPmAllP0 & ~sanitizeMask(bootOffMask);
}

constexpr unsigned clampUsbIdleMaxMs(unsigned ms) {
    if (ms == 0u) return kUsbDefaultIdleMaxMs;
    if (ms < kUsbMinIdleMaxMs) return kUsbMinIdleMaxMs;
    if (ms > kUsbMaxIdleMaxMs) return kUsbMaxIdleMaxMs;
    return ms;
}

// Pure PORTSC check for external USB-C ports (usb0-c0 / usb1-c1):
// both USB2 (port 1) and USB3 (port 2) must be valid reads with CCS==0 (bit 0)
// and CSC==0 (bit 17, no unacknowledged connect status change).
constexpr bool usbPortsEmpty(uint32_t port1, uint32_t port2) {
    constexpr uint32_t kConnectOrChange = 1u | (1u << 17);
    return port1 != UINT32_MAX && port2 != UINT32_MAX &&
           ((port1 | port2) & kConnectOrChange) == 0u;
}

// Pure sleep cadence for active xHCI secondary-event watcher (scanSecondaries).
// Returns 0 for spin-wait (IODelay(25)), 1 for 1 ms active swipe window, or >= 2 ms sleep.
constexpr unsigned usbIdleSleepMs(unsigned idlePolls, unsigned maxIdleMs, bool backoffEnabled) {
    if (idlePolls < kUsbSpinPolls) return 0u;
    if (idlePolls < kUsbFastPolls) return 1u;
    if (!backoffEnabled) return 2u;
    const unsigned cap = clampUsbIdleMaxMs(maxIdleMs);
    if (idlePolls < kUsbWarmPolls) return 2u;
    if (idlePolls < kUsbMidPolls) return cap < 8u ? cap : 8u;
    return cap;
}

constexpr unsigned wifiFallbackMs(uint32_t mask) {
    return (mask & kPmWifiMsiBackoff) ? kWifiIdleFallbackMs : kWifiLegacyFallbackMs;
}

constexpr bool nvmePostBoot(uint64_t uptimeMs, uint32_t committedRecords) {
    return uptimeMs >= kNvmeBootHudMinUptimeMs || committedRecords >= kNvmeBootHudMinCommits;
}

constexpr uint64_t nvmeHudIntervalMs(uint64_t uptimeMs, uint32_t committedRecords, uint32_t mask) {
    if (!(mask & kPmNvmeIdleThrottle)) return kNvmeHudActiveMs;
    return nvmePostBoot(uptimeMs, committedRecords) ? kNvmeHudIdleMs : kNvmeHudActiveMs;
}

constexpr uint64_t nvmeSmartIntervalUs(uint32_t mask) {
    return (mask & kPmNvmeIdleThrottle) ? kNvmeSmartIdleUs : kNvmeSmartActiveUs;
}

constexpr uint64_t nvmeSmartStaleUs(uint32_t mask) {
    return (mask & kPmNvmeIdleThrottle) ? kNvmeSmartIdleStaleUs : kNvmeSmartActiveStaleUs;
}

} // namespace gaokun::power_p0
#endif

#ifdef __cplusplus
extern "C" {
#endif
void gaokun_pm_p0_init(void);
uint32_t gaokun_pm_p0_mask(void);
uint32_t gaokun_pm_p0_boot_off(void);
int gaokun_pm_p0_set_mask(uint32_t mask);
uint32_t gaokun_pm_p0_usb_idle_ms(void);
int gaokun_pm_p0_set_usb_idle_ms(uint32_t ms);
int gaokun_pm_p0_info_read(char *out, size_t size);
#ifdef __cplusplus
}
#endif
