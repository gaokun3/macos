// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// SC8280XP apps_rsc DRV2. Follow the DT ordering and the v2 register
// layout in Linux drivers/soc/qcom/rpmh-rsc.c. Only command enable masks
// are sampled. They show slot occupancy, not the effective resource votes.
namespace GaokunRscSleep {
constexpr uint64_t Base=0x18220000;
constexpr unsigned Bytes=0x4000, Slots=8, Stride=672, FirstEnable=0xd00+0x1c;
constexpr uint32_t Id=0x20400, Config=0x800c8104;
static_assert(((Config>>12)&63)==Slots && (Config>>27)==16);
static_assert(FirstEnable+(Slots-1)*Stride+4<=Bytes);
constexpr bool allowed(unsigned off) {
    if (off==0 || off==4 || off==12) return true;
    return off>=FirstEnable && off<=FirstEnable+(Slots-1)*Stride &&
        (off-FirstEnable)%Stride==0;
}
struct Sample {
    uint32_t solver;
    uint32_t enable[Slots];
};
template<class Bus> bool pass(Bus &bus, Sample &s) {
    uint32_t value;
    if (!bus.read(0,value) || value!=Id || !bus.read(12,value) || value!=Config ||
        !bus.read(4,value) || value==UINT32_MAX) return false;
    s.solver=(value>>24)&1u;
    for (unsigned i=0;i<Slots;++i) {
        if (!bus.read(FirstEnable+i*Stride,value) || value>0xffffu) return false;
        s.enable[i]=value;
    }
    return true;
}
template<class Bus> bool snapshot(Bus &bus, Sample &out) {
    Sample a{},b{};
    if (!pass(bus,a) || !pass(bus,b) || a.solver!=b.solver) return false;
    for (unsigned i=0;i<Slots;++i)
        if (a.enable[i]!=b.enable[i]) return false;
    out=a;
    return true;
}
}
