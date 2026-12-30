// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunRscEdge.h"
#include <cassert>
#include <cstdio>
using namespace GaokunRscSleep;
struct Fake {
    unsigned offset=0, value=Id, fail=99, flip=99, count=0;
    bool read(unsigned off,uint32_t &v) {
        assert(edgeAllowed(off) && off<Bytes && !(off&3) && count<32);
        v=off==0?Id:off==12?Config:(off==0xd18 || off==0xfb8)?1u:0u;
        if(off==offset) v=value;
        if(count==flip) v=UINT32_MAX;
        return count++!=fail;
    }
};
int main() {
    Fake bus;
    assert(edgeSample(bus)==Valid && bus.count==32);
    unsigned total=0;
    for(unsigned off=0;off<0x10000;++off) {
        bool wanted=allowed(off) || off==0xd04 || off==0xd14 || off==0xd18 ||
                    off==0xfb4 || off==0xfb8;
        assert(edgeAllowed(off)==wanted);
        total+=wanted;
    }
    assert(total==16 && !edgeAllowed(UINT32_MAX));
    for (unsigned i=0;i<32;++i) {
        Fake fail; fail.fail=i; assert(edgeSample(fail)==Invalid);
        Fake bad; bad.flip=i; assert(edgeSample(bad)==Invalid);
    }
    for(unsigned i=0;i<14;++i) {
        Fake flags;
        flags.offset=i<8 ? FirstEnable+i*Stride : i==8 ? 4 : i==9 ? 0xd04 :
                     (i<12 ? 0xd18 : 0xd14)+(i%2)*Stride;
        flags.value=i==8 ? 1u<<24 : (i==10 || i==11) ? 0 : 1;
        assert(edgeSample(flags)==(Valid|(1u<<i)));
    }
    struct Change : Fake {
        bool read(unsigned off,uint32_t &v) {
            if(!Fake::read(off,v))return false;
            if(count>16 && off==0xd04) v=1;
            return true;
        }
    } change;
    assert(edgeSample(change)==Invalid);
    std::puts("PASS DRV2 edge mask, all reads and faults, changed second pass");
}
