// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for GaokunWifiPs.h (WCN6855 WMI STA BMPS policy,
// >= 100 ms inactivity clamp rejecting 0, Apple80211 kPowerSave decoding,
// emergency kill-switch gk-wifi-ps=0, sysctl bounds, and STA lifecycle model).
#include <assert.h>
#include <limits.h>
#include <stdio.h>
#include <string.h>

#include "GaokunWifiPs.h"

namespace {

using namespace gaokun_wifi_ps;

void testClampAndBeaconFallback() {
    // WCN6855/QCA6390 firmware rejects WMI_STA_PS_PARAM_INACTIVITY_TIME == 0.
    assert(clampInactivityMs(INT32_MIN) == 100u);
    assert(clampInactivityMs(-100) == 100u);
    assert(clampInactivityMs(-1) == 100u);
    assert(clampInactivityMs(0) == 100u);
    assert(clampInactivityMs(1) == 100u);
    assert(clampInactivityMs(50) == 100u);
    assert(clampInactivityMs(99) == 100u);
    assert(clampInactivityMs(100) == 100u);
    assert(clampInactivityMs(250) == 250u);
    assert(clampInactivityMs(10000) == 10000u);
    assert(clampInactivityMs(10001) == 10000u);
    assert(clampInactivityMs(INT32_MAX) == 10000u);

    // Beacon-interval fallback when dynamic_ps_timeout == 0 or negative:
    // even beacon_int == 0 TU or short beacon_int == 50 TU MUST clamp to 100 ms.
    assert(resolveInactivityMs(0, 0) == 100u);
    assert(resolveInactivityMs(-1, 0) == 100u);
    assert(resolveInactivityMs(0, 50) == 100u);
    assert(resolveInactivityMs(0, 97) == 100u);
    assert(resolveInactivityMs(0, 100) == 102u);  // 100 TU = 102400 us -> 102 ms
    assert(resolveInactivityMs(0, 200) == 204u);
    assert(resolveInactivityMs(0, 20000) == 10000u);

    // Explicit dynamic_ps_timeout > 0 still clamps strictly into [100, 10000].
    assert(resolveInactivityMs(1, 200) == 100u);
    assert(resolveInactivityMs(99, 200) == 100u);
    assert(resolveInactivityMs(100, 0) == 100u);
    assert(resolveInactivityMs(350, 100) == 350u);
    assert(resolveInactivityMs(50000, 100) == 10000u);
}

void testDecodeApple80211Mode() {
    uint32_t mode = 99u;

    // 8-byte {version, mode} payload.
    uint32_t v8[2] = {1u, 0u};
    assert(decodeApple80211Mode(sizeof(v8), v8, 0, &mode) && mode == 0u);
    v8[1] = 1u;
    assert(decodeApple80211Mode(sizeof(v8), v8, 0, &mode) && mode == 1u);
    v8[1] = 2u;
    assert(decodeApple80211Mode(sizeof(v8), v8, 0, &mode) && mode == 2u);
    v8[1] = 3u;
    assert(decodeApple80211Mode(sizeof(v8), v8, 0, &mode) && mode == 3u);
    v8[0] = 0u;
    v8[1] = 2u;
    assert(decodeApple80211Mode(sizeof(v8), v8, 0, &mode) && mode == 2u);
    // Out-of-range mode or bad version rejected.
    v8[0] = 1u;
    v8[1] = 4u;
    assert(!decodeApple80211Mode(sizeof(v8), v8, 0, &mode));
    v8[0] = 2u;
    v8[1] = 1u;
    assert(!decodeApple80211Mode(sizeof(v8), v8, 0, &mode));

    // 4-byte raw mode payload.
    uint32_t v4 = 3u;
    assert(decodeApple80211Mode(sizeof(v4), &v4, 0, &mode) && mode == 3u);
    v4 = 4u;
    assert(!decodeApple80211Mode(sizeof(v4), &v4, 0, &mode));

    // Inline req_val (req_len == 0).
    assert(decodeApple80211Mode(0u, nullptr, 0, &mode) && mode == 0u);
    assert(decodeApple80211Mode(0u, nullptr, 1, &mode) && mode == 1u);
    assert(decodeApple80211Mode(0u, nullptr, 3, &mode) && mode == 3u);
    assert(!decodeApple80211Mode(0u, nullptr, -1, &mode));
    assert(!decodeApple80211Mode(0u, nullptr, 4, &mode));

    // Malformed lengths / NULL pointer.
    assert(!decodeApple80211Mode(4u, nullptr, 1, &mode));
    uint8_t tiny[2] = {1u, 0u};
    assert(!decodeApple80211Mode(2u, tiny, 1, &mode));
    assert(!decodeApple80211Mode(0u, nullptr, 1, nullptr));
}

void testBootDefaultAndKillSwitch() {
    // Default-OFF opt-in when gk-wifi-ps boot-arg is omitted (0 B daily boot-args).
    // Hardware floor remains 100 ms; daily timeout default is 1500 ms.
    Policy p{};
    p.init(false, 0u);
    assert(!p.killSwitched);
    assert(!p.enabled);
    assert(!p.appleIoctlAllowed);
    assert(p.effectiveAppleMode() == kAppleModeOff);
    assert(kMinInactivityMs == 100u && kDefaultInactivityMs == 1500u);
    assert(p.timeoutMs == 1500u);

    // When gk-wifi-ps is omitted, airportd kPowerSave ioctls MUST NOT silently enable BMPS.
    bool changed = true;
    assert(p.applyAppleMode(kAppleMode80211, &changed) == 0 && !changed);
    assert(!p.enabled && !p.appleIoctlAllowed && p.effectiveAppleMode() == kAppleModeOff);
    assert(p.applyAppleMode(kAppleModeFast, &changed) == 0 && !changed);
    assert(!p.enabled && p.effectiveAppleMode() == kAppleModeOff);
    assert(p.applyAppleMode(kAppleModeMax, &changed) == 0 && !changed);
    assert(!p.enabled && p.effectiveAppleMode() == kAppleModeOff);
    assert(p.applyAppleMode(4u, &changed) == EINVAL);

    // Tuning timeout via sysctl before opting in keeps BMPS disabled.
    assert(p.applySysctlTimeoutMs(500, &changed) == 0 && changed && p.timeoutMs == 500u);
    assert(!p.enabled && !p.appleIoctlAllowed);

    // Runtime opt-in via sysctl=1 enables BMPS with configured timeout and unlocks kPowerSave.
    assert(p.applySysctlEnable(1, &changed) == 0 && changed);
    assert(p.enabled && p.appleIoctlAllowed && p.effectiveAppleMode() == kAppleMode80211);
    assert(p.timeoutMs == 500u);
    assert(p.applyAppleMode(kAppleModeFast, &changed) == 0 && !changed && p.effectiveAppleMode() == kAppleModeFast);

    // Runtime disable via sysctl=0 turns BMPS off and re-blocks airportd kPowerSave(1).
    assert(p.applySysctlEnable(0, &changed) == 0 && changed);
    assert(!p.enabled && !p.appleIoctlAllowed && p.effectiveAppleMode() == kAppleModeOff);
    assert(p.applyAppleMode(kAppleMode80211, &changed) == 0 && !changed);
    assert(!p.enabled && !p.appleIoctlAllowed && p.effectiveAppleMode() == kAppleModeOff);

    // Explicit gk-wifi-ps=1 enables BMPS at boot (1500 ms default).
    p.init(true, 1u);
    assert(!p.killSwitched);
    assert(p.enabled);
    assert(p.appleIoctlAllowed);
    assert(p.effectiveAppleMode() == kAppleMode80211);
    assert(p.timeoutMs == 1500u);

    // Even if airportd already set mode=0 while opted in, explicit sysctl=0 still re-blocks airportd.
    assert(p.applyAppleMode(kAppleModeOff, &changed) == 0 && changed && !p.enabled && p.appleIoctlAllowed);
    assert(p.applySysctlEnable(0, &changed) == 0 && !changed && !p.enabled && !p.appleIoctlAllowed);
    assert(p.applyAppleMode(kAppleMode80211, &changed) == 0 && !changed && !p.enabled);

    // Emergency kill-switch gk-wifi-ps=0 hard-disables BMPS.
    p.init(true, 0u);
    assert(p.killSwitched);
    assert(!p.enabled);
    assert(!p.appleIoctlAllowed);
    assert(p.effectiveAppleMode() == kAppleModeOff);
    assert(p.timeoutMs == 1500u);

    // Under kill-switch, Apple80211 kPowerSave SET stays disabled without failing airportd.
    changed = true;
    assert(p.applyAppleMode(kAppleMode80211, &changed) == 0);
    assert(!changed);
    assert(!p.enabled);
    assert(p.effectiveAppleMode() == kAppleModeOff);
    assert(p.applyAppleMode(4u, &changed) == EINVAL);

    // Under kill-switch, sysctl writes return ENODEV.
    assert(p.applySysctlEnable(1, &changed) == ENODEV);
    assert(p.applySysctlEnable(0, &changed) == ENODEV);
    assert(p.applySysctlTimeoutMs(200, &changed) == ENODEV);
    assert(p.applySysctlTimeoutMs(0, &changed) == ENODEV);
}

void testNormalTransitionsAndBounds() {
    Policy p{};
    p.init(true, 1u);
    bool changed = false;

    // Apple80211 kPowerSave OFF -> ON -> FAST -> MAX -> invalid (when opted in).
    assert(p.applyAppleMode(kAppleModeOff, &changed) == 0);
    assert(changed && !p.enabled && p.effectiveAppleMode() == 0u);
    assert(p.applyAppleMode(kAppleModeOff, &changed) == 0 && !changed);

    assert(p.applyAppleMode(kAppleModeFast, &changed) == 0);
    assert(changed && p.enabled && p.effectiveAppleMode() == kAppleModeFast);
    assert(p.timeoutMs == 1500u);

    // Switching between two enabled Apple80211 modes preserves enabled state cleanly.
    assert(p.applyAppleMode(kAppleModeMax, &changed) == 0);
    assert(!changed && p.enabled && p.effectiveAppleMode() == kAppleModeMax);
    assert(p.applyAppleMode(4u, &changed) == EINVAL);
    assert(p.enabled && p.effectiveAppleMode() == kAppleModeMax);

    // Sysctl enable/disable bounds.
    assert(p.applySysctlEnable(-1, &changed) == EINVAL);
    assert(p.applySysctlEnable(2, &changed) == EINVAL);
    assert(p.applySysctlEnable(0, &changed) == 0 && changed && !p.enabled && !p.appleIoctlAllowed);
    assert(p.effectiveAppleMode() == 0u);
    assert(p.applySysctlEnable(0, &changed) == 0 && !changed);
    assert(p.applySysctlEnable(1, &changed) == 0 && changed && p.enabled && p.appleIoctlAllowed);
    assert(p.effectiveAppleMode() == kAppleMode80211);

    // Sysctl inactivity timeout strictly rejects 0, negative, <100, and >10000.
    assert(p.applySysctlTimeoutMs(0, &changed) == EINVAL);
    assert(p.applySysctlTimeoutMs(-1, &changed) == EINVAL);
    assert(p.applySysctlTimeoutMs(99, &changed) == EINVAL);
    assert(p.applySysctlTimeoutMs(10001, &changed) == EINVAL);
    assert(p.timeoutMs == 1500u);

    assert(p.applySysctlTimeoutMs(1500, &changed) == 0 && !changed);
    assert(p.applySysctlTimeoutMs(100, &changed) == 0 && changed && p.timeoutMs == 100u);
    assert(p.applySysctlTimeoutMs(250, &changed) == 0 && changed && p.timeoutMs == 250u);
    assert(p.applySysctlTimeoutMs(10000, &changed) == 0 && changed && p.timeoutMs == 10000u);
    assert(p.applySysctlTimeoutMs(100, &changed) == 0 && changed && p.timeoutMs == 100u);
}

void testSummaryFormatting() {
    // Omitted boot-arg default-OFF summary: ks=0 en=0 hw=0 mode=0 to=1500 on=0 off=0.
    Policy defPol{};
    defPol.init(false, 0u);
    nw_wifi_ps_status defHw{};
    defHw.want_timeout_ms = 1500u;
    char buf[kSummaryBufferBytes]{};
    const int nDef = defPol.formatSummary(buf, sizeof(buf), defHw, true, true);
    assert(nDef > 0 && static_cast<size_t>(nDef) <= sizeof(buf));
    assert(strcmp(buf,
                  "ks=0 en=0 hw=0 pend=0 mode=0 to=1500 hwto=0 radio=1 assoc=1 on=0 off=0 err=0 rc=0") == 0);

    Policy p{};
    p.init(true, 1u);
    nw_wifi_ps_status hw{};
    hw.want_enabled = 1u;
    hw.hw_enabled = 1u;
    hw.pending = 0u;
    hw.want_timeout_ms = 1500u;
    hw.hw_timeout_ms = 1500u;
    hw.enable_count = 3u;
    hw.disable_count = 2u;
    hw.error_count = 0u;
    hw.last_err = 0;

    const int n = p.formatSummary(buf, sizeof(buf), hw, true, true);
    assert(n > 0 && static_cast<size_t>(n) <= sizeof(buf));
    assert(strcmp(buf,
                  "ks=0 en=1 hw=1 pend=0 mode=1 to=1500 hwto=1500 radio=1 assoc=1 on=3 off=2 err=0 rc=0") == 0);

    // Worst-case extreme field widths MUST still fit inside kSummaryBufferBytes.
    Policy extreme{};
    extreme.init(true, 1u);
    bool changed = false;
    assert(extreme.applyAppleMode(kAppleModeMax, &changed) == 0);
    assert(extreme.applySysctlTimeoutMs(kMaxInactivityMs, &changed) == 0);
    extreme.killSwitched = true;
    hw.want_enabled = 1u;
    hw.hw_enabled = 1u;
    hw.pending = 1u;
    hw.want_timeout_ms = kMaxInactivityMs;
    hw.hw_timeout_ms = kMaxInactivityMs;
    hw.enable_count = UINT32_MAX;
    hw.disable_count = UINT32_MAX;
    hw.error_count = UINT32_MAX;
    hw.last_err = INT32_MIN;
    const int worst = extreme.formatSummary(buf, sizeof(buf), hw, true, true);
    assert(worst > 0 && static_cast<size_t>(worst) < kSummaryBufferBytes);
    assert(buf[worst - 1] == '\0');

    // Too-small buffer fails closed with -1.
    char tiny[16]{};
    assert(p.formatSummary(tiny, sizeof(tiny), hw, true, true) == -1);
    assert(p.formatSummary(nullptr, sizeof(buf), hw, true, true) == -1);
}

// Model of the cfg80211/mac80211/ath11k STA BMPS lifecycle verifying that:
// - WMI_STA_PS_MODE_ENABLED only fires once STA is associated & authorized.
// - WMI_STA_PS_PARAM_INACTIVITY_TIME is always >= 100 ms (never 0).
// - Live timeout change while associated re-issues WMI with the new clamped value.
// - Disconnect & radio OFF disable BMPS cleanly, and reconnect/radio ON re-enables it.
struct StaBmpsModel {
    bool wdevPs = false;
    int32_t wdevTimeout = -1;
    bool netifRunning = false;
    bool mgdPowersave = false;
    int32_t dynamicPsForcedTimeout = -1;
    int32_t hwConfDynamicPsTimeout = 0;
    bool associated = false;
    bool authorized = false;
    bool vifCfgPs = false;
    uint16_t beaconIntTu = 100u;
    nw_wifi_ps_status hw{};
    uint32_t lastWmiInactivitySent = 0u;
    uint32_t wmiCommandsSent = 0u;

