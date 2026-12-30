// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding SC8280XP TLMM GPIO175 GIC summary interrupt (GIC_SPI 208 /
// INTID 240, LEVEL_HIGH) policy, TZ XPU reserved-GPIO guard, pre-attach foreign
// summary-pin audit, primary-IRQ storm breaker, and Dekker-ordered wait engine.
//
// Primary-source hardware constants (gaokun3-linux):
//   - sc8280xp.dtsi:5614-5621: tlmm@0f100000, size 0x300000, GIC_SPI 208 (INTID 240)
//   - sc8280xp-huawei-gaokun3.dts:1697: gpio-reserved-ranges =
//       <70 2>, <74 6>, <83 4>, <125 2>, <128 2> (TZ XPU protected — SError on EL1 read!)
//   - pinctrl-sc8280xp.c:41-48, 1864-1865: GPIO 0..227 are PINGROUPs (stride 0x1000;
//       228/229 are UFS_RESET at 0xf1000/0xf3000); INTR_CFG=+0x8, INTR_STATUS=+0xc,
//       ENABLE=bit0, POL=bit1, DECT=bits[3:2] (2=falling), RAW_STATUS_EN=bit4,
//       TARGET_PROC=bits[7:5] (3=KPSS/APPS).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun::touch_irq {

constexpr uint64_t kTlmmBase          = 0x0f100000ULL;
constexpr unsigned kTlmmPinCount      = 228U; // GPIO 0..227 PINGROUPs (228/229 are UFS_RESET)
constexpr uint32_t kTlmmScanSpan      = kTlmmPinCount * 0x1000U; // 0xe4000
constexpr unsigned kTouchGpio         = 175U;
constexpr uint64_t kTouchPinBase      = kTlmmBase + uint64_t(kTouchGpio) * 0x1000ULL; // 0x0f1af000
constexpr uint32_t kTouchPinSpan      = 0x1000U;
constexpr uint32_t kTlmmSummaryIntId  = 240U; // 32 + GIC_SPI 208 (LEVEL_HIGH)

// TLMM per-pin register word indices inside a 4 KiB pin page.
constexpr unsigned kWordCtl        = 0U; // +0x0
constexpr unsigned kWordInOut      = 1U; // +0x4 (bit0 = IN)
constexpr unsigned kWordIntrCfg    = 2U; // +0x8
constexpr unsigned kWordIntrStatus = 3U; // +0xc (bit0 = INTR_STATUS, write 0 to ack)

// TLMM INTR_CFG bitfields (pinctrl-sc8280xp.c:41-48 + pinctrl-msm.c:1100-1145).
constexpr uint32_t kIntrEnableBit     = 1U << 0; // 0x01
constexpr uint32_t kIntrPolarityBit   = 1U << 1; // 0x02
constexpr unsigned kIntrDetectShift   = 2U;
constexpr uint32_t kIntrDetectFalling = 2U << kIntrDetectShift; // 0x08
constexpr uint32_t kIntrRawStatusBit  = 1U << 4; // 0x10
constexpr unsigned kIntrTargetShift   = 5U;
constexpr uint32_t kIntrTargetMask    = 7U;
constexpr uint32_t kIntrTargetKpss    = 3U; // KPSS/APPS summary GIC_SPI 208
constexpr uint32_t kIntrCfgMask       = 0xffU; // bits [7:0]

// Masked falling-edge config routed to KPSS/APPS (RAW_STATUS_EN=1, INTR_ENABLE=0).
constexpr uint32_t kCfgFallingMasked =
    (kIntrTargetKpss << kIntrTargetShift) | kIntrRawStatusBit | kIntrDetectFalling | kIntrPolarityBit; // 0x7a
// Armed falling-edge config routed to KPSS/APPS summary IRQ (INTR_ENABLE=1).
constexpr uint32_t kCfgFallingArmed = kCfgFallingMasked | kIntrEnableBit; // 0x7b
// Legacy raw-status-only falling-edge latch (zero GIC delivery).
constexpr uint32_t kCfgRawLatchOnly =
    kIntrRawStatusBit | kIntrDetectFalling | kIntrPolarityBit; // 0x1a

static_assert(kTouchPinBase == 0x0f1af000ULL);
static_assert(kTlmmScanSpan == 0xe4000U);
static_assert(kCfgFallingMasked == 0x7aU);
static_assert(kCfgFallingArmed == 0x7bU);
static_assert(kCfgRawLatchOnly == 0x1aU);

// Consecutive INTR_STATUS==0 primary-IRQ fires before storm breaker trips and
// permanently masks INTID 240 + GPIO175 INTR_ENABLE, falling back to polled latch.
constexpr uint32_t kStormLimit = 64U;

