// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure integer-only NVMe Autonomous Power State Transition (FID 0x0C, APST)
// Identify Controller PSD parser, two-tier latency-bounded policy selector,
// 256-byte APST table serializer, and summary formatter for Gaokun3 internal NVMe.
// Strictly -mgeneral-regs-only safe (zero floating-point, zero MMIO, zero locks).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(KERNEL)
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

namespace GaokunNvmeApst {

constexpr uint32_t kAdminOpSetFeatures   = 0x09u;
constexpr uint32_t kFidAutoPst           = 0x0Cu; // Autonomous Power State Transition (SV=0 non-persistent)
constexpr uint32_t kApsteEnable          = 0x01u; // CDW11 bit 0 = APSTE
constexpr uint32_t kIdentifyBytes        = 4096u;
constexpr uint32_t kOffNpss              = 263u;  // 0-based index of lowest-power state (0..31)
constexpr uint32_t kOffApsta             = 265u;  // bit 0 = APST supported
constexpr uint32_t kOffPsdBase           = 2048u; // PSD[0..31], 32 bytes each
constexpr uint32_t kPsdStride            = 32u;
constexpr uint32_t kMaxPowerStates       = 32u;
constexpr uint32_t kTableBytes           = 256u;  // 32 x 64-bit entries
// Zero-pad DMA buffer to 512 B on our 4096 B page (defense against controllers
// exhibiting Linux NVME_QUIRK_APST_BUF_512 over-fetch).
constexpr uint32_t kTableDmaBytes        = 512u;
constexpr uint32_t kMaxItptMs            = 0x00FFFFFFu; // 24-bit ITPT field [31:8]
constexpr uint8_t  kNoState              = 0xFFu;

// Identify Controller PSD[n].flags (NVMe Base Spec, Linux nvme.h)
constexpr uint8_t  kPsFlagMaxPowerScale  = 1u << 0; // 0 = 0.01 W (10 mW), 1 = 0.0001 W (0.1 mW)
constexpr uint8_t  kPsFlagNonOp          = 1u << 1; // Non-Operational Power State (NOPS)

// Default two-tier latency-bounded APST policy grounded on Gaokun3
// Silicon Motion 0x126f ("PCIe-8 SSD 512GB", NPSS=4, APSTA=1):
//   PS3: 45 mW, NOPS=1, ENLAT=2000 us, EXLAT=2000 us (4 ms RT)  -> 25 ms idle
//   PS4:  4 mW, NOPS=1, ENLAT=15000 us, EXLAT=15000 us (30 ms RT) -> 200 ms idle
// Controllers matching Linux NVME_QUIRK_NO_DEEPEST_PS (126f:1001, 126f:2262)
// skip the deepest state (s == NPSS) by default and keep eligible shallower
// states (e.g. PS3 @ 25 ms). Any state with exit latency > 25 ms or round-trip
// > 50 ms is skipped cleanly.
constexpr uint32_t pciId(uint16_t vendor, uint16_t device) {
    return uint32_t(vendor) | (uint32_t(device) << 16);
}

// Mirror upstream Linux drivers/nvme/host/pci.c (NVME_QUIRK_NO_DEEPEST_PS)
// for Silicon Motion generic controllers where entering the deepest state
// (s == NPSS) can fail to wake reliably after long idle across OEM firmwares.
constexpr bool noDeepestPsQuirk(uint32_t id) {
    return id == pciId(0x126Fu, 0x1001u) || id == pciId(0x126Fu, 0x2262u);
}

static_assert(noDeepestPsQuirk(0x1001126Fu), "126f:1001 must match NO_DEEPEST_PS");
static_assert(noDeepestPsQuirk(0x2262126Fu), "126f:2262 must match NO_DEEPEST_PS");
static_assert(!noDeepestPsQuirk(0x2263126Fu), "126f:2263 must not match NO_DEEPEST_PS");
static_assert(!noDeepestPsQuirk(0u), "unknown PCI ID must not match NO_DEEPEST_PS");

struct Policy {
    uint32_t maxExitLatUs           = 25000u;
    uint32_t maxTotalLatUs          = 50000u;
    uint32_t primaryMaxTotalLatUs   = 15000u;
    uint32_t primaryTimeoutMs       = 25u;
    uint32_t secondaryMaxTotalLatUs = 50000u;
    uint32_t secondaryTimeoutMs     = 200u;
};

struct Psd {
    uint16_t maxPower;
    uint8_t  flags;
    uint32_t entryLatUs;
    uint32_t exitLatUs;
};

enum class Status : uint8_t {
    NotChecked = 0,
    DisabledByBootArg,
    Unsupported,
    NoEligibleState,
    Planned,
    Enabled,
    CommandError,
    TransportError,
    InvalidBuffer,
};

struct Plan {
    bool     apstaSupported      = false;
    bool     eligible            = false;
    bool     skipDeepest         = false;
    uint8_t  npss                = 0u;
    uint8_t  apstaRaw            = 0u;
    uint8_t  targetCount         = 0u;
    uint8_t  primaryState        = kNoState;
    uint8_t  secondaryState      = kNoState;
    uint32_t primaryTimeoutMs    = 0u;
    uint32_t secondaryTimeoutMs  = 0u;
    uint32_t primaryTotalLatUs   = 0u;
    uint32_t secondaryTotalLatUs = 0u;
    uint32_t primaryMaxPowerMw   = 0u;
    uint32_t secondaryMaxPowerMw = 0u;
    uint64_t entries[kMaxPowerStates] = {};
};

struct State {
    Plan     plan{};
    Status   status    = Status::NotChecked;
    uint32_t cqeStatus = 0u;
};

inline uint16_t readLe16(const uint8_t *p) {
    return static_cast<uint16_t>(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

inline uint32_t readLe32(const uint8_t *p) {
    return uint32_t(p[0]) |
           (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) |
           (uint32_t(p[3]) << 24);
}

inline void writeLe64(uint8_t *dst, uint64_t v) {
    for (unsigned i = 0u; i < 8u; ++i)
        dst[i] = static_cast<uint8_t>((v >> (i * 8u)) & 0xFFu);
}

constexpr uint64_t encodeEntry(uint8_t itps, uint32_t itptMs) {
    if (itps == 0u || itps >= kMaxPowerStates || itptMs == 0u) return 0ULL;
    const uint32_t clamped = itptMs > kMaxItptMs ? kMaxItptMs : itptMs;
    return (uint64_t(itps & 0x1Fu) << 3) | (uint64_t(clamped) << 8);
}

constexpr uint8_t decodeItps(uint64_t entry) {
    return static_cast<uint8_t>((entry >> 3) & 0x1Fu);
}

constexpr uint32_t decodeItptMs(uint64_t entry) {
    return static_cast<uint32_t>((entry >> 8) & kMaxItptMs);
}

static_assert(encodeEntry(3u, 25u) == 0x00001918ULL, "APST PS3 25ms encoding mismatch");
static_assert(encodeEntry(4u, 200u) == 0x0000C820ULL, "APST PS4 200ms encoding mismatch");
static_assert(encodeEntry(0u, 25u) == 0ULL, "PS0 must never be an APST target");
static_assert(encodeEntry(3u, 0u) == 0ULL, "0 ms ITPT disables transition");
static_assert(encodeEntry(32u, 25u) == 0ULL, "out-of-range ITPS rejected");
static_assert(decodeItps(encodeEntry(3u, 25u)) == 3u && decodeItptMs(encodeEntry(3u, 25u)) == 25u,
              "APST round-trip decode mismatch");

constexpr bool isNonOp(const Psd &p) {
    return (p.flags & kPsFlagNonOp) != 0u;
}

constexpr uint32_t maxPowerMilliWatts(const Psd &p) {
    return (p.flags & kPsFlagMaxPowerScale) ? (uint32_t(p.maxPower) / 10u)
                                            : (uint32_t(p.maxPower) * 10u);
}

inline Psd parsePsd(const uint8_t *idCtrl, uint8_t index) {
    const uint8_t *p = idCtrl + kOffPsdBase + size_t(index) * kPsdStride;
    Psd psd{};
    psd.maxPower   = readLe16(p + 0u);
    psd.flags      = p[3u];
    psd.entryLatUs = readLe32(p + 4u);
    psd.exitLatUs  = readLe32(p + 8u);
    return psd;
}

// Parse Identify Controller (4096 B) and synthesize a latency-bounded APST table
// walking from deepest state (NPSS) up to PS0, matching Linux nvme_configure_apst().
// Honors NVME_QUIRK_NO_DEEPEST_PS when ctrlPciId matches a quirked controller.
// Never selects operational states, PS0, or states exceeding safe latency caps.
inline Plan buildPlan(const uint8_t *idCtrl, size_t len = kIdentifyBytes,
                      uint32_t ctrlPciId = 0u, const Policy &policy = {}) {
    Plan plan{};
    if (!idCtrl || len < kIdentifyBytes) return plan;

    plan.npss = idCtrl[kOffNpss];
    plan.apstaRaw = idCtrl[kOffApsta];
    plan.apstaSupported = (plan.apstaRaw & 1u) != 0u;
    plan.skipDeepest = noDeepestPsQuirk(ctrlPciId);
    if (!plan.apstaSupported || plan.npss == 0u || plan.npss >= kMaxPowerStates)
        return plan;

    uint64_t target = 0ULL;
    unsigned lastTier = 3u; // 3 = none, 2 = secondary chosen, 1 = primary chosen
    for (int s = int(plan.npss); s >= 0; --s) {
        if (target != 0ULL) plan.entries[s] = target;
        if (s == 0) continue;
        // Match Linux nvme_configure_apst() NVME_QUIRK_NO_DEEPEST_PS:
        // do not allow transitions into the deepest state (s == NPSS).
        if (s == int(plan.npss) && plan.skipDeepest) continue;

        const Psd psd = parsePsd(idCtrl, static_cast<uint8_t>(s));
        if (!isNonOp(psd)) continue;

        const uint64_t exitUs = psd.exitLatUs;
        const uint64_t totalUs = uint64_t(psd.entryLatUs) + exitUs;
        if (exitUs > policy.maxExitLatUs || totalUs > policy.maxTotalLatUs) continue;

        if (policy.primaryTimeoutMs > 0u && totalUs <= policy.primaryMaxTotalLatUs) {
            if (lastTier > 1u) {
                lastTier = 1u;
                target = encodeEntry(static_cast<uint8_t>(s), policy.primaryTimeoutMs);
                plan.primaryState = static_cast<uint8_t>(s);
                plan.primaryTimeoutMs = decodeItptMs(target);
                plan.primaryTotalLatUs = static_cast<uint32_t>(totalUs);
                plan.primaryMaxPowerMw = maxPowerMilliWatts(psd);
            }
        } else if (policy.secondaryTimeoutMs > 0u && totalUs <= policy.secondaryMaxTotalLatUs) {
            if (lastTier > 2u) {
                lastTier = 2u;
                target = encodeEntry(static_cast<uint8_t>(s), policy.secondaryTimeoutMs);
                plan.secondaryState = static_cast<uint8_t>(s);
                plan.secondaryTimeoutMs = decodeItptMs(target);
                plan.secondaryTotalLatUs = static_cast<uint32_t>(totalUs);
                plan.secondaryMaxPowerMw = maxPowerMilliWatts(psd);
            }
        }
    }

    plan.targetCount = static_cast<uint8_t>(
        (plan.primaryState != kNoState ? 1u : 0u) +
        (plan.secondaryState != kNoState ? 1u : 0u));
    plan.eligible = (plan.targetCount > 0u) && (plan.entries[0] != 0ULL);
    return plan;
}

inline bool serializeTable(const Plan &plan, void *dst, size_t dstBytes) {
    if (!dst || dstBytes < kTableBytes) return false;
    auto *out = static_cast<uint8_t *>(dst);
    const size_t zeroBytes = dstBytes >= kTableDmaBytes ? kTableDmaBytes : dstBytes;
    memset(out, 0, zeroBytes);
    for (unsigned i = 0u; i < kMaxPowerStates; ++i)
        writeLe64(out + i * 8u, plan.entries[i]);
    return true;
}

inline const char *statusName(Status st) {
    switch (st) {
    case Status::NotChecked:        return "unchecked";
    case Status::DisabledByBootArg: return "off-arg";
    case Status::Unsupported:       return "unsupported";
    case Status::NoEligibleState:   return "no-state";
    case Status::Planned:           return "planned";
    case Status::Enabled:           return "on";
    case Status::CommandError:      return "cmd-err";
    case Status::TransportError:    return "tx-err";
    case Status::InvalidBuffer:     return "bad-buf";
    }
    return "unknown";
}

inline size_t formatSummary(const State &st, char *out, size_t outBytes) {
    if (!out || outBytes == 0u) return 0u;
    const Plan &p = st.plan;
    const char *quirk = p.skipDeepest ? " quirk=no-deepest" : "";
    int n = 0;
    if (st.status == Status::Enabled) {
        if (p.primaryState != kNoState && p.secondaryState != kNoState) {
            n = snprintf(out, outBytes,
                         "apst=on apsta=%u npss=%u%s t1=PS%u(%ums,%uus,%umW) t2=PS%u(%ums,%uus,%umW) cqe=0x%08x",
                         unsigned(p.apstaRaw), unsigned(p.npss), quirk,
                         unsigned(p.primaryState), unsigned(p.primaryTimeoutMs),
                         unsigned(p.primaryTotalLatUs), unsigned(p.primaryMaxPowerMw),
                         unsigned(p.secondaryState), unsigned(p.secondaryTimeoutMs),
                         unsigned(p.secondaryTotalLatUs), unsigned(p.secondaryMaxPowerMw),
                         unsigned(st.cqeStatus));
        } else if (p.primaryState != kNoState) {
            n = snprintf(out, outBytes,
                         "apst=on apsta=%u npss=%u%s t1=PS%u(%ums,%uus,%umW) cqe=0x%08x",
                         unsigned(p.apstaRaw), unsigned(p.npss), quirk,
                         unsigned(p.primaryState), unsigned(p.primaryTimeoutMs),
                         unsigned(p.primaryTotalLatUs), unsigned(p.primaryMaxPowerMw),
                         unsigned(st.cqeStatus));
        } else if (p.secondaryState != kNoState) {
            n = snprintf(out, outBytes,
                         "apst=on apsta=%u npss=%u%s t2=PS%u(%ums,%uus,%umW) cqe=0x%08x",
                         unsigned(p.apstaRaw), unsigned(p.npss), quirk,
                         unsigned(p.secondaryState), unsigned(p.secondaryTimeoutMs),
                         unsigned(p.secondaryTotalLatUs), unsigned(p.secondaryMaxPowerMw),
                         unsigned(st.cqeStatus));
        } else {
            n = snprintf(out, outBytes, "apst=on apsta=%u npss=%u%s cqe=0x%08x",
                         unsigned(p.apstaRaw), unsigned(p.npss), quirk, unsigned(st.cqeStatus));
        }
    } else if (st.status == Status::CommandError || st.status == Status::TransportError) {
        n = snprintf(out, outBytes, "apst=%s apsta=%u npss=%u%s cqe=0x%08x",
                     statusName(st.status), unsigned(p.apstaRaw), unsigned(p.npss), quirk,
                     unsigned(st.cqeStatus));
    } else {
        n = snprintf(out, outBytes, "apst=%s apsta=%u npss=%u%s",
                     statusName(st.status), unsigned(p.apstaRaw), unsigned(p.npss), quirk);
    }
    if (n < 0) {
        out[0] = '\0';
        return 0u;
    }
    const size_t len = static_cast<size_t>(n);
    return len >= outBytes ? (outBytes - 1u) : len;
}

} // namespace GaokunNvmeApst
