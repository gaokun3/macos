// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#include "GaokunWakeMsi.h"
using namespace GaokunWakeMsi;
struct Bank {
    uint32_t id=0x010e17cb, enable=UINT32_MAX, mask=0, pending=0;
    mutable unsigned reads=0;
    uint32_t read(unsigned off) const {
        assert(allowed(off));
        ++reads;
        switch(off) {
        case 0: return id;
        case Enable: return enable;
        case Mask: return mask;
        default: assert(off==Status); return pending;
        }
    }
};
int main() {
    for (unsigned off=0;off<0x2000;++off)
        assert(allowed(off)==(off==0 || off==0x828 || off==0x82c || off==0x830));
    Bank b;
    assert(!advance(b,0,false) && !advance(b,0,true) && !b.reads);
    for (unsigned pattern=0;pattern<8;++pattern) {
        b.pending=pattern&1;
        unsigned s=sample(b);
        b.reads=0;
        assert(advance(b,s,true)==s && !b.reads);
        b.pending=pattern&2;
        s=advance(b,s,false);
        assert(advance(b,s,false)==s && b.reads==4);
        b.pending=pattern&4;
        s=advance(b,s,true);
        assert(s==(0x404040u|(pattern&1)|((pattern&2)<<7)|((pattern&4)<<14)));
        assert(advance(b,s,true)==s && advance(b,s,false)==s && b.reads==8);
    }
    for(unsigned i=0;i<4;++i) {
        Bank bad;
        if(i==0) bad.id=UINT32_MAX;
        if(i==1) bad.enable=0;
        if(i==2) bad.mask=1;
        if(i==3) bad.pending=UINT32_MAX;
        assert(sample(bad)==Invalid);
        unsigned s=advance(bad,Valid,false);
        assert(s==0x8040);
        bad.reads=0;
        assert(advance(bad,s,true)==s && !bad.reads);
        assert(advance(bad,0x4040,true)==0x804040);
    }
    std::puts("PASS WCN6855 MSI samples, invalid bank and one-shot gating");
}
