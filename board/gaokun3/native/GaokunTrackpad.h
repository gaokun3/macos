// SPDX-License-Identifier: BSD-2-Clause-Patent
// Huawei 12d1:10b8 report 7 (GaokunR3Support/NativeHidInput.cpp) to the
// USB MTCompactV7 protocol. Feature layout adapted from UniXNU-caihong
// d573282, package/PadPogoHid.inc. Copyright (c) 2026, UniXNU contributors.
#pragma once

#include <stdint.h>

namespace gkpad {
constexpr unsigned slots = 5;
constexpr unsigned maxX = 1480, maxY = 800;
constexpr unsigned width = 11250, height = 5510; // hundredths of a millimetre

// macOS matches the first (mouse) collection, then consumes the variable
// length MT tail of report 2. The digitizer and vendor collections share the
// same HID interface. 0x44 sets the input capacity to 12 + 5 * 9 bytes.
constexpr uint8_t descriptor[] = {
    0x05,1, 0x09,2, 0xa1,1, 0x85,2, 0x09,1, 0xa1,0,
    0x05,9, 0x09,1, 0x15,0, 0x25,1, 0x75,1, 0x95,1, 0x81,2,
    0x75,7, 0x81,1, 0x05,1, 0x09,0x30, 0x09,0x31, 0x15,0x81, 0x25,0x7f,
    0x75,8, 0x95,2, 0x81,6, 0x95,4, 0x81,1, 0xc0,
    0x06,0,0xff, 0x15,0, 0x26,0xff,0,
    0x85,1, 0x09,1, 0x95,4, 0xb1,2,
    0x85,2, 0x09,2, 0x95,1, 0xb1,2,
    0x85,0xd1, 0x09,0xd1, 0xb1,2,
    0x85,0xd3, 0x09,0xd3, 0x95,12, 0xb1,2,
    0x85,0xd0, 0x09,0xd0, 0x95,15, 0xb1,2,
    0x85,0xa1, 0x09,0xa1, 0x95,6, 0xb1,2,
    0x85,0xd9, 0x09,0xd9, 0x95,16, 0xb1,2,
    0x85,0x7f, 0x09,0x7f, 0x95,4, 0xb1,2,
    0x85,0xdb, 0x09,0xdb, 0x95,73, 0xb1,2,
    0x85,0xc8, 0x09,0xc8, 0x95,1, 0xb1,2, 0xc0,
    0x05,0x0d, 0x09,5, 0xa1,1, 0x06,0,0xff, 0x09,0x0c,
    0x85,0x3f, 0x95,16, 0x81,0x22, 0xc0,
    0x06,0,0xff, 0x09,0x0c, 0xa1,1, 0x09,0x0c,
    0x85,0x44, 0x95,56, 0x81,0, 0xc0
};

inline unsigned read16(const uint8_t *p) {
    return unsigned(p[0]) | unsigned(p[1]) << 8;
}

inline void write16(uint8_t *p, unsigned value) {
    p[0] = uint8_t(value);
    p[1] = uint8_t(value >> 8);
}

// All feature requests terminate here. GET_REPORT on the physical EP0 can
// silence both the keyboard and the trackpad on this particular cover.
struct Features {
    unsigned selected = 0;
    unsigned enabled = 1;
    static constexpr unsigned capacity = 74;

    static unsigned page(uint8_t id, uint8_t *out) {
        static constexpr uint8_t family[] = {0xd1, 0x81};
        static constexpr uint8_t grid[] = {0xd3, 1, 22, 30, 3, 149, 0, 20, 30, 98, 5, 0, 0};
        static constexpr uint8_t regions[] = {0xd0, 2, 1, 0, 20, 1, 0, 30, 0, 2, 20, 2, 1, 14, 2, 0};
        static constexpr uint8_t parameters[] = {0xa1, 0, 0, 5, 0, 252, 1};
        static constexpr uint8_t calibration[] = {0x7f, 0, 0, 0, 0};
        // The parser expands signed coordinates to (2*x, 2*y + 5000).
        uint8_t bounds[17] = {0xd9};
        write16(bounds + 1, width);
        write16(bounds + 5, height);
        write16(bounds + 9, uint16_t(-int(maxX)));
        write16(bounds + 11, 5000 - maxY);
        write16(bounds + 13, maxX);
        write16(bounds + 15, 5000 + maxY);
        struct Block { const uint8_t *bytes; unsigned length; };
        const Block blocks[] = {
            {family, sizeof family}, {grid, sizeof grid}, {regions, sizeof regions},
            {parameters, sizeof parameters}, {bounds, sizeof bounds}, {calibration, sizeof calibration}
        };
        static_assert(2 + sizeof(blocks)/sizeof(Block) * 2 + sizeof family + sizeof grid +
                      sizeof regions + sizeof parameters + sizeof bounds + sizeof calibration == capacity);
        unsigned n = 0;
        if (id == 0xdb) {
            out[n++] = id;
            out[n++] = 1;
        }
        for (const auto &block : blocks) {
            if (id == 0xdb) {
                write16(out + n, block.length);
                n += 2;
            } else if (id != block.bytes[0]) {
                continue;
            }
            for (unsigned i = 0; i < block.length; ++i) out[n++] = block.bytes[i];
        }
        return n;
    }

