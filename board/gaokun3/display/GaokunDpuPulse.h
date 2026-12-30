// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunDpuProbe.h"

// Explicit one-shot diagnostic on a blank 60 Hz panel, not a PM callback.
// Hold the nap, panel and presenter leases until timing has been restored.
namespace GaokunDpuPulse {
using namespace GaokunDpuProbe;
enum Status : unsigned {
    Idle, Busy, Ready, Nap, Panel, Map, Presenter, Fence, Surface, Mode,
    Initial, Stalled, Changed,
    Restored=20, StopUnconfirmed, RestartTimeout, LostSurface, Cancelled, UnexpectedScan, Resumed
};
constexpr uint32_t background=1u<<29; // CTL v1 DSPP, never replay
constexpr auto enable=kIntf1Base+kIntfTimingEnOff;
constexpr auto slave=kIntf2Base+kIntfTimingEnOff;

template<class Bus>
inline bool route(const Bus &b) {
    return b.read(kCtlBase+kCtlIntfActiveOff)==6 &&
           b.read(kCtlBase+kCtlDscActiveOff)==3 &&
           b.read(kCtlBase+kCtlFetchPipeOff)==0x30000 &&
           b.read(kIntf1Base+kIntfVsyncPerF0Off)==427U*5472 &&
           b.read(kIntf2Base+kIntfVsyncPerF0Off)==427U*5472;
}
template<class Bus>
inline bool state(const Bus &b,bool on,uint32_t flush) {
    const auto l=b.read(kIntf1Base+kIntfStatusOff);
    const auto r=b.read(kIntf2Base+kIntfStatusOff);
    return l!=UINT32_MAX && r!=UINT32_MAX && (l&1)==unsigned(on) &&
           (r&1)==unsigned(on) && b.read(enable)==unsigned(on) && !b.read(slave) &&
           b.read(kCtlBase+kCtlFlushRegOff)==flush && route(b);
}
template<class Bus>
inline bool frame(const Bus &b,uint32_t flush,uint32_t &value) {
    if (!state(b,true,flush)) return false;
    const auto l=b.read(kIntf1Base+kIntfFrameCntOff);
    if (l==UINT32_MAX || l!=b.read(kIntf2Base+kIntfFrameCntOff) ||
        l!=b.read(kIntf1Base+kIntfFrameCntOff) || !state(b,true,flush)) return false;
    value=l;
    return true;
}
template<class Bus>
inline bool moving(Bus &b,uint32_t flush,unsigned steps) {
    const auto start=b.us();
    uint32_t first=0;
    bool seen=false;
    for(unsigned i=0;i<72 && b.us()-start<65000;++i) {
        uint32_t f=0;
        if(frame(b,flush,f)) {
            if(!seen) { first=f; seen=true; }
            else if(f-first>=steps && f-first<=4) return true;
        } else seen=false;
        b.waitMs();
    }
    return false;
}
template<class Bus,class Guard,class Wait>
Status run(Bus &b,Guard guard,bool pulse,Wait park) {
    const auto flush=b.read(kCtlBase+kCtlFlushRegOff);
    if((flush & ~background) || !state(b,true,flush))return Initial;
    if(!moving(b,flush,1))return Stalled;
    if(!guard() || !state(b,true,flush))return Changed;
    if(!pulse)return Ready;

    // The master drives both links. EN may read zero before STATUS drops.
    // Wait at least one 60 Hz frame even if the first read looks stopped.
    b.master(false);
    const auto start=b.us();
    bool stopped=false, prior=false;
    for(unsigned i=0;i<48;++i) {
        b.waitMs();
        const bool now=state(b,false,flush);
        const auto elapsed=b.us()-start;
        if(prior && now && elapsed>=20000) { stopped=true; break; }
        if(elapsed>=42000)break;
        prior=now;
    }
    // The callback can wait only after two stable inactive observations.
    // Recheck before enabling, never sample frame counters on an idle link.
    Status outcome=StopUnconfirmed;
    if(stopped) {
        outcome=park();
        if(!state(b,false,flush))outcome=UnexpectedScan;
    }
    // No early return after disabling. Never OR pending flags into CTL_FLUSH.
    // On a rejected disable or unexpected routing, restore just master EN.
    if(b.read(enable)==0 && b.read(slave)==0 && route(b) &&
       b.read(kCtlBase+kCtlFlushRegOff)==flush)b.commitInterfaces();
    else stopped=false;
    b.master(true);
    // Start a new epoch. Never use a frame from before disable as evidence.
    if(!moving(b,flush,2))return RestartTimeout;
    if(!guard())return LostSurface;
    return stopped ? outcome : StopUnconfirmed;
}

template<class Bus,class Guard>
Status run(Bus &b,Guard guard,bool pulse) {
    return run(b,guard,pulse,[](){return Restored;});
}
}
