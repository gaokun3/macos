// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace GaokunPciePower {
// Board-specific config layout checked against both PCIe paths under Linux.
// Status bytes from least significant to most significant: NVMe bridge,
// NVMe device, WLAN bridge, WLAN device. Bits 0..1 hold the PMCSR state.
enum : unsigned {
    Master = 4, Pme = 8, Pending = 16, NoSoftReset = 32, Valid = 64, Invalid = 128
};

constexpr bool allowed(unsigned off, bool bridge) {
    if (off==0 || off==4 || off==8 || off==0x40 || off==0x44 ||
        off==0x70 || off==0x78) return true;
    if (!bridge) return false;
    if (off==0x18 || off==0x80 || off==0x72c) return true;
    return off>=0x1000 && off<0x2000 && !(off&3) && (off&511)<=24;
}

// Verify a single CFG0 outbound window for bus 1, device 0, function 0.
// Never redirect an ATU or access an endpoint on an ambiguous route.
template<class Bus> bool routed(Bus &rc, uint32_t cfg) {
    const unsigned buses=rc.read(0x18);
    if ((buses&0xffff)!=0x100 || !(buses&0xff0000)) return false;
    bool found=false;
    for (unsigned off=0x1000;off<0x2000;off+=0x200) {
        const uint32_t enable=rc.read(off+4);
        if (enable==UINT32_MAX) return false;
        if (!(enable>>31)) continue;
        const uint32_t high=rc.read(off+12);
        if (high==UINT32_MAX) return false;
        if (high) continue;
        const uint32_t base=rc.read(off+8),limit=rc.read(off+16);
        if (base>limit || limit==UINT32_MAX) return false;
        if (base>cfg+4095 || limit<cfg) continue;
        if (found || base!=cfg || limit<cfg+4095 || (rc.read(off)&31)!=4 ||
            rc.read(off+20)!=(1u<<24) || rc.read(off+24)!=0) return false;
        found=true;
    }
    return found;
}

template<class Bus> unsigned status(Bus &b, bool bridge, bool wifi) {
    const uint32_t id=bridge ? 0x010e17cb : (wifi ? 0x110317cb : 0x1001126f);
    const uint32_t cls=bridge ? 0x060400 : (wifi ? 0x028000 : 0x010802);
    if (b.read(0)!=id || b.read(8)>>8!=cls || (b.read(0x40)&0xff)!=1 ||
        (b.read(0x70)&0xff00ff)!=(bridge ? 0x420010u : 0x020010u)) return Invalid;
    const uint32_t pm=b.read(0x44),cmd=b.read(4),dev=b.read(0x78);
    if (pm==UINT32_MAX || cmd==UINT32_MAX || dev==UINT32_MAX) return Invalid;
    return Valid | (pm&3) | (cmd&Master) | ((pm&0x100)>>5) |
           ((dev&0x00200000)>>17) | ((pm&8)<<2);
}

template<class Bus> bool ready(Bus &rc) {
    const uint32_t link=rc.read(0x80),debug=rc.read(0x72c);
    return (link&0x03f00000) && !(link&0x08000000) && (debug&0x20000010)==0x10;
}

template<class Bus> unsigned sample(Bus &rc, Bus &ep, bool wifi, uint32_t cfg) {
    const unsigned root=status(rc,true,wifi);
    if ((root&(Invalid|3)) || !ready(rc) || !routed(rc,cfg) || !ready(rc))
        return root | (Invalid<<8);
    const unsigned device=status(ep,false,wifi);
    return root | ((ready(rc) ? device : Invalid)<<8);
}
}
