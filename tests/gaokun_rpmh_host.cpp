// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/native/GaokunRpmhStats.h"
#include <cassert>
#include <cstdio>

using namespace GaokunRpmh;

struct Bus {
    uint32_t words[24] = {0x20726464,0,0,0,0,0,0,0,0x64736f61,0,0,0,0,0,0,0,0x64737863};
    uint64_t now = 4800000000ULL;
    unsigned reads = 0, fail = UINT32_MAX, torn = UINT32_MAX;
    uint64_t counter() { return now++; }
    bool read32(unsigned offset, uint32_t &value) {
        assert(offset == 0x48 + (reads % 24) * 4 && offset < 0xa8);
        unsigned n = reads++;
        if (n == fail) return false;
        value = words[n % 24] ^ unsigned(n == torn);
        return true;
    }
    void pair(unsigned i, uint64_t n) {
        words[i] = uint32_t(n);
        words[i+1] = uint32_t(n >> 32);
    }
};

int main() {
    Bus bus;
    Snapshot a{}, b{};
    assert(sample(bus, a) && bus.reads == 48);
    // Reconstruct the Linux 7.4.0-rc6 DDR record from debugfs fields.
    // Tag order, absolute timestamps and sampling bounds are synthetic.
    bus.now = 7500000000ULL;
    bus.words[1] = 1;
    bus.pair(2, 5000000000ULL);
    bus.pair(4, 7307986432ULL);
    bus.pair(6, 2307986432ULL);
    assert(sample(bus, b) && bus.reads == 96);
    Record diff[Modes]{};
    assert(delta(a, b, diff));
    assert(diff[Ddr].count == 1 && diff[Ddr].ticks == 2307986432ULL);
    assert(diff[Ddr].ticks / 19200 == 120207);
    assert(!diff[Aosd].ticks && !diff[Cxsd].ticks);
    assert(!delta(b, a, diff));
    Snapshot bad = b;
    bad.begin = bad.end = a.end + 1;
    assert(!delta(a, bad, diff));
    bad = b;
    bad.mode[Ddr].count = 0;
    assert(!delta(a, bad, diff));
    bad = a;
    bad.begin = bad.end = b.end + 1;
    assert(!delta(b, bad, diff));
    assert(diff[Ddr].ticks == 2307986432ULL);

    for (unsigned n = 0; n < 48; ++n) {
        Bus broken;
        broken.fail = n;
        assert(!sample(broken, b));
        Bus changed;
        changed.torn = n;
        assert(!sample(changed, b));
        assert(b.mode[Ddr].ticks == 2307986432ULL);
    }
    Bus invalid;
    invalid.words[0] = 0;
    assert(!sample(invalid, b));
    invalid.words[0] = invalid.words[8];
    assert(!sample(invalid, b));
    invalid.words[0] = 0x00726464;
    invalid.pair(2, 100);
    assert(!sample(invalid, b));
    invalid.pair(4, 110);
    invalid.words[1] = 1;
    invalid.pair(6, 10);
    assert(sample(invalid, b));
    puts("PASS RPMh snapshot stability, tag checks, bounds and Linux DDR replay");
}
