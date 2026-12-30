// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure C++17 host-testable Huawei MateBook E Go (gaokun3) EC bus arbitration,
// 2.2 ms inter-transaction pacing, battery identity/unit helpers, and 20-channel
// NTC (0x02/0x61) round-robin sampler.
// Hardware & protocol verified from gaokun3-linux:
//   - drivers/platform/arm64/huawei-gaokun-ec.c
//   - drivers/power/supply/huawei-gaokun-battery.c
// Strictly integer-only (-mgeneral-regs-only safe for XNU kernel builds).
#pragma once

#include <stddef.h>
#include <stdint.h>

namespace gaokun_ec {

// Mandatory EC quiet window (huawei-gaokun-ec.c: usleep_range(2000, 2500)).
constexpr uint64_t kBusMinSpacingUs   = 2200ULL;
constexpr uint32_t kBusDefaultSleepMs = 3U;

// Huawei EC battery string registers (huawei-gaokun-battery.c).
constexpr uint8_t  kEcBatVendorReg = 0x01U; // 0x01..0x0F (15 B ASCII)
constexpr uint8_t  kEcBatModelReg  = 0x11U; // 0x11..0x1F (15 B ASCII)
constexpr size_t   kEcBatStrRawLen = 15U;
constexpr size_t   kEcBatStrBufLen = 16U;

// Huawei EC 2S battery per-cell voltage registers (0x02/0x80, LE16 mV).
// Live fw=0x303 confirmed 0x5A + 0x5C == pack voltage (0x92) across discharge & AC charge.
constexpr uint8_t  kEcBatCell0Reg         = 0x5AU; // 0x5A..0x5B (LE16 mV)
constexpr uint8_t  kEcBatCell1Reg         = 0x5CU; // 0x5C..0x5D (LE16 mV)
constexpr size_t   kEcBatCellsRawLen      = 4U;
constexpr uint16_t kEcBatCellMinMv        = 2500U;
constexpr uint16_t kEcBatCellMaxMv        = 4600U;
constexpr uint16_t kEcBatCellSumMaxDiffMv = 200U;

// Huawei EC 20-channel NTC thermal command (huawei-gaokun-ec.c: EC_TEMP_REG).
constexpr uint8_t  kEcTempCmd       = 0x61U;
constexpr size_t   kNtcChannelCount = 20U;
constexpr size_t   kNtcBatchSize    = 4U;
constexpr int16_t  kInvalidTempDeciC = -32768;
constexpr int16_t  kNtcMinDeciC      = 1;     // +0.1 C (unsigned EC register; rejects 0x0000 & 0xFFFF)
constexpr int16_t  kNtcMaxDeciC      = 1200;  // +120.0 C
// Per-source monotonic freshness TTLs (each matched to hardware poll cadence):
//   - TSENS (GaokunPerf.cpp):         10 s (1 s poll)
//   - EC Battery (this header):       30 s (5 s status poll; 6x cadence headroom)
//   - NVMe SMART (GaokunNvmeSmart.h): 35 s (10 s poll)
//   - EC 20-ch NTC (below):           45 s (4-ch/5 s = 25 s full sweep)
constexpr uint64_t kBatteryTelemetryMaxAgeMs = 30000ULL;

// Healthy 4-of-20 polling at 5 s/batch completes a full sweep in 25 s; 45 s gives
// headroom for occasional lid-edge/recovery skips while expiring stalled EC snapshots.
constexpr uint64_t kNtcMaxAgeMs      = 45000ULL;

// Exact 20 valid sensor indices from huawei-gaokun-ec.c temp_reg[].
constexpr uint8_t kNtcSensorIds[kNtcChannelCount] = {
    0x05U, 0x07U, 0x08U, 0x0EU, 0x0FU, 0x12U, 0x15U, 0x1EU,
    0x1FU, 0x20U, 0x21U, 0x22U, 0x23U, 0x24U, 0x25U, 0x26U,
    0x27U, 0x28U, 0x29U, 0x2AU,
};

// Serialized 2.2 ms inter-transaction pacer. Caller holds the single bus lock.
// Tracks the wire completion timestamp of the last I2C transfer (`lastXferEndUs`)
// so normal post-transfer sleep satisfies the 2.2 ms quiet period without double-sleeping,
// while early wakeups or premature re-entries are always topped up to >= 2.2 ms.
struct BusPacer {
    bool     hasLast       = false;
    uint64_t lastXferEndUs = 0ULL;
    uint32_t txCount       = 0U;
    uint32_t txErrors      = 0U;
    uint32_t paceWaits     = 0U;
    uint32_t paceTopups    = 0U;
    uint64_t maxDeficitUs  = 0ULL;

