// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure integer-only NVMe Admin Get Log Page (LID=0x02 SMART / Health Information)
// parser, Kelvin validator, lock-free single-writer seqlock cache, and fault-latch
// poll state machine for Gaokun3 internal NVMe.
// Strictly -mgeneral-regs-only safe (zero floating-point, zero MMIO, zero locks).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace GaokunNvmeSmart {

constexpr uint32_t kAdminOpGetLogPage    = 0x02u;
constexpr uint32_t kLogIdSmart           = 0x02u;
constexpr uint32_t kSmartBytes           = 512u;
constexpr uint32_t kIdentifyBytes        = 4096u;
constexpr uint32_t kSmartUserClientType  = 0x0Cu;
constexpr uint32_t kSelSmartReadData     = 0u;
constexpr uint32_t kSelGetIdentifyData   = 1u;
constexpr uint32_t kSelGetLogPage        = 5u;
constexpr uint32_t kSelGetCriticalWarn   = 18u;
constexpr uint32_t kMaxLogPageNumDwords  = 65536u;
constexpr char     kPropNvmeSmartCapable[] = "NVMe SMART Capable";
constexpr char     kPropCfPlugInTypes[]    = "IOCFPlugInTypes";
constexpr char     kSmartPlugInTypeUuid[]  = "AA0FA6F9-C2D6-457F-B10B-59A13253292F";
constexpr char     kSmartPlugInName[]      = "NVMeSMARTLib.plugin";
// Disjoint upper half of Admin CQ page 1 (r.dma[1] + 0x800, VA pages + 1536,
// bytes [0x800..0x9FF]). Admin CQ uses only [0x000..0x0FF] (1792 B gap),
// 0x800 + 512 <= 4096 (single-page PRP1, no PRP2), and no APFS/LogIO path ever
// touches page 1 — quarantining any late DMA after timeout off the root disk.
constexpr uint32_t kSmartDmaOffset       = 0x800u;
constexpr uint32_t kSmartNsid            = 0xFFFFFFFFu;
// NVMe 1.0..2.0 binary-identical CDW10: NUMDL = (512/4 - 1) = 127 (0x7F), LID = 0x02.
constexpr uint32_t kSmartCdw10           = ((kSmartBytes / 4u - 1u) << 16) | kLogIdSmart;
constexpr uint32_t kSmartInFlightSleepMs = 1u;          // 1 ms idle sleep cadence while in-flight
constexpr unsigned kSmartTimeoutMs       = 300u;        // 300 ms monotonic in-flight timeout
constexpr uint64_t kSmartPollIntervalUs     = 10000000ULL;  // 10 s active/legacy paced poll
constexpr uint64_t kSmartStaleUs            = 35000000ULL;  // 35 s active/legacy staleness expiry
constexpr uint64_t kSmartIdlePollIntervalUs = 60000000ULL;  // 60 s P0-A5 idle paced poll
constexpr uint64_t kSmartIdleStaleUs        = 150000000ULL; // 150 s P0-A5 staleness expiry (2.5x)
constexpr uint16_t kMinKelvin            = 223u;        // -50 C
constexpr uint16_t kMaxKelvin            = 423u;        // +150 C
constexpr unsigned kMaxConsecutiveErrors = 3u;

enum class ReadStatus : uint8_t {
    Ok = 0,          // CQE succeeded, 512 B payload valid, Admin SQ/CQ advanced
    Pending,         // Admin command submitted / still in-flight (non-blocking)
    CommandError,    // Clean CQE status error, Admin CQ head advanced cleanly
    Timeout,         // No CQE within kSmartTimeoutMs (300 ms) -> Admin SQ/CQ uncertain -> permanent latch
    BadCqe,          // CID/SQID mismatch -> Admin SQ/CQ uncertain -> permanent latch
    NotReady,        // Invalid pages/DMA state before ringing hardware
};

// Tracks one in-flight non-blocking Admin Get Log Page (LID=0x02) command on
// Admin SQ0/CQ0. Owned exclusively by the single gaokun-nvme worker thread.
struct SmartPending {
    bool     active      = false;
    unsigned index       = 0u;
    unsigned slot        = 0u;
    unsigned next        = 0u;
    uint16_t cid         = 0u;
    uint32_t wantPhase   = 0u;
    uint64_t submittedUs = 0ULL;
};