    unsigned read(uint8_t id, uint8_t *out) const {
        if (id == 0 || id == 2 || id == 0xc8) {
            out[0] = id;
            out[1] = id == 0xc8 ? 8 : uint8_t(__atomic_load_n(&enabled, __ATOMIC_ACQUIRE));
            return 2;
        }
        if (id != 1) return page(id, out);
        const uint8_t query = uint8_t(__atomic_load_n(&selected, __ATOMIC_ACQUIRE));
        const unsigned length = query == 2 || query == 0xc8 ? 2 : page(query, out);
        out[0] = 1;
        out[1] = query;
        out[2] = length ? 0 : 1;
        write16(out + 3, length ? length - 1 : 0);
        return 5;
    }

    bool write(uint8_t id, const uint8_t *data, unsigned length) {
        if (length != 2 || data[0] != id) return false;
        if (id == 1) {
            __atomic_store_n(&selected, data[1], __ATOMIC_RELEASE);
            return true;
        }
        if ((id != 0 && id != 2) || data[1] > 1) return false;
        __atomic_store_n(&enabled, data[1], __ATOMIC_RELEASE);
        return true;
    }
};

struct Contact {
    uint16_t x, y;
    uint8_t id;
    bool down;
};

struct Frame {
    Contact contacts[slots]{};
    bool click = false;

    unsigned count() const {
        unsigned n = 0;
        for (const auto &c : contacts) n += c.down;
        return n;
    }

    // A report is a full snapshot. Keep the MT slot while a hardware ID
    // moves between USB records. Ignore palms, invalid and repeated IDs.
    static Frame decode(const uint8_t *raw, const Frame &last) {
        Frame next{};
        next.click = (raw[28] & 1) != 0;
        unsigned seen = 0;
        Contact fresh[slots];
        unsigned newCount = 0;
        for (unsigned i = 0; i < slots; ++i) {
            const uint8_t *p = raw + i * 5;
            if ((p[0] & 3) != 3) continue;
            const uint8_t id = (p[0] >> 2) & 15;
            const unsigned x = read16(p + 1), y = read16(p + 3);
            if ((seen & (1u << id)) || x > maxX || y > maxY) continue;
            seen |= 1u << id;
            const Contact point{uint16_t(x), uint16_t(y), id, true};
            unsigned index = 0;
            while (index < slots && !(last.contacts[index].down && last.contacts[index].id == id)) ++index;
            if (index < slots) next.contacts[index] = point;
            else fresh[newCount++] = point;
        }
        unsigned added = 0;
        for (auto &point : next.contacts) {
            if (added == newCount) break;
            if (!point.down) point = fresh[added++];
        }
        return next;
    }
};

struct Input {
    uint8_t bytes[12 + 9 * slots]{};
    unsigned length = 12;

    Input(const Frame &last, const Frame &now, uint64_t ms) {
        bytes[0] = 2;
        bytes[1] = now.click;
        bytes[7] = (now.count() || now.click) ? 3 : 2;
        bytes[8] = 0x31;
        bytes[9] = uint8_t(ms << 3) | now.click;
        bytes[10] = uint8_t(ms >> 5);
        bytes[11] = uint8_t(ms >> 13);
        for (unsigned i = 0; i < slots; ++i) {
            const Contact &before = last.contacts[i], &after = now.contacts[i];
            if (!before.down && !after.down) continue;
            const Contact &point = after.down ? after : before;
            const unsigned phase = !after.down ? 7 : (before.down ? 4 : 3);
            const unsigned finger = (i + 1) % slots + 1;
            const unsigned x = (int(point.x) - int(maxX / 2)) & 0x1fff;
            const unsigned y = (int(maxY / 2) - int(point.y)) & 0x1fff;
            uint8_t *p = bytes + length;
            p[0] = uint8_t(x);
            p[1] = uint8_t((x >> 8) | (y << 5));
            p[2] = uint8_t(y >> 3);
            p[3] = uint8_t((y >> 11) | (finger << 2) | (phase << 5));
            if (after.down) {
                p[4] = p[5] = 20;
                p[6] = 10;
                p[7] = 5;
            }
            p[8] = uint8_t(0x80 | (i + 1));
            length += 9;
        }
    }
};

struct Stream {
    Frame delivered{};
    uint64_t lastMs = 0;
    bool resync = false;

    template<class Send>
    bool emit(const Frame &frame, uint64_t ms, Send send) {
        // The cover can pack two snapshots into the same USB completion.
        lastMs = ms > lastMs ? ms : lastMs + 1;
        const Input packet(delivered, frame, lastMs);
        resync = !send(packet);
        if (!resync) delivered = frame;
        return !resync;
    }

    template<class Send>
    void update(const uint8_t *raw, uint64_t ms, Send send) {
        if (resync && !emit(Frame{}, ms, send)) return;
        const Frame next = Frame::decode(raw, delivered);
        if (!next.count() && !delivered.count() && next.click == delivered.click) return;
        // An ID can leave and be replaced within one snapshot. Report its
        // lift at the original coordinates before starting the new path.
        Frame retained = delivered;
        bool replaced = false;
        for (unsigned i = 0; i < slots; ++i) {
            auto &old = retained.contacts[i];
            const auto &fresh = next.contacts[i];
            if (old.down && fresh.down && old.id != fresh.id) {
                old.down = false;
                replaced = true;
            }
        }
        if (replaced && !emit(retained, ms, send)) return;
        emit(next, ms, send);
    }
};
}
