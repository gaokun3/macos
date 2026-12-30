// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunRscSleep.h"

namespace GaokunRscSleep {
// Bits 0..7 denote nonempty TCS slots, 8 solver, 9 active IRQ,
// 10..11 busy, 12..13 control nonzero, 14 valid, 15 invalid sample.
constexpr unsigned Valid=0x4000, Invalid=0x8000;
constexpr bool edgeAllowed(unsigned off) {
    return allowed(off) || off==0xd04 || off==0xd14 || off==0xd18 ||
           off==0xd14+Stride || off==0xd18+Stride;
}

template<class Bus> unsigned edgeOnce(Bus &bus) {
    Sample s{};
    uint32_t irq;
    if (!pass(bus,s) || !bus.read(0xd04,irq) || irq==UINT32_MAX) return Invalid;
    unsigned bits=Valid | (s.solver<<8) | ((irq&3u)?512u:0u);
    for (unsigned i=0;i<Slots;++i)
        if (s.enable[i]) bits |= 1u<<i;
    for (unsigned i=0;i<2;++i) {
        uint32_t status,control;
        if (!bus.read(0xd18+Stride*i,status) || !bus.read(0xd14+Stride*i,control) ||
            status==UINT32_MAX || control==UINT32_MAX) return Invalid;
        if (!status) bits |= 1u<<(10+i);
        if (control) bits |= 1u<<(12+i);
    }
    return bits;
}
template<class Bus> unsigned edgeSample(Bus &bus) {
    unsigned a=edgeOnce(bus);
    return a!=Invalid && a==edgeOnce(bus) ? a : Invalid;
}
}