inline uint16_t loadLe16(const uint8_t *p) {
    return static_cast<uint16_t>(uint16_t(p[0]) | (uint16_t(p[1]) << 8));
}

inline uint64_t loadLe64(const uint8_t *p) {
    uint64_t v = 0ULL;
    memcpy(&v, p, sizeof(v));
    return v;
}

// Convert integer Kelvin from NVMe SMART log to tenths of a degree Celsius.
// Rejects 0 (unreported), 0xFFFF, and physically implausible readings outside [-50, +150] C.
inline bool kelvinToDeciC(uint16_t rawK, int32_t &outDeciC) {
    if (rawK < kMinKelvin || rawK > kMaxKelvin) return false;
    outDeciC = (static_cast<int32_t>(rawK) - 273) * 10;
    return true;
}

struct SmartSample {
    uint64_t updatedUs        = 0ULL;
    int32_t  compositeDeciC   = -32768;
    int32_t  sensor1DeciC     = -32768;
    int32_t  sensor2DeciC     = -32768;
    uint8_t  tempValidMask    = 0u; // bit0=composite, bit1=sensor1, bit2=sensor2
    uint8_t  criticalWarning  = 0u;
    uint8_t  availSpare       = 0u;
    uint8_t  spareThreshold   = 0u;
    uint8_t  percentUsed      = 0u;
    uint64_t dataUnitsRead    = 0ULL;
    uint64_t dataUnitsWritten = 0ULL;
    uint64_t powerCycles      = 0ULL;
    uint64_t powerOnHours     = 0ULL;
    uint64_t unsafeShutdowns  = 0ULL;
    uint64_t mediaErrors      = 0ULL;
};

// Parse 512-byte NVMe SMART / Health Information Log (NVMe Base Spec 5.14.1.2).
// Returns true if Composite Temperature is physically valid; all valid fields
// are still populated in `out` regardless so callers can inspect health metrics.
inline bool parseSmartLog(const uint8_t raw[kSmartBytes], uint64_t nowUs, SmartSample &out) {
    out = {};
    if (!raw) return false;
    out.updatedUs        = nowUs ? nowUs : 1ULL;
    out.criticalWarning  = raw[0];
    out.availSpare       = raw[3];
    out.spareThreshold   = raw[4];
    out.percentUsed      = raw[5];
    out.dataUnitsRead    = loadLe64(raw + 32);
    out.dataUnitsWritten = loadLe64(raw + 48);
    out.powerCycles      = loadLe64(raw + 112);
    out.powerOnHours     = loadLe64(raw + 128);
    out.unsafeShutdowns  = loadLe64(raw + 144);
    out.mediaErrors      = loadLe64(raw + 160);

    int32_t dC = -32768;
    if (kelvinToDeciC(loadLe16(raw + 1), dC)) {
        out.compositeDeciC = dC;
        out.tempValidMask |= 1u;
    }
    if (kelvinToDeciC(loadLe16(raw + 200), dC)) {
        out.sensor1DeciC = dC;
        out.tempValidMask |= 2u;
    }
    if (kelvinToDeciC(loadLe16(raw + 202), dC)) {
        out.sensor2DeciC = dC;
        out.tempValidMask |= 4u;
    }
    return (out.tempValidMask & 1u) != 0u;
}

// Immutable boot-captured 4 KiB Identify Controller (CNS=1) and Identify
// Namespace (CNS=0, NSID=active) pages for zero-MMIO GetIdentifyData (sel 1).
struct IdentifyPages {
    uint32_t ready = 0u;
    uint32_t nsid  = 0u;
    uint8_t  controller[kIdentifyBytes]{};
    uint8_t  ns[kIdentifyBytes]{};
};

// Lock-free single-writer seqlock cache for O(1) zero-MMIO, zero-lock telemetry reads.
// Writer runs exclusively on the gaokun-nvme worker thread; readers (AppleSMC /
// hw.gaokun.telemetry / NVMeSMARTLib UserClient) never block and never touch NVMe
// queues or locks.
struct SmartCache {
    static constexpr size_t kRawWords = kSmartBytes / sizeof(uint64_t);
    uint32_t seq             = 0u;
    uint64_t updatedUs       = 0ULL;
    uint32_t compositeBits   = 0u;
    uint32_t sensor1Bits     = 0u;
    uint32_t sensor2Bits     = 0u;
    uint32_t packedFlags     = 0u; // [7:0]=tempMask [15:8]=critWarn [23:16]=availSpare [31:24]=pctUsed
    uint32_t spareThresh     = 0u;
    uint64_t dataRead        = 0ULL;
    uint64_t dataWritten     = 0ULL;
    uint64_t powerCycles     = 0ULL;
    uint64_t powerOnHours    = 0ULL;
    uint64_t unsafeShutdowns = 0ULL;
    uint64_t mediaErrors     = 0ULL;
    uint64_t rawWords[kRawWords]{};

