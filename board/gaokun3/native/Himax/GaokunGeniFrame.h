// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun {
namespace geni_frame {
constexpr size_t wireBytes = 5132, checkedBytes = 4 + 4800 + 256;
// Base offset (in 16-bit words) of the 128-word master suffix status table
// inside the 5132-byte raw frame: 2 header words + 2400 capacitance pixels.
// Word indices match stock himax_thp_drv / EGoTouchRev MasterSuffixView.
constexpr size_t kStatusBaseWordIdx          = 2U + 2400U;
constexpr size_t kStatusIdleWordIdx          = kStatusBaseWordIdx + 0U;  // == 1: IC in IDLE
constexpr size_t kStatusFreqShiftDoneWordIdx = kStatusBaseWordIdx + 2U;  // != 0: freq switch done (sticky)
constexpr size_t kStatusFreqSlotWordIdx      = kStatusBaseWordIdx + 10U; // 0 -> 75, != 0 -> 113
constexpr size_t kStatusNoiseF0WordIdx       = kStatusBaseWordIdx + 14U; // > 1499 (0x5db): charger noise
constexpr size_t kStatusNoiseF1WordIdx       = kStatusBaseWordIdx + 16U; // > 1499 (0x5db): charger noise
constexpr size_t kStatusStylusNoiseWordIdx   = kStatusBaseWordIdx + 24U; // >= 3000: suppress slave stylus
static_assert(kStatusIdleWordIdx * 2U + 2U <= checkedBytes);
static_assert(kStatusStylusNoiseWordIdx * 2U + 2U <= checkedBytes);

constexpr uint16_t kChargerNoiseThreshold = 1499U; // 0x5db
constexpr uint16_t kStylusNoiseThreshold  = 3000U;
constexpr uint16_t kScanFreq75            = 75U;
constexpr uint16_t kScanFreq113           = 113U;
constexpr uint8_t  kClearStatusFreqShift  = 0x04U;

// gaokun3-linux fc0dc32e1 himax_cmd_clear / himax_send_command.
// HakiOS cd0835c himax_sense_on: ForceToScanRate(0x0e, 0) selects 120 Hz.
// gaokun3-linux himax-spi-core.c: HIMAX_CMD_ENTER_IDLE(0x0a, 0) enters ~0.33 Hz
// hardware IDLE scan (auto-wakes on finger or pen contact).
// Stock himax_thp_drv / EGoTouchRev mailbox opcodes:
//   0x06 ClearStatus(mask), 0x0b ForceExitIdle(0), 0x0c ForceToFreqPoint(0|1).
// Single SPI owner, after the VFP latch. Never calibrate or reset a live panel.
struct ScanMailbox {
    static constexpr uint8_t kCmdClearStatus    = 0x06U;
    static constexpr uint8_t kCmdEnterIdle      = 0x0aU;
    static constexpr uint8_t kCmdForceExitIdle  = 0x0bU;
    static constexpr uint8_t kCmdForceFreqPoint = 0x0cU;
    static constexpr uint8_t kCmdScan120        = 0x0eU;
    enum Result : unsigned { NotSent, Sent, Ineligible, Slots, Pointer, Packet, Trigger, Reply, Uncertain };
    unsigned slot = 0;
    bool initialized = false, failed = false;

    template<class Write>
    bool clear(Write write) {
        constexpr uint32_t base = 0x10007550U;
        const uint8_t zero[5 * 16] = {};
        if (!write(base, zero, sizeof(zero))) return false;
        if (!write(0x1000753cU, zero, 4)) return false;
        slot = 0;
        initialized = true;
        failed = false;
        return true;
    }

    template<class Write, class Read>
    Result send(uint8_t cmd, uint8_t param, Write write, Read read) {
        if (failed) return Uncertain; // a lost response could have consumed the slot
        failed = true;
        constexpr uint32_t base = 0x10007550U;
        if (!initialized) {
            const uint8_t zero[5 * 16] = {};
            if (!write(base, zero, sizeof(zero))) return Slots;
            if (!write(0x1000753cU, zero, 4)) return Pointer;
            initialized = true;
        }
        const uint32_t address = base + 16 * slot;
        uint8_t packet[16] = {0xa8, 0x8a, cmd, 0, param}, response[16] = {};
        uint32_t sum = 0;
        for (unsigned i = 0; i < 14; i += 2)
            sum += uint32_t(packet[i]) | (uint32_t(packet[i+1]) << 8);
        packet[14] = uint8_t(0U - sum);
        packet[15] = uint8_t((0U - sum) >> 8);
        packet[0] = packet[1] = 0;
        if (!write(address, packet, sizeof(packet))) return Packet;
        packet[0] = 0xa8;
        packet[1] = 0x8a;
        if (!write(address, packet, 4)) return Trigger;
        if (!read(address, response, sizeof(response))) return Reply;
        slot = (slot + 1) % 5;
        failed = false;
        return Sent; // transport only. Require checksummed scans separately.
    }

