// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>

namespace ego_pen {
constexpr unsigned FrameBytes = 336;

// Versioned, pointer-free payload shared by the kernel and userspace clients.
// Layout kept 100% compatible with E Go InkPDF (384 bytes).
struct Snapshot {
    uint32_t version, sequence;
    uint64_t time, frames, errors, pressureTime;
    uint32_t state, pressure;
    uint8_t frame[FrameBytes];
};
static_assert(sizeof(Snapshot) == 384);

enum State : uint32_t {
    ready = 1,
    waitingForTouch,
    badPins,
    badId,
    initFailed,
    disabled,
};

// Control flags for sysctl kern.gaokun_pen_ctrl.
constexpr uint32_t kCtrlHidEnable  = 1u << 0;
constexpr uint32_t kCtrlPalmReject = 1u << 1;
constexpr uint32_t kCtrlFlipX      = 1u << 2;
constexpr uint32_t kCtrlFlipY      = 1u << 3;
constexpr uint32_t kCtrlTiltEnable = 1u << 4;
constexpr uint32_t kCtrlEraser     = 1u << 5;
constexpr uint32_t kCtrlHintActive = 1u << 6;
constexpr uint32_t kCtrlBarrel     = 1u << 7;

struct PenCtrl {
    uint32_t version;    // 1
    uint32_t flags;      // kCtrl* bitmask
    int32_t  battery;    // -1 unknown, 0..100%
    uint32_t charging;   // 0 or 1
    uint32_t panelKind;  // 0=even, 1=BOE, 2=CSOT
    uint32_t reserved[3];
};
static_assert(sizeof(PenCtrl) == 32);

struct PenDiag {
    uint32_t version;
    uint32_t state;
    uint32_t icid;
    uint32_t rawOutSel;
    uint32_t pinMux[5];
    uint32_t hidReady;
    uint32_t inRange;
    uint32_t touching;
    uint32_t eraser;
    uint32_t lastPressure;
    int32_t  x;          // 0..25599 (1/10 landscape px)
    int32_t  y;          // 0..15999 (1/10 landscape px)
    int32_t  tiltX;      // -90..90 deg
    int32_t  tiltY;      // -90..90 deg
    uint64_t frames;
    uint64_t validPenFrames;
    uint64_t hdrBad;
    uint64_t reinits;
    uint64_t rx0Pkts;
    uint64_t pressurePkts;
    uint64_t hidReports;
    uint64_t palmBlocked;
    uint8_t  rawHdr[4];
    uint32_t ctrlFlags;
};

constexpr uint8_t kBusFillerByte = 0xecU;

// SC8280XP TLMM GPIO39 falling-edge raw-status latch (mirroring GPIO175 in
// Himax/GaokunSpi.cpp): RAW_STATUS_EN(bit4)=1, DECT(bits3:2)=2 (falling),
// POL(bit1)=1, INTR_ENABLE(bit0)=0 (zero GIC summary IRQ delivery) -> 0x1a.
constexpr uint32_t kTlmmIntrCfgMask     = 0x1fU;
constexpr uint32_t kTlmmFallingRawLatch = 0x1aU;

// Slave GPIO39 synchronization guard timeouts (ms).
// Active: HX83121A slave emits 2 frames per 8.33 ms master cycle (3.04 / 5.29 ms);
//         12 ms covers a full master cycle without delaying emitLeave() (30 ms).
// Hot:    8 ms pace + 20 ms guard keeps ~80-120 Hz edge-aligned readiness.
// Idle:   40 ms pace + 3500 ms guard absorbs 1.5-3 s hardware IDLE heartbeats
//         (EGoTouchRev HimaxChipFrame.cpp) while capping active-master idle reads
//         at <=25 Hz (never waking at 240 Hz during finger-only use).
constexpr unsigned kActiveGuardMs = 12U;
constexpr unsigned kGlitchGuardMs = 10U;
constexpr unsigned kHotGuardMs    = 20U;
constexpr unsigned kIdleGuardMs   = 3500U;

enum FrameStatus : uint8_t {
    kFrameValid       = 0,
    kFrameAllZero     = 1,
    kFrameBadHeader   = 2,
    kFrameBadChecksum = 3,
    kFrameBusFiller   = 4,
};

enum SlaveWaitResult : uint8_t {
    kWaitIrqHit = 0, // GPIO39 falling-edge latch (or post-pace level-low) ready
    kWaitGuard  = 1, // Guard timeout expired (execute one guard/recovery read)
    kWaitWake   = 2, // External wake (MCU pressure, hint, sysctl, lid, or stop)
};

inline unsigned le16(const uint8_t *p) {
    return unsigned(p[0]) | (unsigned(p[1]) << 8);
}

// Himax HX83121A cascade slave frame (336 bytes stripped of 3-byte SPI bus hdr):
//   bytes[0..1]   = 0x5a, 0xa5 (LE 0xa55a marker)
//   bytes[2..3]   = 16-bit two's-complement checksum word
//   bytes[4..335] = 166 little-endian s16 words (TX1 83w + TX2 83w)
// Matches stock himax_thp_drv!thp_compute_checksum16 (EGoTouchRev
// HimaxChipFrame.cpp / HimaxAfeAdapter.cpp): 16-bit word sum over bytes[2..335]
// (167 words) must be non-zero with low 16 bits == 0, and dead-bus 0xEC filler
// is explicitly classified for diagnostics and fast recovery.
inline FrameStatus classifyFrame(const uint8_t *bytes, size_t size) {
    if (!bytes || size != FrameBytes)
        return kFrameBadHeader;
    bool allFiller = true;
    for (unsigned offset = 2; offset < FrameBytes; ++offset) {
        if (bytes[offset] != kBusFillerByte) {
            allFiller = false;
            break;
        }
    }
    if (allFiller)
        return kFrameBusFiller;
    if (bytes[0] != 0x5aU || bytes[1] != 0xa5U) {
        for (unsigned offset = 0; offset < FrameBytes; ++offset) {
            if (bytes[offset] != 0U)
                return kFrameBadHeader;
        }
        return kFrameAllZero;
    }
    uint32_t sum = 0;
    for (unsigned offset = 2; offset < FrameBytes; offset += 2) {
        sum += le16(bytes + offset);
    }
    if (sum == 0U)
        return kFrameAllZero;
    if ((sum & 0xffffU) != 0U)
        return kFrameBadChecksum;
    return kFrameValid;
}

inline bool frameValid(const uint8_t *bytes, size_t size) {
    return classifyFrame(bytes, size) == kFrameValid;
}

template <class WakeFn, class SleepFn>
inline bool sleepWakeable(unsigned totalMs, unsigned sliceMs, WakeFn wake, SleepFn sleep) {
    if (wake()) return true;
    if (!sliceMs) sliceMs = 1U;
    while (totalMs > 0U) {
        const unsigned step = totalMs < sliceMs ? totalMs : sliceMs;
        sleep(step);
        if (wake()) return true;
        totalMs -= step;
    }
    return false;
}

// Synchronize the next SPI20 slave read to TLMM GPIO39 falling-edge raw-status latch.
//   - fast && consecutiveBad <= 1: waits strictly on edgePending() (never level-low)
//     because HX83121A may keep GPIO39 low briefly after a 0.45 ms read.
//   - fast && consecutiveBad >= 2: backs off pauseMs first so persistent errors
//     never spin SPI20 in a tight loop.
//   - !fast (hot / idle): sleeps pauseMs first (wakeable on external events) so
//     active-master 240 Hz slave edges never wake idle gaokun-pen above ~25 Hz,
//     then waits up to kHotGuardMs / kIdleGuardMs for edgePending() || levelLow()
//     so IC hardware IDLE drops SPI20 polling from 25 Hz to ~0.33-0.67 Hz.
template <class EdgeFn, class LevelLowFn, class WakeFn, class SleepFn>
inline SlaveWaitResult waitForSlaveFrame(bool fast, bool hot, unsigned pauseMs,
                                         unsigned consecutiveBad,
                                         EdgeFn edgePending,
                                         LevelLowFn levelLow,
                                         WakeFn wake,
                                         SleepFn sleep) {
    if (fast) {
        if (consecutiveBad >= 2U) {
            if (sleepWakeable(pauseMs, 1U, wake, sleep)) return kWaitWake;
        }
        const unsigned limit = (consecutiveBad == 1U) ? kGlitchGuardMs : kActiveGuardMs;
        if (edgePending()) return kWaitIrqHit;
        unsigned rem = limit;
        while (rem > 0U) {
            if (wake()) return kWaitWake;
            sleep(1U);
            if (edgePending()) return kWaitIrqHit;
            if (wake()) return kWaitWake;
            --rem;
        }
        return kWaitGuard;
    }

    const unsigned slice = hot ? 2U : 8U;
    if (sleepWakeable(pauseMs, slice, wake, sleep)) return kWaitWake;
    if (edgePending() || levelLow()) return kWaitIrqHit;

    unsigned rem = hot ? kHotGuardMs : kIdleGuardMs;
    while (rem > 0U) {
        const unsigned step = rem < slice ? rem : slice;
        sleep(step);
        if (edgePending() || levelLow()) return kWaitIrqHit;
        if (wake()) return kWaitWake;
        rem -= step;
    }
    return kWaitGuard;
}

inline bool decodePressure4(unsigned id, const uint8_t *bytes, size_t size,
                            uint16_t slots[4]) {
    if (!bytes || id != 0x55 || size < 11 || bytes[0] != 0x55)
        return false;
    for (unsigned k = 0; k < 4; ++k)
        slots[k] = uint16_t(le16(bytes + 3 + 2 * k));
    return true;
}

inline bool decodePressure(unsigned id, const uint8_t *bytes, size_t size,
                           unsigned &pressure) {
    uint16_t slots[4];
    if (!decodePressure4(id, bytes, size, slots)) return false;
    pressure = slots[3];
    return true;
}

inline bool anchor(const uint8_t *frame, unsigned &row, unsigned &column) {
    row = frame[4];
    column = frame[6];
    return row < 40 && column < 60 && int16_t(le16(frame + 4 + 2 * 42)) >= 200;
}

inline bool isRecent(uint64_t now, uint64_t event, uint64_t limit) {
    return event && now >= event && now - event <= limit;
}
} // namespace ego_pen
