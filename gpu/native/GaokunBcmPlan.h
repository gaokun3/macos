// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace gaokun::bcm {
// Only the six boot bandwidth votes acknowledged by GaokunRsc. Reorder
// whole VCDs for sleep/wake, keeping SN0 before SN4 in the shared VCD.
// This is an in-memory comparison only. It cannot release a resource.
struct Word {
    uint32_t address, value;
};
struct Command {
    uint32_t message, address, value;
};
struct Plan {
    Command sleep[6], wake[6];
};

inline bool mirror(const Word (&sent)[6], Plan &out) {
    constexpr uint32_t address[]={0x50000,0x50004,0x500ac,0x50010,0x5001c,0x50054};
    constexpr uint32_t expected[]={0x6fffffff,0x6fffffff,0x60000008,0x2fffffff,0x6fffffff,0x6fffffff};
    constexpr unsigned order[]={0,1,3,4,5,2};
    for (unsigned i=0;i<6;++i)
        if (sent[i].address!=address[i] || sent[i].value!=expected[i]) return false;
    for (unsigned i=0;i<6;++i) {
        const Word &w=sent[order[i]];
        const bool commit=w.value & (1u<<30);
        out.sleep[i]={0x10008u,w.address,w.value};
        out.wake[i]={commit ? 0x10108u : 0x10008u,w.address,w.value};
    }
    return true;
}

// Compare both images against the original by address. Reject duplicates,
// missing commands and commits with a missing or unexpected wake response.
inline bool matches(const Word (&sent)[6], const Plan &p) {
    unsigned seen=0;
    for (unsigned i=0;i<6;++i) {
        const auto &s=p.sleep[i], &w=p.wake[i];
        if (s.message!=0x10008 || s.address!=w.address || s.value!=w.value ||
            w.message!=(i==2 ? 0x10008u : 0x10108u)) return false;
        constexpr unsigned source[]={0,1,3,4,5,2};
        unsigned j=0;
        while (j<6 && sent[j].address!=s.address) ++j;
        if (j!=source[i] || sent[j].value!=s.value) return false;
        seen|=1u<<j;
    }
    return seen==0x3f;
}
}