enum IrqMode : uint32_t {
    kIrqModePolled        = 0U, // gk-touch-irq=0 or unavailable
    kIrqModeArmed         = 1U, // GPIO175 summary INTID 240 armed & active
    kIrqModeForeignBypass = 2U, // Pre-attach scan found foreign KPSS-targeted pin -> polled fallback
    kIrqModeStormFallback = 3U, // >=64 consecutive INTR_STATUS==0 fires -> masked & polled fallback
};

// SC8280XP TZ XPU protected GPIOs (sc8280xp-huawei-gaokun3.dts:1697).
// Reading these pages from EL1 triggers an asynchronous SError.
constexpr bool isTzReservedGpio(unsigned pin) {
    return (pin >= 70U && pin <= 71U) ||
           (pin >= 74U && pin <= 79U) ||
           (pin >= 83U && pin <= 86U) ||
           (pin >= 125U && pin <= 126U) ||
           (pin >= 128U && pin <= 129U);
}

struct ScanResult {
    bool clean;
    unsigned foreignPin;
    uint32_t foreignCfg;
    unsigned scannedPins;
};

// Guard 1: Pre-attach read-only scan of all non-reserved TLMM GPIO pages (0..227,
// excluding GPIO175 and TZ XPU reserved GPIOs). Fails closed (zero mutation of
// foreign pins) if any foreign pin has INTR_ENABLE=1 routed to KPSS/APPS (target=3)
// or returns 0xFFFFFFFF (unreadable MMIO).
template <typename ReadIntrCfgFn>
inline ScanResult scanForeignKpssSummaryPins(ReadIntrCfgFn readIntrCfg) {
    ScanResult res{true, UINT32_MAX, 0U, 0U};
    for (unsigned pin = 0U; pin < kTlmmPinCount; ++pin) {
        if (pin == kTouchGpio || isTzReservedGpio(pin)) continue;
        const uint32_t cfg = readIntrCfg(pin);
        ++res.scannedPins;
        if (cfg == UINT32_MAX) {
            res.clean = false;
            res.foreignPin = pin;
            res.foreignCfg = cfg;
            return res;
        }
        const bool enabled = (cfg & kIntrEnableBit) != 0U;
        const unsigned target = (cfg >> kIntrTargetShift) & kIntrTargetMask;
        if (enabled && target == kIntrTargetKpss) {
            res.clean = false;
            res.foreignPin = pin;
            res.foreignCfg = cfg;
            return res;
        }
    }
    return res;
}

// Lock-free shared state between primary IRQ context (`handlePrimaryIrq`) and
// the single `gaokun-touch` worker thread. Must live in permanent static storage
// alongside the permanent 4 KiB GPIO175 MMIO mapping (`0x0f1af000`).
struct IrqState {
    uint32_t seq;           // Monotonic falling-edge counter (also waitq event address)
    uint32_t fired;         // Lifetime valid GPIO175 falling-edge IRQ deliveries
    uint32_t spurious;      // Consecutive INTR_STATUS==0 fires (reset on valid hit)
    uint32_t spuriousTotal; // Lifetime INTR_STATUS==0 fires while armed
    uint32_t storm;         // Latched 1 once storm breaker trips (never cleared)
    uint32_t armed;         // 1 while GPIO175 INTR_ENABLE=1 and worker owns SPI
    uint32_t attached;      // 1 once armcpu_spi_share(240) succeeded (permanent)

    uint32_t loadSeq() const { return __atomic_load_n(&seq, __ATOMIC_ACQUIRE); }
    uint32_t loadFired() const { return __atomic_load_n(&fired, __ATOMIC_RELAXED); }
    uint32_t loadSpuriousTotal() const { return __atomic_load_n(&spuriousTotal, __ATOMIC_RELAXED); }
    bool isStorm() const { return __atomic_load_n(&storm, __ATOMIC_ACQUIRE) != 0U; }
    bool isArmed() const {
        return __atomic_load_n(&armed, __ATOMIC_ACQUIRE) != 0U && !isStorm();
    }
};

enum class IrqOutcome : uint8_t {
    kDisarmedIgnored = 0,
    kDisarmedDrained = 1,
    kValidEdge       = 2,
    kSpurious        = 3,
    kStormTripped    = 4,
};

// Guard 2: Primary-IRQ handler (lockless, zero allocation, zero sleeping calls).
// Sole clearer of GPIO175 INTR_STATUS while armed so the worker thread can never
// race an incoming falling edge and cause false spurious counts.
template <typename ReadStatusFn, typename ClearStatusFn, typename MaskGpioFn,
          typename MaskGicFn, typename WakeFn>