    void publish(const SmartSample &s, const uint8_t raw[kSmartBytes] = nullptr) {
        const uint32_t packed =
            uint32_t(s.tempValidMask) |
            (uint32_t(s.criticalWarning) << 8) |
            (uint32_t(s.availSpare) << 16) |
            (uint32_t(s.percentUsed) << 24);
        const uint32_t cur = __atomic_load_n(&seq, __ATOMIC_RELAXED);
        __atomic_store_n(&seq, cur + 1u, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_ACQ_REL);
        __atomic_store_n(&updatedUs, s.updatedUs, __ATOMIC_RELAXED);
        __atomic_store_n(&compositeBits, static_cast<uint32_t>(s.compositeDeciC), __ATOMIC_RELAXED);
        __atomic_store_n(&sensor1Bits, static_cast<uint32_t>(s.sensor1DeciC), __ATOMIC_RELAXED);
        __atomic_store_n(&sensor2Bits, static_cast<uint32_t>(s.sensor2DeciC), __ATOMIC_RELAXED);
        __atomic_store_n(&packedFlags, packed, __ATOMIC_RELAXED);
        __atomic_store_n(&spareThresh, uint32_t(s.spareThreshold), __ATOMIC_RELAXED);
        __atomic_store_n(&dataRead, s.dataUnitsRead, __ATOMIC_RELAXED);
        __atomic_store_n(&dataWritten, s.dataUnitsWritten, __ATOMIC_RELAXED);
        __atomic_store_n(&powerCycles, s.powerCycles, __ATOMIC_RELAXED);
        __atomic_store_n(&powerOnHours, s.powerOnHours, __ATOMIC_RELAXED);
        __atomic_store_n(&unsafeShutdowns, s.unsafeShutdowns, __ATOMIC_RELAXED);
        __atomic_store_n(&mediaErrors, s.mediaErrors, __ATOMIC_RELAXED);
        for (size_t i = 0; i < kRawWords; ++i) {
            uint64_t w = 0ULL;
            if (raw) memcpy(&w, raw + i * sizeof(uint64_t), sizeof(w));
            __atomic_store_n(&rawWords[i], w, __ATOMIC_RELAXED);
        }
        __atomic_store_n(&seq, cur + 2u, __ATOMIC_RELEASE);
    }

    void invalidate() {
        SmartSample empty{};
        publish(empty, nullptr);
    }

    bool snapshot(SmartSample &out) const {
        for (unsigned tries = 0u; tries < 8u; ++tries) {
            const uint32_t s1 = __atomic_load_n(&seq, __ATOMIC_ACQUIRE);
            if (s1 & 1u) continue;
            const uint64_t ts  = __atomic_load_n(&updatedUs, __ATOMIC_RELAXED);
            const uint32_t c0  = __atomic_load_n(&compositeBits, __ATOMIC_RELAXED);
            const uint32_t c1  = __atomic_load_n(&sensor1Bits, __ATOMIC_RELAXED);
            const uint32_t c2  = __atomic_load_n(&sensor2Bits, __ATOMIC_RELAXED);
            const uint32_t fl  = __atomic_load_n(&packedFlags, __ATOMIC_RELAXED);
            const uint32_t sth = __atomic_load_n(&spareThresh, __ATOMIC_RELAXED);
            const uint64_t dr  = __atomic_load_n(&dataRead, __ATOMIC_RELAXED);
            const uint64_t dw  = __atomic_load_n(&dataWritten, __ATOMIC_RELAXED);
            const uint64_t pc  = __atomic_load_n(&powerCycles, __ATOMIC_RELAXED);
            const uint64_t poh = __atomic_load_n(&powerOnHours, __ATOMIC_RELAXED);
            const uint64_t ush = __atomic_load_n(&unsafeShutdowns, __ATOMIC_RELAXED);
            const uint64_t me  = __atomic_load_n(&mediaErrors, __ATOMIC_RELAXED);
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const uint32_t s2 = __atomic_load_n(&seq, __ATOMIC_RELAXED);
            if (s1 == s2) {
                out.updatedUs        = ts;
                out.compositeDeciC   = static_cast<int32_t>(c0);
                out.sensor1DeciC     = static_cast<int32_t>(c1);
                out.sensor2DeciC     = static_cast<int32_t>(c2);
                out.tempValidMask    = static_cast<uint8_t>(fl & 0xFFu);
                out.criticalWarning  = static_cast<uint8_t>((fl >> 8) & 0xFFu);
                out.availSpare       = static_cast<uint8_t>((fl >> 16) & 0xFFu);
                out.percentUsed      = static_cast<uint8_t>((fl >> 24) & 0xFFu);
                out.spareThreshold   = static_cast<uint8_t>(sth & 0xFFu);
                out.dataUnitsRead    = dr;
                out.dataUnitsWritten = dw;
                out.powerCycles      = pc;
                out.powerOnHours     = poh;
                out.unsafeShutdowns  = ush;
                out.mediaErrors      = me;
                return true;
            }
        }
        return false;
    }