    constexpr uint64_t preWaitUs(uint64_t nowUs) const {
        if (!hasLast) return 0ULL;
        if (nowUs < lastXferEndUs) return kBusMinSpacingUs;
        const uint64_t elapsed = nowUs - lastXferEndUs;
        return elapsed < kBusMinSpacingUs ? (kBusMinSpacingUs - elapsed) : 0ULL;
    }

    constexpr uint64_t postTopupUs(uint64_t afterXferUs, uint64_t afterSleepUs) const {
        if (afterSleepUs < afterXferUs) return kBusMinSpacingUs;
        const uint64_t slept = afterSleepUs - afterXferUs;
        return slept < kBusMinSpacingUs ? (kBusMinSpacingUs - slept) : 0ULL;
    }

    template <class NowUsFn, class SleepMsFn, class DelayUsFn, class XferFn>
    int execute(NowUsFn &&nowUs, SleepMsFn &&sleepMs, DelayUsFn &&delayUs, XferFn &&xfer) {
        const uint64_t t0 = nowUs();
        const uint64_t pre = preWaitUs(t0);
        if (pre > 0ULL) {
            ++paceWaits;
            if (pre > maxDeficitUs) maxDeficitUs = pre;
            if (pre >= 1000ULL) {
                uint32_t ms = static_cast<uint32_t>((pre + 999ULL) / 1000ULL);
                if (ms > kBusDefaultSleepMs) ms = kBusDefaultSleepMs;
                sleepMs(ms);
                const uint64_t t1 = nowUs();
                const uint64_t rem = preWaitUs(t1);
                if (rem > 0ULL) {
                    delayUs(static_cast<uint32_t>(rem));
                    ++paceTopups;
                }
            } else {
                delayUs(static_cast<uint32_t>(pre));
            }
        }

        const int rc = xfer();
        const uint64_t afterXfer = nowUs();
        sleepMs(kBusDefaultSleepMs);
        const uint64_t afterSleep = nowUs();
        const uint64_t topup = postTopupUs(afterXfer, afterSleep);
        if (topup > 0ULL) {
            delayUs(static_cast<uint32_t>(topup));
            ++paceTopups;
        }
        lastXferEndUs = afterXfer;
        hasLast = true;

        ++txCount;
        if (rc != 0) ++txErrors;
        return rc;
    }
};

// Sanitize a raw EC ASCII string (0x00 or 0xFF terminated), trimming leading/trailing spaces.
// Rejects strings containing non-printable control/high bytes before termination.
inline size_t sanitizeEcAscii(const uint8_t *raw, size_t rawLen, char *out, size_t outCap) {
    if (!out || outCap == 0U) return 0U;
    out[0] = '\0';
    if (!raw || rawLen == 0U) return 0U;

    size_t end = 0U;
    while (end < rawLen && raw[end] != 0x00U && raw[end] != 0xFFU) {
        if (raw[end] < 0x20U || raw[end] > 0x7EU) return 0U;
        ++end;
    }

    size_t start = 0U;
    while (start < end && raw[start] == ' ') ++start;
    while (end > start && raw[end - 1U] == ' ') --end;

    const size_t len = end - start;
    if (len == 0U) return 0U;
    const size_t copyLen = len < (outCap - 1U) ? len : (outCap - 1U);
    for (size_t i = 0U; i < copyLen; ++i) {
        out[i] = static_cast<char>(raw[start + i]);
    }
    out[copyLen] = '\0';
    return copyLen;
}

// Format a measured 16-bit EC battery serial number as 4 uppercase hex digits.
// Returns false for unprogrammed/absent sentinel values (0x0000 or 0xFFFF).
inline bool formatSerialHex(uint16_t rawSerial, char out[5]) {
    if (!out) return false;
    if (rawSerial == 0U || rawSerial == 0xFFFFU) {
        out[0] = '\0';
        return false;
    }
    static constexpr char kHex[] = "0123456789ABCDEF";
    out[0] = kHex[(rawSerial >> 12) & 0xFU];
    out[1] = kHex[(rawSerial >> 8)  & 0xFU];
    out[2] = kHex[(rawSerial >> 4)  & 0xFU];
    out[3] = kHex[rawSerial         & 0xFU];
    out[4] = '\0';
    return true;
}

// Convert EC register 0x9C (0.1 K) into AppleSmartBattery Temperature (centi-Celsius, 0.01 C).
// Clamps sub-zero temperatures (< 273.1 K) to 0 so 32-bit unsigned OSNumber can never wrap
// to 0xFFFFxxxx (~4.29B), matching Apple Silicon / NativeBattery.cpp convention.
// Full signed sub-zero readings remain available via GaokunBatteryDeciC and AppleSMC TB0T..2T.
constexpr uint32_t tempCentiC(uint16_t tempDeciK) {
    return tempDeciK > 2731U ? static_cast<uint32_t>(tempDeciK - 2731U) * 10U : 0U;
}

// Compute battery health MaximumCapacityPercent from measured full/design capacity (mAh).
// Returns 0 if either measurement is absent/zero; otherwise clamped to [1, 100].
constexpr uint32_t maxCapacityPercent(uint16_t fullMah, uint16_t designMah) {
    if (fullMah == 0U || designMah == 0U) return 0U;
    const uint64_t pct = (static_cast<uint64_t>(fullMah) * 100ULL +
                          static_cast<uint64_t>(designMah) / 2ULL) /
                         static_cast<uint64_t>(designMah);
    if (pct == 0ULL) return 1U;
    return pct > 100ULL ? 100U : static_cast<uint32_t>(pct);
}

// Validate measured 2S per-cell voltages (mV) against physical LiHV cell bounds and pack voltage.
constexpr bool validCellVoltages2S(uint16_t cell0Mv, uint16_t cell1Mv, uint16_t packMv) {
    if (packMv == 0U) return false;
    if (cell0Mv < kEcBatCellMinMv || cell0Mv > kEcBatCellMaxMv) return false;
    if (cell1Mv < kEcBatCellMinMv || cell1Mv > kEcBatCellMaxMv) return false;
    const uint32_t sum = uint32_t(cell0Mv) + uint32_t(cell1Mv);
    const uint32_t diff = sum >= uint32_t(packMv) ? (sum - uint32_t(packMv))
                                                  : (uint32_t(packMv) - sum);
    return diff <= kEcBatCellSumMaxDiffMv;
}

// Return true iff a published EC battery telemetry snapshot is valid and within
// its monotonic freshness TTL (default 30 s). Matches NtcSnapshot::isChannelFresh
// and GaokunPerf.cpp: handles t=0 boot uptime and benign reader/writer clock skew
// without unsigned underflow, while expiring stalled producer snapshots cleanly.
constexpr bool isBatteryTelemetryFresh(bool valid, uint64_t updatedMs, uint64_t nowMs,
                                       uint64_t maxAgeMs = kBatteryTelemetryMaxAgeMs) {
    if (!valid) return false;
    return !(nowMs > updatedMs && (nowMs - updatedMs) > maxAgeMs);
}

// Upstream huawei-gaokun-ec.c decodes EC_TEMP_REG (0x61) as unsigned le16 (0.1 C).
// Reject 0x0000, 0xFFFF (unpopulated/disconnected NTC), and values > kNtcMaxDeciC
// so open channels can never alias to -0.1 C or 0.0 C.
constexpr int16_t decodeNtcLe16(uint8_t lo, uint8_t hi) {
    const uint16_t raw = static_cast<uint16_t>(uint16_t(lo) | (uint16_t(hi) << 8));
    if (raw == 0U || raw == 0xFFFFU || raw > static_cast<uint16_t>(kNtcMaxDeciC)) {
        return kInvalidTempDeciC;
    }
    return static_cast<int16_t>(raw);
}

constexpr bool validNtcDeciC(int16_t deciC) {
    return deciC >= kNtcMinDeciC && deciC <= kNtcMaxDeciC;
}

struct NtcSnapshot {
    uint32_t validMask = 0U;
    int16_t  deciC[kNtcChannelCount] = {
        kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC,
        kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC,
        kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC,
        kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC,
        kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC, kInvalidTempDeciC,
    };
    uint64_t sampleMs[kNtcChannelCount]{};
    int16_t  maxDeciC    = kInvalidTempDeciC;
    int16_t  medianDeciC = kInvalidTempDeciC;

