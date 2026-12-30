// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adreno 690 (SC8280XP) GMU Inter-Frame Power Collapse (IFPC) register tables,
// A6xx cpu_gpu_lock power-up restore list packer, IRQ fence poll, and
// TOCTOU-free Burst-Lease state machine.
//
// Hardware ABI verified against:
//   - Pinned a660_sqe.fw (v0x016dc112, 43,292 B)
//   - gaokun3-linux drivers/gpu/drm/msm/adreno/{a6xx_gpu.h,a6xx_gpu.c,a6xx_catalog.c}
//   - Qualcomm SM8350 KGSL adreno_a6xx.{h,c} (a6xx/a650 IFPC reglist)
//   - Hardware bring-up credit: KarenKastlana (PR #114, 3461bff)
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun::ifpc {

// A6xx cpu_gpu_lock header (gaokun3-linux a6xx_gpu.h:20-35, KGSL adreno_a6xx.h:170-176).
// CRITICAL: A6xx packs two uint16_t fields (list_length, list_offset) in DWORDS at +12/+14.
// Do NOT substitute the A7xx {u8, u8, u16} pair/triplet layout.
struct A6xxCpuGpuLockHeader {
    uint32_t gpu_req;
    uint32_t cpu_req;
    uint32_t turn;
    uint16_t list_length; // total DWORDS = 2 * (kPwrupIfpcCount + kPwrupDynCount)
    uint16_t list_offset; // start DWORD of dynamic/preempt section = 2 * kPwrupIfpcCount
};
static_assert(sizeof(A6xxCpuGpuLockHeader) == 16u, "A6xx cpu_gpu_lock header must be 16 bytes");
static_assert(offsetof(A6xxCpuGpuLockHeader, list_length) == 12u, "list_length offset");
static_assert(offsetof(A6xxCpuGpuLockHeader, list_offset) == 14u, "list_offset offset");

constexpr uint32_t kPwrupIfpcCount = 52u;
constexpr uint32_t kPwrupDynCount = 38u;
constexpr uint32_t kPwrupTotalCount = kPwrupIfpcCount + kPwrupDynCount;
constexpr uint16_t kPwrupListOffsetDwords = uint16_t(kPwrupIfpcCount * 2u);
constexpr uint16_t kPwrupListLengthDwords = uint16_t(kPwrupTotalCount * 2u);
constexpr size_t kPwrupHeaderBytes = sizeof(A6xxCpuGpuLockHeader);
constexpr size_t kPwrupTotalBytes = kPwrupHeaderBytes + size_t(kPwrupTotalCount) * 8u;
constexpr size_t kPwrupPageBytes = 4096u;
static_assert(kPwrupTotalCount == 90u && kPwrupListOffsetDwords == 104u &&
              kPwrupListLengthDwords == 180u && kPwrupTotalBytes == 736u &&
              kPwrupTotalBytes <= kPwrupPageBytes);

// CP_ME_INIT packet constants (gaokun3-linux a6xx_gpu.c:965-1005).
constexpr uint32_t kCpMeInitMaskLegacy = 0x0000002fu;
constexpr uint32_t kCpMeInitMaskIfpc = 0x0000016fu; // BIT(0|1|2|3|5|6|8)
constexpr uint32_t kCpMeInitPayloadLegacy = 8u;
constexpr uint32_t kCpMeInitPayloadIfpc = 10u;

// A690 GMU IFPC configuration (do NOT set unsupported SPTPRAC bit 2 on A690;
// do NOT write GMU_CX_GMU_WFI_CONFIG 0x5002 on a660/Gen4).
constexpr uint32_t kGmuInterFrameCtrlOff = 0x9c40400u;
constexpr uint32_t kGmuInterFrameCtrlOn = 0x9c40403u; // IFPC_ENABLE | HM_POWER_COLLAPSE_ENABLE
constexpr uint32_t kGmuInterFrameHyst = 0x000a1680u;  // 300 us main + 0.5 us short @ 19.2 MHz

// Primary IRQ AHB fence poll budget (gaokun3-linux a6xx_gpu.c irq_poll_fence: 100 x 1 us).
constexpr uint32_t kIrqFencePollLimit = 100u;

// Burst-Lease idle holdoff windows (default 80 ms covers ~5x 60 Hz frames
// without OOB thrashing; runtime tunable via kern.gaokun_ifpc_hold_ms in 40..100 ms).
constexpr uint32_t kMinIdleHoldoffMs = 40u;
constexpr uint32_t kMaxIdleHoldoffMs = 100u;
constexpr uint32_t kDefaultIdleHoldoffMs = 80u;
constexpr uint64_t kIdleHoldoffNs = uint64_t(kDefaultIdleHoldoffMs) * 1000000ULL;
constexpr uint64_t kPanelOffHoldoffNs = 10000000ULL; // 10 ms debounce after last MMIO on panel-off
constexpr uint32_t kMinIdleSleepCapMs = 14u;         // > 10 ms CX ReadingWindow minDt

// IFPC-only restore list (52 dwords): KGSL a6xx_ifpc_pwrup_reglist (36) +
// a650_ifpc_pwrup_reglist (16).
inline constexpr uint32_t kA690IfpcRegs[kPwrupIfpcCount] = {
    0x0841u, // CP_CHICKEN_DBG
    0x0843u, // CP_DBG_ECO_CNTL
    0x084fu, // CP_PROTECT_CNTL
    // CP_PROTECT_REG + 0..31
    0x0850u, 0x0851u, 0x0852u, 0x0853u, 0x0854u, 0x0855u, 0x0856u, 0x0857u,
    0x0858u, 0x0859u, 0x085au, 0x085bu, 0x085cu, 0x085du, 0x085eu, 0x085fu,
    0x0860u, 0x0861u, 0x0862u, 0x0863u, 0x0864u, 0x0865u, 0x0866u, 0x0867u,
    0x0868u, 0x0869u, 0x086au, 0x086bu, 0x086cu, 0x086du, 0x086eu, 0x086fu,
    0x098du, // CP_AHB_CNTL
    // CP_PROTECT_REG + 32..47
    0x0870u, 0x0871u, 0x0872u, 0x0873u, 0x0874u, 0x0875u, 0x0876u, 0x0877u,
    0x0878u, 0x0879u, 0x087au, 0x087bu, 0x087cu, 0x087du, 0x087eu, 0x087fu,
};

// IFPC + preemption restore list (38 dwords): exact gaokun3-linux
// a690_pwrup_reglist_regs[] (a6xx_catalog.c:677-717).
// RBBM_PERFCTR_CNTL (0x0500) MUST remain last (KGSL adreno_a6xx.c:2550).
inline constexpr uint32_t kA690DynRegs[kPwrupDynCount] = {
    0x0c01u, // VSC_ADDR_MODE_CNTL
    0x8601u, // GRAS_ADDR_MODE_CNTL
    0x8e05u, // RB_ADDR_MODE_CNTL
    0x9e01u, // PC_ADDR_MODE_CNTL
    0xbe05u, // HLSQ_ADDR_MODE_CNTL
    0xa601u, // VFD_ADDR_MODE_CNTL
    0x9601u, // VPC_ADDR_MODE_CNTL
    0x0e00u, // UCHE_ADDR_MODE_CNTL
    0xae01u, // SP_ADDR_MODE_CNTL
    0xb601u, // TPL1_ADDR_MODE_CNTL
    0x0e05u, 0x0e06u, // UCHE_WRITE_RANGE_MAX lo/hi
    0x0e09u, 0x0e0au, // UCHE_TRAP_BASE lo/hi
    0x0e07u, 0x0e08u, // UCHE_WRITE_THRU_BASE lo/hi
    0x0e0bu, 0x0e0cu, // UCHE_GMEM_RANGE_MIN lo/hi
    0x0e0du, 0x0e0eu, // UCHE_GMEM_RANGE_MAX lo/hi
    0x0e18u, // UCHE_FILTER_CNTL
    0x0e17u, // UCHE_CACHE_WAYS
    0x0e01u, // UCHE_MODE_CNTL
    0x8e08u, // RB_NC_MODE_CNTL
    0xb604u, // TPL1_NC_MODE_CNTL
    0xae02u, // SP_NC_MODE_CNTL
    0x9e00u, // PC_DBG_ECO_CNTL
    0x8e50u, // RB_CONTEXT_SWITCH_GMEM_SAVE_RESTORE_ENABLE
    0x0e3au, // UCHE_GBIF_GX_CONFIG
    0x0e19u, // UCHE_CLIENT_PF
    0xb608u, 0xb609u, 0xb60au, 0xb60bu, 0xb60cu, // TPL1_BICUBIC_WEIGHTS_TABLE(0..4)
    0x0e3cu, // UCHE_CMDQ_CONFIG
    0x0011u, // RBBM_GBIF_CLIENT_QOS_CNTL
    0x0500u, // RBBM_PERFCTR_CNTL (MUST BE LAST)
};
static_assert(kA690DynRegs[kPwrupDynCount - 1u] == 0x0500u, "RBBM_PERFCTR_CNTL must be last");

// Build the A690 A6xx cpu_gpu_lock power-up register restore page into a
// 4-byte-aligned buffer (e.g., pwrupVa in VM_WIMG_WCOMB command memory).
// Returns 0 on success, -1 on invalid arguments/capacity, -2 on MMIO read error.
// Zeroes the full buffer first and leaves the header zeroed on failure.
inline int buildA690PwrupReglist(
    int (*readGpu)(void *, uint32_t, uint32_t *),
    void *cookie,
    volatile uint32_t *outWords,
    size_t capacityBytes,
    size_t *writtenBytes = nullptr)
{
    if (writtenBytes) *writtenBytes = 0;
    if (!readGpu || !outWords || (uintptr_t(outWords) & 3u) != 0u ||
        capacityBytes < kPwrupTotalBytes || (capacityBytes & 3u) != 0u)
        return -1;

    const size_t totalWords = capacityBytes / 4u;
    for (size_t i = 0; i < totalWords; ++i) outWords[i] = 0u;

    uint32_t ifpcVals[kPwrupIfpcCount]{};
    for (uint32_t i = 0; i < kPwrupIfpcCount; ++i) {
        if (readGpu(cookie, kA690IfpcRegs[i], &ifpcVals[i]) != 0) return -2;
    }

    uint32_t dynVals[kPwrupDynCount]{};
    for (uint32_t i = 0; i < kPwrupDynCount; ++i) {
        if (readGpu(cookie, kA690DynRegs[i], &dynVals[i]) != 0) return -2;
    }

    // Populate pairs first, then publish header length/offset word.
    size_t cursor = kPwrupHeaderBytes / 4u;
    for (uint32_t i = 0; i < kPwrupIfpcCount; ++i) {
        outWords[cursor++] = kA690IfpcRegs[i];
        outWords[cursor++] = ifpcVals[i];
    }
    for (uint32_t i = 0; i < kPwrupDynCount; ++i) {
        outWords[cursor++] = kA690DynRegs[i];
        outWords[cursor++] = dynVals[i];
    }

    outWords[0] = 0u; // gpu_req
    outWords[1] = 0u; // cpu_req
    outWords[2] = 0u; // turn
    // Little-endian packed { uint16_t list_length (low 16), uint16_t list_offset (high 16) }.
    outWords[3] = uint32_t(kPwrupListLengthDwords) | (uint32_t(kPwrupListOffsetDwords) << 16);

    if (writtenBytes) *writtenBytes = kPwrupTotalBytes;
    return 0;
}

// Primary IRQ helper matching gaokun3-linux a6xx_gpu.c irq_poll_fence().
// Polls GMU_AO_AHB_FENCE_CTRL (0x9310) up to kIrqFencePollLimit x 1 us until 0.
// Never sleeps; safe in primary interrupt context.
template <typename ReadFenceFn, typename DelayUsFn>
inline bool irqPollFence(
    ReadFenceFn &&readFence,
    DelayUsFn &&delayUs,
    uint32_t &fencePolls,
    uint32_t &fenceTimeouts)
{
    for (uint32_t poll = 0; poll < kIrqFencePollLimit; ++poll) {
        uint32_t fence = 0;
        if (!readFence(fence)) {
            __atomic_fetch_add(&fenceTimeouts, 1u, __ATOMIC_RELAXED);
            return false;
        }
        if (fence == 0u) return true;
        __atomic_fetch_add(&fencePolls, 1u, __ATOMIC_RELAXED);
        if (poll + 1u < kIrqFencePollLimit) delayUs(1u);
    }
    __atomic_fetch_add(&fenceTimeouts, 1u, __ATOMIC_RELAXED);
    return false;
}

struct BurstLeaseStats {
    uint32_t active;
    uint32_t oobHeld;
    uint32_t idleHoldoffMs;
    uint32_t sets;
    uint32_t clears;
    uint32_t gxWasOff;
    uint32_t errs;
    uint32_t setWaitUsTotal;
    uint32_t setWaitUsMax;
    uint32_t setPollsMax;
    uint32_t clearSkipsBusy;
};

struct OobSetOutcome {
    bool ok = false;
    bool gxWasOff = false;
    uint32_t waitUs = 0;
    uint32_t polls = 0;
};

// Pure lock-agnostic Burst-Lease state machine.
// Every mutator MUST be serialized by the caller under a sleeping leaf lock
// (strict lock order: g.lock -> gIfpcLock; NEVER acquired in primary IRQ).
//
// Invariants:
//   - Starts with oobHeld = true after boot A690GmuPowerGx().
//   - acquire() holds OOB_GPU_SET across bursts without clearing on releaseRef(),
//     giving 0 OOB round-trips during 60 Hz / 120 Hz animations.
//   - acquire() fails closed (returns false, leaves oobHeld=false & activeUsers
//     unchanged, bumps errs) on OOB_GPU_SET timeout/CM3_FATAL/I/O error.
//   - tryIdleRelease() clears OOB_GPU_SET ONLY when activeUsers == 0, ringIdle,
//     and quiet window elapsed (default 80 ms normal, 40..100 ms runtime tunable,
//     10 ms debounce on panelOff).
//   - tryIdleRelease() fails safe (keeps oobHeld=true, bumps errs) if OOB_GPU_CLEAR fails.
struct BurstLease {
    uint64_t idleHoldoffNs = kIdleHoldoffNs;
    uint64_t panelOffHoldoffNs = kPanelOffHoldoffNs;
    uint64_t lastActivityNs = 0;
    uint32_t activeUsers = 0;
    bool active = false;
    bool oobHeld = true;
    bool lastTickBusy = false;

    uint32_t sets = 0;
    uint32_t clears = 0;
    uint32_t gxWasOff = 0;
    uint32_t errs = 0;
    uint32_t setWaitUsTotal = 0;
    uint32_t setWaitUsMax = 0;
    uint32_t setPollsMax = 0;
    uint32_t clearSkipsBusy = 0;

    void arm(uint64_t nowNs) {
        active = true;
        oobHeld = true;
        lastTickBusy = false;
        activeUsers = 0;
        lastActivityNs = nowNs;
    }

    uint32_t idleHoldoffMs() const {
        return uint32_t(idleHoldoffNs / 1000000ULL);
    }

    bool setIdleHoldoffMs(uint32_t ms) {
        if (ms < kMinIdleHoldoffMs || ms > kMaxIdleHoldoffMs) return false;
        idleHoldoffNs = uint64_t(ms) * 1000000ULL;
        return true;
    }

    void noteError() {
        ++errs;
    }

    template <typename OobSetFn>
    bool acquire(uint64_t nowNs, OobSetFn &&doOobSet) {
        if (!active) return true;
        if (nowNs > lastActivityNs) lastActivityNs = nowNs;
        if (oobHeld) {
            ++activeUsers;
            return true;
        }
        const OobSetOutcome res = doOobSet();
        if (!res.ok) {
            ++errs;
            return false;
        }
        oobHeld = true;
        lastTickBusy = false;
        ++sets;
        if (res.gxWasOff) ++gxWasOff;
        setWaitUsTotal += res.waitUs;
        if (res.waitUs > setWaitUsMax) setWaitUsMax = res.waitUs;
        if (res.polls > setPollsMax) setPollsMax = res.polls;
        const uint64_t afterNs = nowNs + uint64_t(res.waitUs) * 1000ULL;
        if (afterNs > lastActivityNs) lastActivityNs = afterNs;
        ++activeUsers;
        return true;
    }

    void releaseRef(uint64_t nowNs) {
        if (!active) return;
        if (activeUsers > 0u) --activeUsers;
        lastTickBusy = false;
        if (nowNs > lastActivityNs) lastActivityNs = nowNs;
    }

    template <typename OobClearFn>
    bool tryIdleRelease(uint64_t nowNs, bool panelOff, bool ringIdle, OobClearFn &&doOobClear) {
        if (!active || !oobHeld) return false;
        if (activeUsers != 0u || !ringIdle) {
            lastTickBusy = true;
            ++clearSkipsBusy;
            return false;
        }
        lastTickBusy = false;
        const uint64_t quietNs = (nowNs >= lastActivityNs) ? (nowNs - lastActivityNs) : 0ULL;
        const uint64_t threshold = panelOff ? panelOffHoldoffNs : idleHoldoffNs;
        if (quietNs < threshold) return false;
        if (!doOobClear()) {
            ++errs;
            return false; // fail-safe: retain oobHeld = true
        }
        oobHeld = false;
        lastTickBusy = false;
        ++clears;
        return true;
    }

    // Bounding hint (ms) for DCVS idle sleep while OOB_GPU_SET is still held.
    // Returns 0 when IFPC is inactive or OOB is already released so DCVS sleeps
    // its full quiet interval (200 ms). Never tightens active 36 ms polling
    // while the ring or MMIO users are actively busy.
    uint32_t sleepCapMs(uint64_t nowNs, bool panelOff) const {
        if (!active || !oobHeld) return 0u;
        const uint64_t threshold = panelOff ? panelOffHoldoffNs : idleHoldoffNs;
        if (activeUsers != 0u || lastTickBusy)
            return panelOff ? kMinIdleSleepCapMs : 36u;
        const uint64_t quietNs = (nowNs >= lastActivityNs) ? (nowNs - lastActivityNs) : 0ULL;
        if (quietNs >= threshold) return kMinIdleSleepCapMs;
        const uint64_t remNs = threshold - quietNs;
        const uint32_t remMs = uint32_t((remNs + 999999ULL) / 1000000ULL);
        const uint32_t target = remMs + 2u;
        return target < kMinIdleSleepCapMs ? kMinIdleSleepCapMs : target;
    }

    BurstLeaseStats snapshot() const {
        BurstLeaseStats out{};
        out.active = active ? 1u : 0u;
        out.oobHeld = oobHeld ? 1u : 0u;
        out.idleHoldoffMs = idleHoldoffMs();
        out.sets = sets;
        out.clears = clears;
        out.gxWasOff = gxWasOff;
        out.errs = errs;
        out.setWaitUsTotal = setWaitUsTotal;
        out.setWaitUsMax = setWaitUsMax;
        out.setPollsMax = setPollsMax;
        out.clearSkipsBusy = clearSkipsBusy;
        return out;
    }
};

} // namespace gaokun::ifpc
