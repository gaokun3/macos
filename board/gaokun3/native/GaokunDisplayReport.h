// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure, host-testable contract and monotonic 32->64 swap counter for
// GaokunDisplayReport (IOReport "DCP" / "swap" / 'IOMFBU00' / "subframes(0)").
// Metric semantics: this channel publishes the IOMobileFramebuffer completed
// swap count (committed presentation rate, which drops to 0 on static frames
// under ca-free-wakeup=1), NOT the raw hardware panel refresh frequency
// (kern.gaokun_hz / hw.unixnu_panel_hz).
// Header-only and free of XNU headers so host ASan/UBSan/TSan suites compile it
// directly alongside the kernel IOKit service.
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun::display_report {

constexpr uint64_t makeChannelId(char a, char b, char c, char d,
                                 char e, char f, char g, char h) {
    return (static_cast<uint64_t>(static_cast<uint8_t>(a)) << 56) |
           (static_cast<uint64_t>(static_cast<uint8_t>(b)) << 48) |
           (static_cast<uint64_t>(static_cast<uint8_t>(c)) << 40) |
           (static_cast<uint64_t>(static_cast<uint8_t>(d)) << 32) |
           (static_cast<uint64_t>(static_cast<uint8_t>(e)) << 24) |
           (static_cast<uint64_t>(static_cast<uint8_t>(f)) << 16) |
           (static_cast<uint64_t>(static_cast<uint8_t>(g)) << 8) |
           static_cast<uint64_t>(static_cast<uint8_t>(h));
}

// Little-endian packed IOReportChannelType representation as serialized into
// the IORegistry legend's 64-bit OSNumber (IOReporter::legendWith).
constexpr uint64_t packChannelType(uint8_t reportFormat, uint16_t categories,
                                   uint16_t nelements, int16_t elementIdx) {
    return static_cast<uint64_t>(reportFormat) |
           (static_cast<uint64_t>(categories) << 16) |
           (static_cast<uint64_t>(nelements) << 32) |
           (static_cast<uint64_t>(static_cast<uint16_t>(elementIdx)) << 48);
}

// Exact Apple Silicon DCP swap legend constants verified against macOS 27.3
// RTBuddyIOReportingEndpoint ("DCP" / "swap") and libIOReport / Stats.app.
inline constexpr const char *kGroupName    = "DCP";
inline constexpr const char *kSubGroupName = "swap";
inline constexpr const char *kChannelName  = "subframes(0)";

inline constexpr uint64_t kChannelId =
    makeChannelId('I', 'O', 'M', 'F', 'B', 'U', '0', '0');

inline constexpr uint8_t  kFormatSimple  = 1u;      // kIOReportFormatSimple
inline constexpr uint16_t kCategoryPower = 1u << 1; // kIOReportCategoryPower
inline constexpr uint16_t kElementCount  = 1u;
inline constexpr uint64_t kChannelTypePacked =
    packChannelType(kFormatSimple, kCategoryPower, kElementCount, 0);

// kIOReportUnitEvents = __IOR_MAKEUNIT(kIOReportQuantityEventCount (100), 0)
inline constexpr uint64_t kUnitEvents = 100ULL << 56;

// Standard IOReport configure/update action values (IOReportTypes.h).
inline constexpr uint32_t kActionDisable         = 0x00u;
inline constexpr uint32_t kActionEnable          = 0x01u;
inline constexpr uint32_t kActionGetDimensions   = 0x02u;
inline constexpr uint32_t kActionCopyChannelData = 0x01u;

static_assert(kChannelId == 0x494f4d4642553030ULL);
static_assert(kChannelId == 5282525852084809776ULL);
static_assert(kChannelTypePacked == 0x0000000100020001ULL);
static_assert(kChannelTypePacked == 4295098369ULL);
static_assert(kUnitEvents == 0x6400000000000000ULL);
static_assert(kUnitEvents == 7205759403792793600ULL);

constexpr bool isSupportedConfigureAction(uint32_t action) {
    return action == kActionDisable ||
           action == kActionEnable ||
           action == kActionGetDimensions;
}

constexpr bool isSupportedUpdateAction(uint32_t action) {
    return action == kActionCopyChannelData;
}

template <typename ChannelListT>
inline bool containsChannel(const ChannelListT *list, uint64_t channelId) {
    if (!list) return false;
    for (uint32_t i = 0u; i < list->nchannels; ++i) {
        if (list->channels[i].channel_id == channelId) return true;
    }
    return false;
}

// Wrap-safe monotonic widener from a 32-bit hardware/IOMFB retirement counter
// to a 64-bit signed IOReport simple counter.
// Callers must serialize reading the raw 32-bit counter together with
// advanceDelta(raw) so concurrent readers never observe out-of-order raw samples.
struct SwapCounter {
    uint64_t total   = 0ULL;
    uint32_t lastRaw = 0u;
    bool     seeded  = false;

    int64_t seed(uint32_t raw) {
        lastRaw = raw;
        total   = static_cast<uint64_t>(raw);
        seeded  = true;
        return static_cast<int64_t>(total);
    }

    uint32_t advanceDelta(uint32_t raw) {
        if (!seeded) {
            seed(raw);
            return raw;
        }
        const uint32_t rawDelta = raw - lastRaw; // unsigned modulo-2^32 wrap
        lastRaw = raw;
        const uint64_t maxAdd = static_cast<uint64_t>(INT64_MAX) - total;
        const uint32_t clamped = (static_cast<uint64_t>(rawDelta) > maxAdd)
                                     ? static_cast<uint32_t>(maxAdd)
                                     : rawDelta;
        total += static_cast<uint64_t>(clamped);
        return clamped;
    }

    uint64_t currentTotal() const { return total; }
};

} // namespace gaokun::display_report