    static constexpr bool isChannelFresh(uint64_t sampleTs, uint64_t nowMs,
                                         uint64_t maxAgeMs = kNtcMaxAgeMs) {
        return !(nowMs > sampleTs && (nowMs - sampleTs) > maxAgeMs);
    }

    void clear() {
        validMask = 0U;
        for (size_t i = 0U; i < kNtcChannelCount; ++i) {
            deciC[i] = kInvalidTempDeciC;
            sampleMs[i] = 0ULL;
        }
        maxDeciC = kInvalidTempDeciC;
        medianDeciC = kInvalidTempDeciC;
    }

    void recomputeSummary() {
        int16_t sorted[kNtcChannelCount]{};
        size_t count = 0U;
        for (size_t i = 0U; i < kNtcChannelCount; ++i) {
            if ((validMask & (1U << i)) == 0U) continue;
            const int16_t v = deciC[i];
            size_t pos = count;
            while (pos > 0U && sorted[pos - 1U] > v) {
                sorted[pos] = sorted[pos - 1U];
                --pos;
            }
            sorted[pos] = v;
            ++count;
        }
        if (count == 0U) {
            maxDeciC = kInvalidTempDeciC;
            medianDeciC = kInvalidTempDeciC;
            return;
        }
        maxDeciC = sorted[count - 1U];
        if (count & 1U) {
            medianDeciC = sorted[count / 2U];
        } else {
            medianDeciC = static_cast<int16_t>(
                (static_cast<int32_t>(sorted[count / 2U - 1U]) +
                 static_cast<int32_t>(sorted[count / 2U])) / 2);
        }
    }