    bool readFresh(uint64_t nowUs, SmartSample &out, uint64_t maxAgeUs = kSmartStaleUs) const {
        if (!snapshot(out)) return false;
        if (out.updatedUs == 0ULL || nowUs < out.updatedUs) return false;
        const uint64_t limit = maxAgeUs ? maxAgeUs : kSmartStaleUs;
        return (nowUs - out.updatedUs) <= limit;
    }

    bool snapshotRaw(uint64_t &outUpdatedUs, uint8_t outRaw[kSmartBytes],
                     uint8_t *outCritWarn = nullptr) const {
        if (!outRaw) return false;
        for (unsigned tries = 0u; tries < 8u; ++tries) {
            const uint32_t s1 = __atomic_load_n(&seq, __ATOMIC_ACQUIRE);
            if (s1 & 1u) continue;
            const uint64_t ts = __atomic_load_n(&updatedUs, __ATOMIC_RELAXED);
            const uint32_t fl = __atomic_load_n(&packedFlags, __ATOMIC_RELAXED);
            for (size_t i = 0; i < kRawWords; ++i) {
                const uint64_t w = __atomic_load_n(&rawWords[i], __ATOMIC_RELAXED);
                memcpy(outRaw + i * sizeof(uint64_t), &w, sizeof(w));
            }
            __atomic_thread_fence(__ATOMIC_ACQUIRE);
            const uint32_t s2 = __atomic_load_n(&seq, __ATOMIC_RELAXED);
            if (s1 == s2) {
                outUpdatedUs = ts;
                if (outCritWarn) *outCritWarn = static_cast<uint8_t>((fl >> 8) & 0xFFu);
                return true;
            }
        }
        return false;
    }

    bool readFreshRaw(uint64_t nowUs, uint8_t outRaw[kSmartBytes],
                      uint8_t *outCritWarn = nullptr,
                      uint64_t maxAgeUs = kSmartStaleUs) const {
        uint64_t ts = 0ULL;
        if (!snapshotRaw(ts, outRaw, outCritWarn)) return false;
        if (ts == 0ULL || nowUs < ts) return false;
        const uint64_t limit = maxAgeUs ? maxAgeUs : kSmartStaleUs;
        return (nowUs - ts) <= limit;
    }
};

// Pure-integer read-only NVMeSMARTLib UserClient selector & bounds planner.
// Enforces the strict 4-selector read-only allowlist (0, 1, 5 LID=0x02, 18).
enum class UcAction : uint8_t {
    RejectUnsupported = 0, // kIOReturnUnsupported (0xe00002c7)
    RejectBadArg,          // kIOReturnBadArgument (0xe00002c2)
    CopySmartRaw,          // selector 0 (512 B) or selector 5 LID=0x02 (<=512 B)
    CopyIdentifyCtrl,      // selector 1 nsid==0 (4096 B)
    CopyIdentifyNs,        // selector 1 nsid==activeNsid (4096 B)
    ReturnCriticalWarning, // selector 18 scalarOutput[0] = (cw != 0 ? 1 : 0)
};