    template<class Write, class Read>
    Result scan120(Write write, Read read) {
        return send(kCmdScan120, 0U, write, read);
    }

    template<class Write, class Read>
    Result enterIdle(Write write, Read read) {
        return send(kCmdEnterIdle, 0U, write, read);
    }

    template<class Write, class Read>
    Result forceExitIdle(Write write, Read read) {
        return send(kCmdForceExitIdle, 0U, write, read);
    }

    template<class Write, class Read>
    Result forceFreqPoint(uint8_t freqSlot, Write write, Read read) {
        // HX83121A on gaokun3 supports exactly two mutual-cap frequency points (0=75, 1=113).
        if (freqSlot >= 2U) return Ineligible;
        return send(kCmdForceFreqPoint, freqSlot, write, read);
    }

    template<class Write, class Read>
    Result clearStatus(uint8_t statusMask, Write write, Read read) {
        if (statusMask == 0U) return Ineligible;
        return send(kCmdClearStatus, statusMask, write, read);
    }
};

// hakios.himax.c (cd0835c): repeat the event-stack command, retaining
// *all* RX bytes of each transaction, including the 12-byte final one.
template<class Read>
bool trunks(uint8_t *rx, size_t length, Read read) {
    if (!rx || length != wireBytes) return false;
    for (size_t off = 0; off < length; ) {
        size_t n = length - off;
        if (n > 1024) n = 1024;
        if (!read(rx + off, n)) return false;
        off += n;
    }
    return true;
}

// Search the trailing slack (offsets 1..72) for a complete 5,060-byte
// checksummed record starting with the 2-byte little-endian marker 0xa55a
// (0x5a, 0xa5). Do not require p[off-1] == 0x5a: in full-frame single-read
// mode the preceding byte belongs to the prior frame's scratch area.
// Alignment can be odd; hand the aligned marker, checksum, matrix and status
// to gk_hx_decode.
inline bool alignRecord(uint8_t *p, size_t length) {
    if (!p || length != wireBytes) return false;
    for (size_t off = length - checkedBytes; off > 0; --off) {
        if (p[off] != 0x5a || p[off+1] != 0xa5) continue;
        uint32_t sum = 0;
        for (size_t i = off+2; i < off+checkedBytes; i += 2)
            sum += uint32_t(p[i]) | (uint32_t(p[i+1]) << 8);
        if (!sum || (sum & 0xffffU)) continue;
        memmove(p, p + off, checkedBytes);
        memset(p + checkedBytes, 0, length - checkedBytes);
        return true;
    }
    return false;
}

enum MissingHeaderKind : uint32_t {
    kNoHdrZero    = 0U, // First 16 bytes all 0x00 (event stack empty / not ready)
    kNoHdrOnes    = 1U, // First 16 bytes all 0xff (MISO high / IC busy)
    kNoHdrShifted = 2U, // 0x5a 0xa5 marker found later in stream (mid-update shift)
    kNoHdrOther   = 3U, // Unrecognized non-0xa55a header (e.g. stale filler)
};

// Classify an unaligned rc == -1 frame without leaking coordinates or sensor data.
inline MissingHeaderKind classifyMissingHeader(const uint8_t *p, size_t length,
                                               uint32_t &shiftOffOut) {
    shiftOffOut = 0U;
    if (!p || length < 16U) return kNoHdrOther;
    bool allZero = true, allOnes = true;
    for (size_t i = 0; i < 16U; ++i) {
        if (p[i] != 0x00U) allZero = false;
        if (p[i] != 0xffU) allOnes = false;
    }
    if (allZero) return kNoHdrZero;
    if (allOnes) return kNoHdrOnes;
    for (size_t off = 1U; off + 1U < length; ++off) {
        if (p[off] == 0x5aU && p[off + 1U] == 0xa5U) {
            shiftOffOut = static_cast<uint32_t>(off);
            return kNoHdrShifted;
        }
    }
    return kNoHdrOther;
}
} // namespace geni_frame
} // namespace gaokun
