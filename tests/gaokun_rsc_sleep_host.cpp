// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunRscSleep.h"
#include <cassert>
#include <cstdio>
using namespace GaokunRscSleep;
struct Fake {
    static constexpr unsigned expected[]={0,12,4,0xd1c,0xfbc,0x125c,0x14fc,
                                           0x179c,0x1a3c,0x1cdc,0x1f7c};
    unsigned count=0, fail=22, flip=22, bad=22;
    bool automatic=false;
    bool read(unsigned off,uint32_t &v) {
        const unsigned i=count++,j=i%11;
        assert(i<22 && off==expected[j] && allowed(off));
        if (fail==i) return false;
        v=j==0 ? 0x20400 : j==1 ? 0x800c8104 : j==2 ?
            (automatic ? 0x01000000 : 0) : 1u<<(j-3);
        if (flip==i) v^=j==2 ? 1u<<24 : 2u;
        if (bad==i) v=UINT32_MAX;
        return true;
    }
};
int main() {
    unsigned total=0;
    for (unsigned i=0;i<0x10000;++i) {
        bool wanted=false;
        for (auto off:Fake::expected) if (i==off) wanted=true;
        assert(allowed(i)==wanted);
        total+=allowed(i);
    }
    assert(total==11 && !allowed(UINT32_MAX));
    for (unsigned mode=0;mode<2;++mode) {
        Fake b; b.automatic=mode!=0;
        Sample out{};
        assert(snapshot(b,out) && b.count==22 && out.solver==mode);
        for (unsigned i=0;i<Slots;++i) assert(out.enable[i]==(1u<<i));
    }
    for (unsigned i=0;i<22;++i) for (unsigned variant=0;variant<3;++variant) {
        Fake b; Sample out{};
        out.solver=42;
        if (!variant) b.fail=i;
        if (variant==1) b.flip=i;
        if (variant==2) b.bad=i;
        assert(!snapshot(b,out) && out.solver==42);
        if (i<2) assert(b.count==i+1);
    }
    puts("PASS DRV2 whitelist, both solver modes, 66 fault and torn-read cases");
}