struct UcPlan {
    UcAction action    = UcAction::RejectUnsupported;
    uint64_t userVA    = 0ULL;
    uint32_t copyBytes = 0u;
};

inline bool validUserRange(uint64_t userVA, uint32_t len) {
    return userVA != 0ULL && len != 0u && userVA <= (UINT64_MAX - uint64_t(len));
}

// Balanced user-buffer writer: enforces task identity (blocks kernel_task and
// cross-task Mach port confused-deputy writes), VA overflow bounds, and strict
// prepare(dirIn) / writeBytes / complete(dirIn) / release() pairing on all paths.
template <typename TaskT, typename CreateDescFn>
inline int writeUserDescriptor(uint64_t userVA, const void *src, uint32_t len,
                               TaskT owningTask, TaskT currentTask, TaskT kernelTask,
                               uint32_t dirIn, int rcSuccess, int rcNotPermitted,
                               int rcBadArg, int rcNoMem, int rcVmErr,
                               CreateDescFn createDesc) {
    if (!owningTask || owningTask == kernelTask || currentTask != owningTask)
        return rcNotPermitted;
    if (!src || !validUserRange(userVA, len))
        return rcBadArg;
    auto *md = createDesc(userVA, len, dirIn, owningTask);
    if (!md) return rcNoMem;
    const int prep = md->prepare(dirIn);
    if (prep != rcSuccess) {
        md->release();
        return prep;
    }
    const uint64_t wrote = md->writeBytes(0, src, len);
    const int comp = md->complete(dirIn);
    md->release();
    if (wrote != len) return rcVmErr;
    return comp;
}

inline UcPlan planSmartUserClientCall(uint32_t selector,
                                      const uint64_t *scalarInput, uint32_t scalarInputCount,
                                      const void *structInput, uint32_t structInputSize,
                                      uint32_t scalarOutputCount, uint32_t structOutputSize,
                                      bool hasOolDescriptors, uint32_t activeNsid) {
    UcPlan plan{};
    if (hasOolDescriptors || structOutputSize != 0u) {
        plan.action = UcAction::RejectBadArg;
        return plan;
    }
    if (selector == kSelSmartReadData) {
        if (!scalarInput || scalarInputCount != 1u || structInputSize != 0u ||
            scalarOutputCount != 0u || !validUserRange(scalarInput[0], kSmartBytes)) {
            plan.action = UcAction::RejectBadArg;
            return plan;
        }
        plan.action = UcAction::CopySmartRaw;
        plan.userVA = scalarInput[0];
        plan.copyBytes = kSmartBytes;
        return plan;
    }
    if (selector == kSelGetIdentifyData) {
        if (!structInput || structInputSize != 12u || scalarInputCount != 0u ||
            scalarOutputCount != 0u) {
            plan.action = UcAction::RejectBadArg;
            return plan;
        }
        uint64_t userVA = 0ULL;
        uint32_t nsid = 0u;
        memcpy(&userVA, structInput, 8u);
        memcpy(&nsid, static_cast<const uint8_t *>(structInput) + 8u, 4u);
        if (!validUserRange(userVA, kIdentifyBytes)) {
            plan.action = UcAction::RejectBadArg;
            return plan;
        }
        if (nsid == 0u) {
            plan.action = UcAction::CopyIdentifyCtrl;
            plan.userVA = userVA;
            plan.copyBytes = kIdentifyBytes;
            return plan;
        }
        if (activeNsid != 0u && nsid == activeNsid) {
            plan.action = UcAction::CopyIdentifyNs;
            plan.userVA = userVA;
            plan.copyBytes = kIdentifyBytes;
            return plan;
        }
        plan.action = UcAction::RejectBadArg;
        return plan;
    }
    if (selector == kSelGetLogPage) {
        if (!structInput || structInputSize != 16u || scalarInputCount != 0u ||
            scalarOutputCount != 0u) {
            plan.action = UcAction::RejectBadArg;
            return plan;
        }
        uint64_t userVA = 0ULL;
        uint32_t logPageId = 0u;
        uint32_t numDwords = 0u;
        memcpy(&userVA, structInput, 8u);
        memcpy(&logPageId, static_cast<const uint8_t *>(structInput) + 8u, 4u);
        memcpy(&numDwords, static_cast<const uint8_t *>(structInput) + 12u, 4u);
        if (numDwords >= kMaxLogPageNumDwords) {
            plan.action = UcAction::RejectBadArg;
            return plan;
        }
        const uint32_t bytes = (numDwords + 1u) * 4u;
        if (!validUserRange(userVA, bytes)) {
            plan.action = UcAction::RejectBadArg;
            return plan;
        }
        if (logPageId != kLogIdSmart || bytes > kSmartBytes) {
            plan.action = UcAction::RejectUnsupported;
            return plan;
        }
        plan.action = UcAction::CopySmartRaw;
        plan.userVA = userVA;
        plan.copyBytes = bytes;
        return plan;
    }
    if (selector == kSelGetCriticalWarn) {
        if (scalarInputCount != 0u || structInputSize != 0u || scalarOutputCount < 1u) {
            plan.action = UcAction::RejectBadArg;
            return plan;
        }
        plan.action = UcAction::ReturnCriticalWarning;
        return plan;
    }
    plan.action = UcAction::RejectUnsupported;
    return plan;
}

