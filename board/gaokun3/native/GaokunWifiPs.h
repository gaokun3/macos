// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding WCN6855 STA BMPS (WMI_STA_PS_MODE_ENABLED) policy,
// inactivity timeout clamping, Apple80211 kPowerSave decoding, and live
// status formatting.
//
// Hardware invariant (Linux drivers/net/wireless/ath/ath11k/mac.c:1240):
// QCA6390/WCN6855 firmware rejects WMI_STA_PS_PARAM_INACTIVITY_TIME == 0.
// Every timeout passed to WMI MUST be strictly clamped to [100, 10000] ms
// (hardware floor 100 ms, NEVER 0; daily default 1500 ms to avoid DTIM wake
// latency penalties on intermittent 360-860 ms traffic while still entering
// deep BMPS during genuine idle).
#ifndef GAOKUN_WIFI_PS_H
#define GAOKUN_WIFI_PS_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Shared C/C++ ABI snapshot filled by libAth11kCore.a (nw_wifi_ps_status_get).
struct nw_wifi_ps_status {
    uint8_t want_enabled;
    uint8_t hw_enabled;
    uint8_t pending;
    uint8_t reserved;
    uint32_t want_timeout_ms;
    uint32_t hw_timeout_ms;
    uint32_t enable_count;
    uint32_t disable_count;
    uint32_t error_count;
    int32_t last_err;
};

int nw_wifi_set_power_save(int enabled, int timeout_ms);
void nw_wifi_ps_status_get(struct nw_wifi_ps_status *out);
uint32_t nw_wifi_ps_seq(void);

#ifdef __cplusplus
}

#ifdef KERNEL
#include <sys/errno.h>
#include <sys/systm.h>
#include <string.h>
#else
#include <errno.h>
#include <stdio.h>
#include <string.h>
#endif

namespace gaokun_wifi_ps {

constexpr uint32_t kMinInactivityMs = 100u;
constexpr uint32_t kDefaultInactivityMs = 1500u;
constexpr uint32_t kMaxInactivityMs = 10000u;

// Apple80211 APPLE80211_IOC_POWERSAVE (type 5) modes:
//   0 = DISABLED, 1 = 802.11 PS, 2 = MAX_THROUGHPUT (fast PS), 3 = MAX_POWERSAVE.
constexpr uint32_t kAppleModeOff = 0u;
constexpr uint32_t kAppleMode80211 = 1u;
constexpr uint32_t kAppleModeFast = 2u;
constexpr uint32_t kAppleModeMax = 3u;

constexpr size_t kSummaryBufferBytes = 192u;

// Strictly clamp WMI_STA_PS_PARAM_INACTIVITY_TIME into [100, 10000] ms.
// Rejects/clamps 0 and negative values up to 100 ms (NEVER returns 0).
inline uint32_t clampInactivityMs(int32_t requestedMs) {
    if (requestedMs < static_cast<int32_t>(kMinInactivityMs)) return kMinInactivityMs;
    if (requestedMs > static_cast<int32_t>(kMaxInactivityMs)) return kMaxInactivityMs;
    return static_cast<uint32_t>(requestedMs);
}

// Pure model of ath11k_mac_vif_setup_ps() timeout resolution for WCN6855:
// uses dynamic_ps_timeout if > 0, else beacon_int TU->ms, and strictly clamps
// into [100, 10000] ms so zero or short AP beacon intervals can never emit 0.
inline uint32_t resolveInactivityMs(int32_t dynamicPsTimeoutMs, uint16_t beaconIntTu) {
    if (dynamicPsTimeoutMs > 0) return clampInactivityMs(dynamicPsTimeoutMs);
    const uint32_t beaconMs = (static_cast<uint32_t>(beaconIntTu) * 1024u) / 1000u;
    if (beaconMs < kMinInactivityMs) return kMinInactivityMs;
    if (beaconMs > kMaxInactivityMs) return kMaxInactivityMs;
    return beaconMs;
}

// Decode Apple80211 APPLE80211_IOC_POWERSAVE SET payload:
// - reqLen >= 8 && reqData: { uint32_t version (0 or 1), uint32_t mode }
// - reqLen >= 4 && reqData: uint32_t mode
// - reqLen == 0 || !reqData: int32_t reqVal (non-negative)
// Returns true on valid mode in [0, 3], false otherwise (caller returns EINVAL).
inline bool decodeApple80211Mode(uint32_t reqLen, const void *reqData,
                                 int32_t reqVal, uint32_t *outMode) {
    if (!outMode) return false;
    uint32_t mode = 0;
    if (reqLen > 0u && !reqData) return false;
    if (reqLen >= 8u && reqData) {
        uint32_t words[2] = {};
        memcpy(words, reqData, sizeof(words));
        if (words[0] > 1u) return false;
        mode = words[1];
    } else if (reqLen >= 4u && reqData) {
        memcpy(&mode, reqData, sizeof(mode));
    } else if (reqLen > 0u) {
        return false;
    } else {
        if (reqVal < 0) return false;
        mode = static_cast<uint32_t>(reqVal);
    }
    if (mode > kAppleModeMax) return false;
    *outMode = mode;
    return true;
}

struct Policy {
    bool killSwitched = false;
    bool enabled = false;
    bool appleIoctlAllowed = false;
    uint32_t appleMode = kAppleModeOff;
    uint32_t timeoutMs = kDefaultInactivityMs;

