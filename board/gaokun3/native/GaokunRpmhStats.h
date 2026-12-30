// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// SC8280XP qcom,rpmh-stats. The caller supplies a bounded read-only bus
// and the architected counter. Never sample during a sleep transition.
namespace GaokunRpmh {
constexpr unsigned kBase = 0x48;
constexpr unsigned kStride = 32;
enum Mode : unsigned { Aosd, Cxsd, Ddr, Modes };
struct Record {
    uint32_t count;
    uint64_t entered, exited, ticks;
};
struct Snapshot {
    uint64_t begin, end;
    Record mode[Modes];
};

inline unsigned modeIndex(uint32_t tag) {
    if (tag == 0x64736f61) return Aosd; // "aosd"
    if (tag == 0x64737863) return Cxsd; // "cxsd"
    if (tag == 0x20726464 || tag == 0x00726464) return Ddr; // "ddr " or "ddr"
    return Modes;
}

template<class Bus>
bool sample(Bus &bus, Snapshot &out) {
    Snapshot s{};
    s.begin = bus.counter();
    uint32_t words[Modes * 8];
    for (unsigned pass = 0; pass < 2; ++pass) {
        for (unsigned i = 0; i < Modes * 8; ++i) {
            uint32_t value;
            if (!bus.read32(kBase + i * 4, value)) return false;
            if (pass && value != words[i]) return false;
            words[i] = value;
        }
    }
    s.end = bus.counter();
    if (s.end < s.begin) return false;
    unsigned seen = 0;
    for (unsigned i = 0; i < Modes; ++i) {
        const auto *p = &words[i * 8];
        const unsigned id = modeIndex(p[0]);
        if (id == Modes || (seen & (1u << id))) return false;
        seen |= 1u << id;
        auto pair = [p](unsigned j) { return p[j] | (uint64_t(p[j+1]) << 32); };
        Record r{p[1], pair(2), pair(4), pair(6)};
        if (r.entered > r.exited || r.ticks > r.exited) return false;
        s.mode[id] = r;
    }
    out = s;
    return true;
}

// Both samples must belong to the same boot. Bound duration by the outer
// counter window, without comparing firmware timestamps to virtual time.
inline bool delta(const Snapshot &a, const Snapshot &b, Record (&out)[Modes]) {
    if (a.end < a.begin || b.begin <= a.end || b.end < b.begin) return false;
    for (unsigned i = 0; i < Modes; ++i) {
        const auto &x = a.mode[i];
        const auto &y = b.mode[i];
        if (y.count < x.count || y.entered < x.entered || y.exited < x.exited ||
            y.ticks < x.ticks || y.ticks - x.ticks > b.end - a.begin) return false;
        if (x.count == y.count &&
            (x.ticks != y.ticks || x.entered != y.entered || x.exited != y.exited)) return false;
    }
    for (unsigned i = 0; i < Modes; ++i) {
        const auto &x = a.mode[i];
        const auto &y = b.mode[i];
        out[i] = {y.count - x.count, y.entered, y.exited, y.ticks - x.ticks};
    }
    return true;
}
} // namespace GaokunRpmh