// Bounded fault-latch polling state machine owned exclusively by the gaokun-nvme worker.
struct PollState {
    bool         enabled     = false;
    bool         faulted     = false;
    bool         unsupported = false;
    bool         loggedBoot  = false;
    unsigned     errStreak   = 0u;
    uint32_t     polls       = 0u;
    uint32_t     errors      = 0u;
    uint64_t     lastPollUs  = 0ULL;
    uint64_t     nextPollUs  = 0ULL;
    SmartPending pending{};

    bool active() const { return enabled && !faulted && !unsupported; }

    bool inFlight() const { return active() && pending.active; }

    uint64_t effectiveNextPollUs(uint64_t pollIntervalUs = kSmartPollIntervalUs) const {
        const uint64_t interval = pollIntervalUs ? pollIntervalUs : kSmartPollIntervalUs;
        if (lastPollUs == 0ULL) return nextPollUs;
        const uint64_t capped = lastPollUs <= UINT64_MAX - interval
                                    ? lastPollUs + interval
                                    : UINT64_MAX;
        return capped < nextPollUs ? capped : nextPollUs;
    }

    bool due(uint64_t nowUs, uint64_t pollIntervalUs = kSmartPollIntervalUs) const {
        return active() && !pending.active && nowUs >= effectiveNextPollUs(pollIntervalUs);
    }

    uint32_t sleepMs(uint64_t nowUs, uint64_t pollIntervalUs = kSmartPollIntervalUs) const {
        if (!active()) return 0u;
        if (pending.active) return kSmartInFlightSleepMs;
        const uint64_t interval = pollIntervalUs ? pollIntervalUs : kSmartPollIntervalUs;
        const uint64_t targetUs = effectiveNextPollUs(interval);
        if (nowUs >= targetUs) return 1u;
        const uint64_t remUs = targetUs - nowUs;
        const uint64_t ms = (remUs + 999ULL) / 1000ULL;
        const uint64_t maxMs = interval / 1000ULL;
        return ms > maxMs ? static_cast<uint32_t>(maxMs) : static_cast<uint32_t>(ms);
    }

    // Returns true iff this terminal outcome newly latched faulted or unsupported.
    bool noteResult(ReadStatus st, uint64_t nowUs, uint64_t pollIntervalUs = kSmartPollIntervalUs) {
        if (st == ReadStatus::Pending) return false;
        pending = {};
        ++polls;
        lastPollUs = nowUs ? nowUs : 1ULL;
        const uint64_t interval = pollIntervalUs ? pollIntervalUs : kSmartPollIntervalUs;
        const uint64_t nextUs = nowUs <= UINT64_MAX - interval
                                    ? nowUs + interval
                                    : UINT64_MAX;
        if (st == ReadStatus::Ok) {
            errStreak = 0u;
            nextPollUs = nextUs;
            return false;
        }
        ++errors;
        if (st == ReadStatus::Timeout || st == ReadStatus::BadCqe) {
            faulted = true;
            return true;
        }
        if (st == ReadStatus::NotReady) {
            unsupported = true;
            return true;
        }
        if (++errStreak >= kMaxConsecutiveErrors) {
            unsupported = true;
            return true;
        }
        nextPollUs = nextUs;
        return false;
    }
};

} // namespace GaokunNvmeSmart
