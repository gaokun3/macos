// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

namespace GaokunWifiD3 {
// This is only for the WCN6855 endpoint after a confirmed MHI shutdown.
// A changed or unreachable device must not be handed back to Linux.
enum Result : unsigned {
    Idle, Route, Identity, Power, Interrupt, Pending, Config, Changed,
    Refused, DownUnknown, UpUnknown, LostConfig, Returned, Returned32, BadCommand, BadBar, BadMsi, BadTarget, BadPcie, Held
};

struct Image {
    uint32_t command, bar, high, msi, addr, upper, data, device, link;

    template<class Bus> Result read(Bus &b) {
        command=b.read(4)&0xffff;
        bar=b.read(0x10);
        high=b.read(0x14);
        msi=b.read(0x50);
        addr=b.read(0x54);
        const bool wide=(msi&0x800000)!=0;
        upper=wide ? b.read(0x58) : 0;
        data=b.read(wide ? 0x5c : 0x58);
        device=b.read(0x78)&0xffff;
        link=b.read(0x80)&0xffff;
        if ((command&6)!=6 || command==0xffff) return BadCommand;
        if (!bar || bar==UINT32_MAX || high==UINT32_MAX) return BadBar;
        if ((msi&0x100ff)!=5) return BadMsi;
        // Same MSI sink and base data programmed by the board at attach.
        if (addr!=0xa0000000 || upper || (data&0xffff)) return BadTarget;
        if (device==0xffff || link==0xffff) return BadPcie;
        return Idle;
    }
    bool same(const Image &v) const {
        return command==v.command && bar==v.bar && high==v.high &&
            msi==v.msi && addr==v.addr && upper==v.upper && data==v.data &&
            device==v.device && link==v.link;
    }
};

template<class Bus> bool selected(Bus &b) {
    return b.route() && b.read(0)==0x110317cb && (b.read(8)>>8)==0x028000 &&
        (b.read(0x40)&0xffff)==0x5001 && (b.read(0x70)&0xff00ff)==0x020010;
}

template<class Bus> Result check(Bus &b, Image &v) {
    if (!b.route()) return Route;
    if (!selected(b)) return Identity;
    // Require No_Soft_Reset, D0, PME off, no W1C status or other fields.
    if (b.read(0x44)!=8) return Power;
    if (b.read(0x50)&0x10000) return Interrupt;
    if (b.read(0x78)&0x200000) return Pending;
    return v.read(b);
}

struct Transaction {
    Image saved{};
    Result state=Idle;

    template<class Bus> Result stop(Bus &b) {
        if (state!=Idle && state!=Returned && state!=Returned32) return state;
        Image other{};
        Result r=check(b,saved);
        if (r!=Idle) return state=r;
        if (check(b,other)!=Idle || !saved.same(other)) return state=Changed;
        state=DownUnknown;
        b.power(3);
        b.settle();
        if (!selected(b)) return state;
        const auto pm=b.read(0x44);
        if (pm==11) return state=Held;
        if (pm!=8) return state;
        if (check(b,other)!=Idle) return state=UpUnknown;
        return state=saved.same(other) ? Refused : LostConfig;
    }

    template<class Bus> Result start(Bus &b) {
        if (state!=Held) return state;
        state=UpUnknown;
        if (!selected(b) || b.read(0x44)!=11) return state;
        b.power(0);
        b.settle();
        Image other{};
        if (check(b,other)!=Idle) return state;
        if (!saved.same(other)) return state=LostConfig;
        return state=(saved.msi&0x800000) ? Returned : Returned32;
    }
};
}