    void pruneExpired(uint64_t nowMs, uint64_t maxAgeMs = kNtcMaxAgeMs) {
        for (size_t i = 0U; i < kNtcChannelCount; ++i) {
            if ((validMask & (1U << i)) == 0U) continue;
            if (!isChannelFresh(sampleMs[i], nowMs, maxAgeMs)) {
                validMask &= ~(1U << i);
                deciC[i] = kInvalidTempDeciC;
                sampleMs[i] = 0ULL;
            }
        }
        recomputeSummary();
    }

    // Export only fresh channels (age <= maxAgeMs) and recompute max/median over them.
    uint32_t readFresh(uint64_t nowMs, int16_t outDeciC[kNtcChannelCount],
                       int16_t *outMax, int16_t *outMedian,
                       uint64_t maxAgeMs = kNtcMaxAgeMs) const {
        NtcSnapshot fresh = *this;
        fresh.pruneExpired(nowMs, maxAgeMs);
        if (outDeciC) {
            for (size_t i = 0U; i < kNtcChannelCount; ++i) outDeciC[i] = fresh.deciC[i];
        }
        if (outMax) *outMax = fresh.maxDeciC;
        if (outMedian) *outMedian = fresh.medianDeciC;
        return fresh.validMask;
    }
};

struct NtcRoundRobin {
    uint32_t    cursor = 0U;
    NtcSnapshot snap{};

    void reset() {
        cursor = 0U;
        snap.clear();
    }

    template <class ReadChannelFn>
    bool pollBatch(ReadChannelFn &&readChannel, uint64_t nowMs = 0ULL,
                   size_t batchSize = kNtcBatchSize, uint64_t maxAgeMs = kNtcMaxAgeMs) {
        const size_t steps = batchSize > kNtcChannelCount ? kNtcChannelCount : batchSize;
        for (size_t s = 0U; s < steps; ++s) {
            const uint32_t idx = cursor;
            cursor = (cursor + 1U) % static_cast<uint32_t>(kNtcChannelCount);
            int16_t val = kInvalidTempDeciC;
            if (readChannel(kNtcSensorIds[idx], val) && validNtcDeciC(val)) {
                snap.deciC[idx] = val;
                snap.sampleMs[idx] = nowMs;
                snap.validMask |= (1U << idx);
            } else {
                snap.deciC[idx] = kInvalidTempDeciC;
                snap.sampleMs[idx] = 0ULL;
                snap.validMask &= ~(1U << idx);
            }
        }
        snap.pruneExpired(nowMs, maxAgeMs);
        return snap.validMask != 0U;
    }
};

} // namespace gaokun_ec