inline IrqOutcome handlePrimaryIrq(IrqState &st,
                                   ReadStatusFn readStatus,
                                   ClearStatusFn clearStatus,
                                   MaskGpioFn maskGpio,
                                   MaskGicFn maskGic,
                                   WakeFn wake) {
    const uint32_t status = readStatus();
    if (__atomic_load_n(&st.armed, __ATOMIC_ACQUIRE) == 0U) {
        if (status != UINT32_MAX && (status & 1U) != 0U) {
            clearStatus();
            return IrqOutcome::kDisarmedDrained;
        }
        return IrqOutcome::kDisarmedIgnored;
    }

    if (status != UINT32_MAX && (status & 1U) != 0U) {
        clearStatus();
        __atomic_store_n(&st.spurious, 0U, __ATOMIC_RELAXED);
        __atomic_fetch_add(&st.fired, 1U, __ATOMIC_RELAXED);
        __atomic_fetch_add(&st.seq, 1U, __ATOMIC_SEQ_CST);
        wake();
        return IrqOutcome::kValidEdge;
    }

    __atomic_fetch_add(&st.spuriousTotal, 1U, __ATOMIC_RELAXED);
    const uint32_t streak = __atomic_add_fetch(&st.spurious, 1U, __ATOMIC_RELAXED);
    if (streak >= kStormLimit) {
        maskGpio();
        clearStatus();
        maskGic();
        __atomic_store_n(&st.armed, 0U, __ATOMIC_RELEASE);
        __atomic_store_n(&st.storm, 1U, __ATOMIC_RELEASE);
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        wake();
        return IrqOutcome::kStormTripped;
    }
    return IrqOutcome::kSpurious;
}

enum class WaitResult : uint8_t {
    kEdge     = 0, // New GPIO175 falling edge (seq != seen) or line currently LOW
    kTimeout  = 1, // Guard timeout expired
    kExternal = 2, // Shutdown (!ready), rate switch pending, or storm fallback tripped
};

// Guard 4: Dekker-ordered sleep waiting on `st.seq` up to `limitMs`.
//   - `assertWaitMs(remMs)` registers thread on waitq (returns true if waiting).
//   - Rechecks ALL predicates AFTER `assertWaitMs` returns true; if any predicate
//     is satisfied, calls `clearWait()` and returns without blocking.
//   - Otherwise calls `block()`, then loops on remaining deadline if woken early
//     with no predicate true (so stray wakeups never shorten a 7500 ms IDLE sleep).
template <typename LevelLowFn, typename ExternalWakeFn, typename NowNsFn,
          typename AssertWaitMsFn, typename ClearWaitFn, typename BlockFn>
inline WaitResult waitForEdgeDekker(const IrqState &st,
                                    uint32_t seenSeq,
                                    unsigned limitMs,
                                    LevelLowFn levelLow,
                                    ExternalWakeFn externalWake,
                                    NowNsFn nowNs,
                                    AssertWaitMsFn assertWaitMs,
                                    ClearWaitFn clearWait,
                                    BlockFn block) {
    auto checkFast = [&]() -> int {
        if (st.loadSeq() != seenSeq || levelLow()) return 1; // edge
        if (!st.isArmed() || externalWake()) return 2;       // external / storm
        return 0;
    };

    if (const int hit = checkFast()) {
        return hit == 1 ? WaitResult::kEdge : WaitResult::kExternal;
    }
    if (limitMs == 0U) return WaitResult::kTimeout;

    const uint64_t start = nowNs();
    const uint64_t deadline = start + uint64_t(limitMs) * 1000000ULL;

    for (;;) {
        const uint64_t now = nowNs();
        if (now >= deadline) {
            const int hit = checkFast();
            if (hit == 1) return WaitResult::kEdge;
            if (hit == 2) return WaitResult::kExternal;
            return WaitResult::kTimeout;
        }
        const uint64_t remNs = deadline - now;
        unsigned remMs = static_cast<unsigned>((remNs + 999999ULL) / 1000000ULL);
        if (remMs == 0U) remMs = 1U;

        if (assertWaitMs(remMs)) {
            __atomic_thread_fence(__ATOMIC_SEQ_CST);
            if (const int hit = checkFast()) {
                clearWait();
                return hit == 1 ? WaitResult::kEdge : WaitResult::kExternal;
            }
            block();
        }
        if (const int hit = checkFast()) {
            return hit == 1 ? WaitResult::kEdge : WaitResult::kExternal;
        }
    }
}

} // namespace gaokun::touch_irq
