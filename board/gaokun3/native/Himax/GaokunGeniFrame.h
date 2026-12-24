// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun {
namespace geni_frame {
constexpr size_t wireBytes = 5132, checkedBytes = 4 + 4800 + 256;

// gaokun3-linux fc0dc32e1 himax_cmd_clear / himax_send_command.
// HakiOS cd0835c himax_sense_on: ForceToScanRate(0x0e, 0) selects 120 Hz.
// Single SPI owner, after the VFP latch. Never calibrate or reset a live panel.
struct ScanMailbox {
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
    Result scan120(Write write, Read read) {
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
        uint8_t packet[16] = {0xa8, 0x8a, 0x0e, 0, 0}, response[16] = {};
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
