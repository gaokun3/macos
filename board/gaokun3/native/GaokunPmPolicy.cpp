// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (gaokun3) macOS 27.3 Low Power Mode controller:
//   - Receives admin-only AppleSMC SensorExchange 'zETM' (120-byte SMCSensorEx_Jumbo)
//     writes emitted by macOS thermalmonitord whenever powerd toggles
//     com.apple.system.lowpowermode or com.apple.system.highpowermode.
//   - Serializes transitions under gLock with strict causal ordering to weak
//     gaokun_perf_set_low_power(bool) (EPSS Gear 3 soft ceiling) and weak
//     gaokun_dcvs_set_low_power(bool) (GPU DCVS L3 500 MHz soft ceiling).
//   - Never touches GaokunEpssPolicy.h; gated by gk-lpm (default 1,
//     rollback gk-lpm=0 returns false so AppleSMC responds kIOReturnNotWritable).
#include "GaokunPmPolicy.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

extern "C" {
void gaokun_pm_policy_start(void);
bool gaokun_low_power_mode(void);
uint32_t gaokun_pm_settings_mask(void);
bool gaokun_pm_policy_on_smc_zetm(const uint8_t *payload, size_t len);

__attribute__((weak)) void gaokun_perf_set_low_power(bool enabled) {
    (void)enabled;
}
__attribute__((weak)) void gaokun_dcvs_set_low_power(bool enabled) {
    (void)enabled;
}
}

namespace {
using namespace gaokun::pm;

IOLock *gLock = nullptr;
volatile uint32_t gStarted = 0u;
volatile uint32_t gEnabled = 0u;
volatile int32_t  gStatus = 0; // 0=disabled/idle, 2=ready, -2=lock alloc fail
volatile uint32_t gSettingsMask = 0u;
volatile uint32_t gLowPower = 0u;
PolicyState gPolicy{};         // protected by gLock

void publishSnapshotLocked(int32_t status, const PolicyState &p) {
    IOService *plat = IOService::getPlatform();
    if (!plat) return;
    char buf[112];
    snprintf(buf, sizeof(buf), "st=%d src=smc lpm=%u ps=%u pro=%u wr=%u tr=%u seq=%u",
             int(status),
             p.lowPower ? 1u : 0u,
             (p.mask & kBitLowPower) ? 1u : 0u,
             (p.mask & kBitProMode) ? 1u : 0u,
             p.writes,
             p.transitions,
             unsigned(p.lastSeq));
    if (OSString *str = OSString::withCString(buf)) {
        plat->setProperty("GaokunPmPolicy", str);
        str->release();
    }
}

} // namespace

extern "C" bool gaokun_low_power_mode(void) {
    return __atomic_load_n(&gLowPower, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" uint32_t gaokun_pm_settings_mask(void) {
    return __atomic_load_n(&gSettingsMask, __ATOMIC_ACQUIRE);
}

extern "C" bool gaokun_pm_policy_on_smc_zetm(const uint8_t *payload, size_t len) {
    if (__atomic_load_n(&gEnabled, __ATOMIC_ACQUIRE) == 0u || !gLock)
        return false;

    ZetmSample sample{};
    if (!parseSmcZetmPayload(payload, len, sample))
        return false;

    bool changed = false;
    uint32_t prevLpm = 0u;
    uint32_t nextLpm = 0u;

    IOLockLock(gLock);
    prevLpm = gPolicy.lowPower ? 1u : 0u;
    changed = gPolicy.applyZetm(sample);
    nextLpm = gPolicy.lowPower ? 1u : 0u;
    __atomic_store_n(&gSettingsMask, gPolicy.mask, __ATOMIC_RELEASE);
    __atomic_store_n(&gLowPower, nextLpm, __ATOMIC_RELEASE);
    if (changed) {
        // Both hooks are lockless atomic exchange + thread_wakeup; invoking
        // them under gLock preserves strict causal order with gLowPower.
        gaokun_perf_set_low_power(gPolicy.lowPower);
        gaokun_dcvs_set_low_power(gPolicy.lowPower);
    }
    publishSnapshotLocked(__atomic_load_n(&gStatus, __ATOMIC_RELAXED), gPolicy);
    IOLockUnlock(gLock);

    if (changed) {
        IOLog("GaokunPmPolicy: low-power %u -> %u (ps=%u pro=%u seq=%u)\n",
              prevLpm, nextLpm,
              sample.lowPower ? 1u : 0u,
              sample.proMode ? 1u : 0u,
              unsigned(sample.seq));
    }
    return true;
}

extern "C" void gaokun_pm_policy_start(void) {
    unsigned en = 1u;
    PE_parse_boot_argn("gk-lpm", &en, sizeof(en));
    if (en == 0u) return;

    uint32_t expected = 0u;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1u, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    gLock = IOLockAlloc();
    if (!gLock) {
        __atomic_store_n(&gStatus, -2, __ATOMIC_RELEASE);
        PolicyState empty{};
        publishSnapshotLocked(-2, empty);
        return;
    }

    IOLockLock(gLock);
    gPolicy = PolicyState{};
    __atomic_store_n(&gSettingsMask, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gLowPower, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&gStatus, 2, __ATOMIC_RELEASE);
    gaokun_perf_set_low_power(false);
    gaokun_dcvs_set_low_power(false);
    publishSnapshotLocked(2, gPolicy);
    IOLockUnlock(gLock);

    // Release publish ensures gLock and initial state are visible before AppleSMC accepts 'zETM'.
    __atomic_store_n(&gEnabled, 1u, __ATOMIC_RELEASE);
    IOLog("GaokunPmPolicy: ready for AppleSMC zETM Low Power Mode\n");
}
