// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace GaokunPciePolicy {
// Root ports only. These offsets match the two SC8280XP DBI capability
// lists on this board. Reject an unexpected port before reading the rest.
struct Sample {
    uint32_t pm, aspm, sub, ltssm;
    uint32_t l1, l11, l12, l2;
};

constexpr bool allowed(unsigned reg, bool counters) {
    if (counters)
        return reg==0xc0c || reg==0xc84 || reg==0xc88 || reg==0xc04;
    return reg==0 || reg==0x40 || reg==0x44 || reg==0x70 || reg==0x80 ||
        reg==0x1ec || reg==0x1f4 || reg==0x1fc || reg==0x204 || reg==0x728;
}

template<class Bus> bool root(Bus &bus, bool wifi, Sample &s) {
    const unsigned cap=wifi ? 0x1ec : 0x1fc;
    if (bus.read(0)!=0x010e17cb || (bus.read(0x40)&0xff)!=1 ||
        (bus.read(0x70)&0xff00ff)!=0x420010 || (bus.read(cap)&0xffff)!=0x1e) return false;
    const uint32_t pm=bus.read(0x44), link=bus.read(0x80), sub=bus.read(cap+8);
    if (pm==UINT32_MAX || link==UINT32_MAX || sub==UINT32_MAX ||
        (pm&3) || !(link&0x03f00000) || (link&0x08000000)) return false;
    const unsigned state=bus.read(0x728)&63;
    if (state<0x11 || state>0x14) return false;
    s.pm=pm&3;
    s.aspm=link&3;
    s.sub=sub&15;
    s.ltssm=state;
    return true;
}
template<class Bus> bool transitions(Bus &bus, Sample &s) {
    s.l1=bus.read(0xc0c);
    s.l11=bus.read(0xc84);
    s.l12=bus.read(0xc88);
    s.l2=bus.read(0xc04);
    return s.l1!=UINT32_MAX && s.l11!=UINT32_MAX && s.l12!=UINT32_MAX && s.l2!=UINT32_MAX;
}
}
