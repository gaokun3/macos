// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/display/GaokunDpuIdle.h"
#include <cassert>
using namespace GaokunDpuIdle;

struct Bus {
    unsigned state=3, en=1, bad=0, flip=0, flush=0;
    mutable unsigned calls=0;
    bool zeros=false;
    uint32_t read(uint32_t off) const {
        ++calls;
        if(zeros)return 0;
        if(calls==bad)return UINT32_MAX;
        unsigned x=0;
        switch(off) {
        case kIntf1Base+kIntfTimingEnOff:x=en&1;break;
        case kIntf2Base+kIntfTimingEnOff:x=en>>1;break;
        case kIntf1Base+kIntfStatusOff:x=state&1;break;
        case kIntf2Base+kIntfStatusOff:x=state>>1;break;
        case kIntf1Base+kIntfFrameCntOff:x=405;break;
        case kIntf2Base+kIntfFrameCntOff:x=406;break;
        case kCtlBase+kCtlFlushRegOff:x=flush;break;
        case kCtlBase+kCtlIntfActiveOff:x=6;break;
        case kCtlBase+kCtlDscActiveOff:x=3;break;
        case kCtlBase+kCtlFetchPipeOff:x=0x30000;break;
        default:assert(false);
        }
        return calls==flip ? x^1 : x;
    }
};

int main() {
    Sample s{};
    Bus bus;
    assert(capture(bus,s) && s.left==405 && s.right==406 && bus.calls==20);
    for(unsigned en=0;en<4;++en)for(unsigned active=0;active<4;++active) {
        Bus b;
        b.en=en;
        b.state=active;
        assert(capture(b,s) && s.en==en && s.active==active);
        Scan scan{};
        if(!active)assert(!readScan(b,scan));
    }
    for(unsigned i=1;i<=20;++i) {
        Bus fault;
        fault.bad=i;
        assert(!capture(fault,s) && s.intf==0);
        Bus changed;
        changed.flip=i;
        assert(!capture(changed,s) && s.intf==0);
    }
    bus.zeros=true;
    assert(!capture(bus,s));
    for(unsigned scenario=0;scenario<4;++scenario) {
        unsigned held=0, releases=0, called=0;
        auto panel=[&](bool take) {
            if(take && !scenario)return false;
            assert(held!=unsigned(take));
            held=take;
            if(!take)++releases;
            return true;
        };
        auto owner=[&](auto sample) {
            ++called;
            assert(held);
            if(scenario==1)return 2u;
            sample();
            return 60u;
        };
        Bus b;
        b.zeros=scenario==2;
        b.flush=3;
        auto r=inspect(panel,owner,b);
        assert(!held && releases==(scenario!=0) && called==releases);
        assert(r.valid==(scenario==3) && r.owner==(scenario==0?0u:scenario==1?2u:60u));
        if(scenario<2)assert(!b.calls);
        if(r.valid)assert(r.sample.flush==3);
    }
    puts("PASS blank gate, busy release, 16 mask combinations, zero bank, 40 fault/torn reads");
}
