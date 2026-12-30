// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/display/GaokunDpuProbe.h"
#include <cassert>
#include <cstring>

using namespace GaokunDpuProbe;

struct Bus {
    uint32_t second = 1, frame = 42;
    bool torn = false;
    mutable unsigned reads = 0;
    uint32_t read(uint32_t offset) const {
        if (offset == kIntf1Base + kIntfFrameCntOff) return frame + (torn ? reads++ : 0);
        if (offset == kIntf2Base + kIntfFrameCntOff) return 43;
        if (offset == kIntf2Base + kIntfStatusOff) return second;
        return 1;
    }
};

int main() {
    char text[160];
    auto sample = [&](Bus bus, uint64_t end, size_t cap = 160) {
        bool first = true;
        auto clock = [&]() -> uint64_t {
            if (!first) return end;
            first = false;
            return 100;
        };
        return scanSnapshot(bus,clock,19200000,text,cap);
    };
    const int n = sample({},110);
    assert(n == int(strlen(text)) + 1);
    assert(!strcmp(text,"v=1 freq=19200000 start=100 end=110 en=3 active=3 left=42 right=43"));
    assert(!sample({},110,n-1));
    assert(!sample({},99));
    assert(!sample({},19301));
    assert(!sample({0},110));
    assert(!sample({1,UINT32_MAX},110));
    assert(!sample({1,42,true},110));
}
