// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

// Read side of the existing SC8280XP policy. Linux fc0dc32e1
// drivers/cpufreq/qcom-cpufreq-hw.c (EPSS), drivers/thermal/qcom/tsens.c.
// Block 0 is L3. Only 1 and 2 are CPU domains on this board.
namespace gkepss {
enum Failure : unsigned { Good, Block, Enable, Control, Row, Order, Count, Vote };
struct Table {
    unsigned base,level[40],count,original[4],lanes;
    unsigned failure,where;
    bool hasSingleBoost;
    unsigned singleBoostSlot,singleBoostKHz;
    bool fail(Failure what,unsigned index=0) {
        failure=what;
        where=index;
        return false;
    }
    template<class Bus>
    bool sample(const Bus &bus,unsigned index) {
        *this=Table{};
        if(index>2)return fail(Block);
        base=index*4096;
        if((bus.read(base)&1)==0 || bus.read(base)==UINT32_MAX)return fail(Enable);
        const unsigned control=index?bus.read(base+0xb0):0u;
        if(control==UINT32_MAX)return fail(Control);
        lanes=index && (control&1)?4u:1u;
        unsigned prev=0,maxMulti=0;
        for(unsigned i=0;i<40;++i) {
            const unsigned row=bus.read(base+0x100+i*4);
            if(row==UINT32_MAX)return fail(Row,i);
            const unsigned rate=(row>>30)?(row&255)*19200u:300000u;
            if(rate==prev)break;
            if(rate<prev || !rate)return fail(Order,i);
            prev=rate;
            count=i+1;
            // Never select single-core boost for a whole cluster.
            const bool singleCore=(index && ((row>>16)&7)==1);
            level[i]=singleCore?0:rate;
            if(singleCore) {
                hasSingleBoost=true;
                singleBoostSlot=i;
                singleBoostKHz=rate;
            } else if(rate>maxMulti) {
                maxMulti=rate;
            }
        }
        if(hasSingleBoost && singleBoostKHz<=maxMulti) {
            hasSingleBoost=false;
            singleBoostSlot=0;
            singleBoostKHz=0;
        }
        if(count<2 || count>=40)return fail(Count,count);
        for(unsigned i=0;i<lanes;++i) {
            original[i]=bus.read(base+(index?0x320+4*i:0x90));
            // A vote from a previous owner must be restorable exactly.
            if(original[i]>=count)return fail(Vote,i);
        }
        return true;
    }
    int slot(unsigned rate) const {
        for(unsigned i=0;i<count;++i)if(level[i] && level[i]==rate)return int(i);
        return -1;
    }
    // Lowest valid multi-core slot >= targetKHz (skips single-core boost slots where level[i]==0).
    // Falls back to the highest valid multi-core slot if all valid slots are below targetKHz.
    int slotCeil(unsigned targetKHz) const {
        int best=-1;
        for(unsigned i=0;i<count;++i) {
            if(!level[i])continue;
            best=int(i);
            if(level[i]>=targetKHz)return int(i);
        }
        return best;
    }
    int minValidSlot() const {
        for(unsigned i=0;i<count;++i)if(level[i])return int(i);
        return -1;
    }
    int maxValidSlot() const {
        for(int i=int(count)-1;i>=0;--i)if(level[i])return i;
        return -1;
    }
};

struct Discovery {
    unsigned tries,block,failure,where;
    template<class Bus,class Pause>
    bool probe(const Bus &bus,Table &little,Table &big,Table &l3,bool retry,Pause pause) {
        *this=Discovery{};
        const unsigned limit=retry?6:1;
        for(;;) {
            ++tries;
            // Reacquire the entire set before the first vote. Never combine
            // an earlier lane's saved state with a later firmware snapshot.
            big=Table{};
            l3=Table{};
            Table *bad=&little;
            if(little.sample(bus,1)) {
                bad=&big;
                if(big.sample(bus,2)) {
                    bad=&l3;
                    if(l3.sample(bus,0))return true;
                }
            }
            block=bad->base>>12;
            failure=bad->failure;
            where=bad->where;
            if(tries>=limit)return false;
            pause(10u);
        }
    }
};

// TSENS v2 VALID belongs to each individual status register. Unlike the
// Linux fallback, repeated stale readings never qualify as a temperature.
template<class Bus>
unsigned peak(const Bus &sensors,bool retry) {
    unsigned high=0;
    for(unsigned i=1;i<=9;++i) {
        unsigned v=0;
        for(unsigned n=0;n<(retry?3u:1u);++n) {
            v=sensors.read(0xa0+4*i);
            if(v==UINT32_MAX || (v&(1u<<21)))break;
        }
        if(v==UINT32_MAX || !(v&(1u<<21)) || (v&0xfff)>1250)return 0;
        if((v&0xfff)>high)high=v&0xfff;
    }
    return high;
}
}