    // Default-OFF opt-in (0 B daily boot-args):
    //   - omitted:      killSwitched=false, enabled=false, appleIoctlAllowed=false
    //                   (zero wake-latency cost; airportd kPowerSave ioctls cannot
    //                   silently enable BMPS until opted in via sysctl).
    //   - gk-wifi-ps=1: opt-in enabled at boot (1500 ms default).
    //   - gk-wifi-ps=0: hard emergency kill-switch (ENODEV on sysctl writes).
    void init(bool bootArgPresent, uint32_t bootArgValue) {
        killSwitched = bootArgPresent && bootArgValue == 0u;
        const bool optIn = bootArgPresent && bootArgValue != 0u;
        enabled = optIn;
        appleIoctlAllowed = optIn;
        appleMode = optIn ? kAppleMode80211 : kAppleModeOff;
        timeoutMs = kDefaultInactivityMs;
    }

    uint32_t effectiveAppleMode() const {
        if (killSwitched || !enabled) return kAppleModeOff;
        return appleMode ? appleMode : kAppleMode80211;
    }

    int applyAppleMode(uint32_t mode, bool *outChanged) {
        if (outChanged) *outChanged = false;
        if (mode > kAppleModeMax) return EINVAL;
        if (killSwitched || !appleIoctlAllowed) {
            // Keep hardware BMPS disabled when kill-switched or not opted in,
            // while succeeding the ioctl so macOS airportd stays happy.
            enabled = false;
            appleMode = kAppleModeOff;
            return 0;
        }
        const bool wantEnabled = mode != kAppleModeOff;
        const bool changed = (wantEnabled != enabled);
        appleMode = mode;
        enabled = wantEnabled;
        timeoutMs = clampInactivityMs(static_cast<int32_t>(timeoutMs));
        if (outChanged) *outChanged = changed;
        return 0;
    }

    int applySysctlEnable(int32_t val, bool *outChanged) {
        if (outChanged) *outChanged = false;
        if (killSwitched) return ENODEV;
        if (val != 0 && val != 1) return EINVAL;
        const bool wantEnabled = val != 0;
        const bool changed = (wantEnabled != enabled);
        appleIoctlAllowed = wantEnabled;
        enabled = wantEnabled;
        appleMode = wantEnabled ? (appleMode ? appleMode : kAppleMode80211) : kAppleModeOff;
        if (outChanged) *outChanged = changed;
        return 0;
    }

    int applySysctlTimeoutMs(int32_t val, bool *outChanged) {
        if (outChanged) *outChanged = false;
        if (killSwitched) return ENODEV;
        if (val < static_cast<int32_t>(kMinInactivityMs) ||
            val > static_cast<int32_t>(kMaxInactivityMs)) {
            return EINVAL;
        }
        const uint32_t next = static_cast<uint32_t>(val);
        const bool changed = (next != timeoutMs);
        timeoutMs = next;
        if (outChanged) *outChanged = changed;
        return 0;
    }

    int formatSummary(char *buf, size_t cap, const nw_wifi_ps_status &hw,
                      bool radioOn, bool associated) const {
        if (!buf || cap == 0u) return -1;
        const int n = snprintf(
            buf, cap,
            "ks=%u en=%u hw=%u pend=%u mode=%u to=%u hwto=%u radio=%u assoc=%u on=%u off=%u err=%u rc=%d",
            static_cast<unsigned>(killSwitched ? 1u : 0u),
            static_cast<unsigned>(enabled ? 1u : 0u),
            static_cast<unsigned>(hw.hw_enabled ? 1u : 0u),
            static_cast<unsigned>(hw.pending ? 1u : 0u),
            static_cast<unsigned>(effectiveAppleMode()),
            static_cast<unsigned>(timeoutMs),
            static_cast<unsigned>(hw.hw_timeout_ms),
            static_cast<unsigned>(radioOn ? 1u : 0u),
            static_cast<unsigned>(associated ? 1u : 0u),
            static_cast<unsigned>(hw.enable_count),
            static_cast<unsigned>(hw.disable_count),
            static_cast<unsigned>(hw.error_count),
            static_cast<int>(hw.last_err));
        if (n < 0 || static_cast<size_t>(n) >= cap) return -1;
        return n + 1;
    }
};

// Single-publisher worker-thread tracker for IORegistry GaokunWifiPs convergence.
// Callers check needsCheck(hwSeq, uiSeq) with two atomic loads on the fast path;
// when dirty, they snapshot state AFTER reading (hwSeq, uiSeq), format the summary,
// publish only if differs(summary) is true, and call commit() after publishing.
struct PropertySync {
    bool published = false;
    uint32_t lastHwSeq = 0u;
    uint32_t lastUiSeq = 0u;
    char lastSummary[kSummaryBufferBytes] = {};

    bool needsCheck(uint32_t hwSeq, uint32_t uiSeq) const {
        return !published || hwSeq != lastHwSeq || uiSeq != lastUiSeq;
    }

    bool differs(const char *summary) const {
        if (!summary) return false;
        return !published || strncmp(lastSummary, summary, sizeof(lastSummary)) != 0;
    }

    void commit(uint32_t hwSeq, uint32_t uiSeq, const char *summary) {
        if (!summary) return;
        lastHwSeq = hwSeq;
        lastUiSeq = uiSeq;
        const size_t len = strnlen(summary, sizeof(lastSummary) - 1u);
        memcpy(lastSummary, summary, len);
        lastSummary[len] = '\0';
        published = true;
    }
};

}  // namespace gaokun_wifi_ps

#endif  // __cplusplus
#endif  // GAOKUN_WIFI_PS_H