    void ath11kSetupPs(bool enablePs) {
        if (enablePs) {
            const uint32_t to = resolveInactivityMs(hwConfDynamicPsTimeout, beaconIntTu);
            assert(to >= kMinInactivityMs && to <= kMaxInactivityMs);
            lastWmiInactivitySent = to;
            hw.hw_enabled = 1u;
            hw.hw_timeout_ms = to;
            hw.enable_count++;
            wmiCommandsSent += 2u;  // SET_STA_PS_PARAM + PDEV_SET_PS_MODE
        } else {
            hw.hw_enabled = 0u;
            hw.hw_timeout_ms = 0u;
            hw.disable_count++;
            wmiCommandsSent += 1u;
        }
    }

    void recalcPsVif() {
        const bool allowed = mgdPowersave && associated && authorized;
        if (vifCfgPs != allowed) {
            vifCfgPs = allowed;
            ath11kSetupPs(vifCfgPs);
        }
    }

    void setPowerMgmt(bool enabled, int32_t timeout) {
        if (enabled == mgdPowersave && timeout == dynamicPsForcedTimeout) return;
        const bool timeoutChanged = (timeout != dynamicPsForcedTimeout);
        const bool wasPs = vifCfgPs;
        mgdPowersave = enabled;
        dynamicPsForcedTimeout = timeout;
        hwConfDynamicPsTimeout = timeout > 0 ? timeout : 0;
        recalcPsVif();
        if (timeoutChanged && wasPs && vifCfgPs) ath11kSetupPs(true);
    }

