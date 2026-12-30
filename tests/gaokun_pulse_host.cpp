// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/display/GaokunDpuPulse.h"
#include <cassert>
using namespace GaokunDpuPulse;

struct Model {
    unsigned en=1,active=3,flush=background,now=0,phase=0,events=0;
    unsigned elapsed=0,frames=10,drop=0,late=16;
    bool stall=false,split=false,routeLost=false,ignore=false;
    unsigned us() const {return now*1000;}
    void waitMs() {
        ++now;
        ++elapsed;
        if(phase==1 && !ignore && elapsed>=late)active=0;
        if(phase==2 && elapsed>=4)active=3;
        if(phase==2 && split)active=1;
        if(active==3 && now%16==0 && !stall)++frames;
    }
    void master(bool on) {
        assert(on ? phase==1 : !phase);
        if(on) {
            assert((elapsed>=20 && elapsed<=42) || elapsed==20020 || elapsed==120020);
            frames=0;
        }
        phase=on?2:1;
        events=events*10+(on?3:1);
        elapsed=0;
        if(!ignore)en=unsigned(on);
    }
    void commitInterfaces() {
        assert(phase==1 && !en && !routeLost);
        events=events*10+2;
    }
    unsigned read(unsigned off) const {
        if(drop==off+1)return UINT32_MAX;
        switch(off) {
        case enable:return en;
        case slave:return 0;
        case kIntf1Base+kIntfStatusOff:return active&1;
        case kIntf2Base+kIntfStatusOff:return active>>1;
        case kIntf1Base+kIntfFrameCntOff:
        case kIntf2Base+kIntfFrameCntOff:assert(active==3);return frames;
        case kCtlBase+kCtlIntfActiveOff:return routeLost && phase?0:6;
        case kCtlBase+kCtlDscActiveOff:return 3;
        case kCtlBase+kCtlFetchPipeOff:return 0x30000;
        case kCtlBase+kCtlFlushRegOff:return flush;
        case kIntf1Base+kIntfVsyncPerF0Off:
        case kIntf2Base+kIntfVsyncPerF0Off:return 427U*5472;
        default:assert(false);return 0;
        }
    }
};
int main() {
    auto ok=[](){return true;};
    for(unsigned i=0;i<32;++i) {
        Model b;
        b.flush=1u<<i;
        if(i==29)continue;
        assert(run(b,ok,true)==Initial && !b.events);
    }
    for(unsigned i=0;i<=42;++i) {
        Model b;
        b.late=i;
        assert(run(b,ok,true)==(i<42?Restored:StopUnconfirmed));
        assert(b.events==123 && b.en==1);
    }
    Model b;
    assert(run(b,ok,false)==Ready && !b.events);
    assert(run(b,[](){return false;},true)==Changed && !b.events);
    b.stall=true;
    assert(run(b,ok,true)==Stalled && !b.events);
    b={}; b.ignore=true;
    assert(run(b,ok,true)==StopUnconfirmed && b.events==13 && b.en);
    b={}; b.split=true;
    assert(run(b,ok,true)==RestartTimeout && b.events==123 && b.en);
    b={}; b.routeLost=true;
    assert(run(b,ok,true)==RestartTimeout && b.events==13 && b.en);
    b={}; b.flush=0;
    assert(run(b,[&](){return !b.phase;},true)==LostSurface && b.events==123 && b.en);
    b={}; b.drop=enable+1;
    assert(run(b,ok,true)==Initial && !b.events);
    b={};
    unsigned holdMs=20000;
    auto sleep=[&](){
        assert(!b.active && !b.en && b.elapsed==20);
        for(unsigned i=0;i<holdMs;++i)b.waitMs();
        return Resumed;
    };
    assert(run(b,ok,true,sleep)==Resumed && b.events==123 && b.en);
    b={}; holdMs=120000;
    assert(run(b,ok,true,sleep)==Resumed && b.events==123 && b.en);
    b={};
    assert(run(b,ok,true,[](){return Cancelled;})==Cancelled && b.en);
    b={};
    auto early=[&](){b.active=3;return Resumed;};
    assert(run(b,ok,true,early)==UnexpectedScan && b.en);
    b={}; b.ignore=true;
    assert(run(b,ok,true,sleep)==StopUnconfirmed && b.en);
    puts("PASS DPU pulse, no slave writes, bounded master restart, dual-frame recovery");
}