    void cfgSetPowerSave(bool enabled, int32_t timeoutMs) {
        const int32_t clamped = static_cast<int32_t>(clampInactivityMs(timeoutMs));
        if (netifRunning) setPowerMgmt(enabled, clamped);
        wdevPs = enabled;
        wdevTimeout = clamped;
        hw.want_enabled = enabled ? 1u : 0u;
        hw.want_timeout_ms = static_cast<uint32_t>(clamped);
    }

    void devOpen() {
        netifRunning = true;
        setPowerMgmt(wdevPs, wdevTimeout);
    }

    void devClose() {
        associated = false;
        authorized = false;
        recalcPsVif();
        netifRunning = false;
        hw.hw_enabled = 0u;
        hw.hw_timeout_ms = 0u;
    }

    void assocAndAuthorize() {
        associated = true;
        recalcPsVif();
        assert(!hw.hw_enabled);  // Must wait for 4-way handshake authorization!
        authorized = true;
        recalcPsVif();
    }
};

void testStaLifecycleModel() {
    StaBmpsModel m{};
    // Boot default policy applied before interface opens.
    m.cfgSetPowerSave(true, 0);  // 0 MUST clamp to 100 ms!
    assert(m.wdevPs && m.wdevTimeout == 100);
    assert(m.wmiCommandsSent == 0u && !m.hw.hw_enabled);

    // Interface opens -> NETDEV_UP applies wdev->ps/wdev->ps_timeout, still no WMI PS before assoc.
    m.devOpen();
    assert(m.mgdPowersave && m.hwConfDynamicPsTimeout == 100);
    assert(m.wmiCommandsSent == 0u && !m.hw.hw_enabled);

    // Even with a broken AP beacon_int == 0, STA authorization enables BMPS with 100 ms.
    m.beaconIntTu = 0u;
    m.assocAndAuthorize();
    assert(m.hw.hw_enabled == 1u && m.hw.hw_timeout_ms == 100u);
    assert(m.lastWmiInactivitySent == 100u);
    assert(m.hw.enable_count == 1u && m.hw.disable_count == 0u);

    // Live timeout change while associated updates WMI immediately without duplicate transitions.
    const uint32_t prevEn = m.hw.enable_count;
    m.cfgSetPowerSave(true, 250);
    assert(m.hw.hw_enabled == 1u && m.hw.hw_timeout_ms == 250u);
    assert(m.lastWmiInactivitySent == 250u);
    assert(m.hw.enable_count == prevEn + 1u);

    // Disable while associated sends WMI_STA_PS_MODE_DISABLED.
    m.cfgSetPowerSave(false, 250);
    assert(m.hw.hw_enabled == 0u && m.hw.hw_timeout_ms == 0u);
    assert(m.hw.disable_count == 1u);

    // Re-enable while associated sends WMI_STA_PS_MODE_ENABLED with preserved 250 ms.
    m.cfgSetPowerSave(true, 250);
    assert(m.hw.hw_enabled == 1u && m.hw.hw_timeout_ms == 250u);

    // Radio OFF tears down link & disables BMPS; radio ON + reconnect restores 250 ms BMPS.
    m.devClose();
    assert(m.hw.hw_enabled == 0u && m.hw.disable_count == 2u);
    m.devOpen();
    assert(m.hw.hw_enabled == 0u);
    m.assocAndAuthorize();
    assert(m.hw.hw_enabled == 1u && m.hw.hw_timeout_ms == 250u);
}

void testPropertySyncConvergence() {
    Policy p{};
    p.init(true, 1u);
    nw_wifi_ps_status hw{};
    hw.want_enabled = 1u;
    hw.hw_enabled = 1u;
    hw.pending = 0u;
    hw.want_timeout_ms = 100u;
    hw.hw_timeout_ms = 100u;
    hw.enable_count = 1u;
    bool ch = false;
    assert(p.applySysctlTimeoutMs(100, &ch) == 0 && ch);

    PropertySync sync{};
    uint32_t hwSeq = 1u, uiSeq = 1u;
    unsigned publishCount = 0u;
    char published[kSummaryBufferBytes]{};
    auto tick = [&](bool allocOk = true) {
        if (!sync.needsCheck(hwSeq, uiSeq)) return;
        char buf[kSummaryBufferBytes]{};
        assert(p.formatSummary(buf, sizeof(buf), hw, true, true) > 0);
        if (!sync.differs(buf)) {
            sync.commit(hwSeq, uiSeq, buf);
            return;
        }
        if (allocOk) {
            memcpy(published, buf, sizeof(published));
            ++publishCount;
            sync.commit(hwSeq, uiSeq, buf);
        }
    };

    // Initial boot publish.
    assert(sync.needsCheck(hwSeq, uiSeq));
    tick();
    assert(publishCount == 1u);
    assert(strstr(published, "pend=0 mode=1 to=100 hwto=100") != nullptr);

    // Unchanged polls do zero publishes and zero checks.
    assert(!sync.needsCheck(hwSeq, uiSeq));
    tick();
    tick();
    assert(publishCount == 1u);

    // 100 -> 200 ms: step 1 queues pend=1; step 2 worker finishes WMI (hwSeq++),
    // converging GaokunWifiPs to pend=0 hwto=200 WITHOUT any second sysctl write!
    assert(p.applySysctlTimeoutMs(200, &ch) == 0 && ch);
    hw.want_timeout_ms = 200u;
    hw.pending = 1u;
    ++hwSeq;
    ++uiSeq;
    tick();
    assert(publishCount == 2u);
    assert(strstr(published, "pend=1 mode=1 to=200 hwto=100") != nullptr);

    hw.pending = 0u;
    hw.hw_timeout_ms = 200u;
    hw.enable_count = 2u;
    ++hwSeq;  // worker completion only; uiSeq unchanged
    tick();
    assert(publishCount == 3u);
    assert(strstr(published, "pend=0 mode=1 to=200 hwto=200") != nullptr);

    // Spurious sequence bump with identical formatted text does ZERO publishes.
    ++hwSeq;
    assert(sync.needsCheck(hwSeq, uiSeq));
    tick();
    assert(publishCount == 3u);
    assert(!sync.needsCheck(hwSeq, uiSeq));

    // Disable 1 -> 0: converges from hw=1 pend=1 to hw=0 hwto=0 pend=0 without a second write!
    assert(p.applySysctlEnable(0, &ch) == 0 && ch);
    hw.want_enabled = 0u;
    hw.pending = 1u;
    ++hwSeq;
    ++uiSeq;
    tick();
    assert(publishCount == 4u);
    assert(strstr(published, "en=0 hw=1 pend=1") != nullptr);

    hw.hw_enabled = 0u;
    hw.hw_timeout_ms = 0u;
    hw.pending = 0u;
    hw.disable_count = 1u;
    ++hwSeq;
    // Simulate transient OOM on first tick -> MUST retry on next tick!
    tick(/*allocOk=*/false);
    assert(publishCount == 4u);
    assert(sync.needsCheck(hwSeq, uiSeq));
    tick(/*allocOk=*/true);
    assert(publishCount == 5u);
    assert(strstr(published, "en=0 hw=0 pend=0 mode=0 to=200 hwto=0") != nullptr);
    assert(!sync.needsCheck(hwSeq, uiSeq));
}

}  // namespace

int main() {
    testClampAndBeaconFallback();
    testDecodeApple80211Mode();
    testBootDefaultAndKillSwitch();
    testNormalTransitionsAndBounds();
    testSummaryFormatting();
    testStaLifecycleModel();
    testPropertySyncConvergence();
    puts("PASS gaokun_wifi_ps_host");
    return 0;
}
