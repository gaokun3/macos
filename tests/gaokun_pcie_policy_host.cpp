// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunPciePolicy.h"
#include <cassert>
#include <cstdio>
using namespace GaokunPciePolicy;

struct Fake {
    bool wifi, counters;
    unsigned fault=0, reads=0;
    uint32_t control=2;
    uint32_t read(unsigned off) {
        assert(allowed(off,counters));
        if (++reads==fault) return UINT32_MAX;
        if (counters) return off;
        switch (off) {
        case 0: return 0x010e17cb;
        case 0x40: return 0xc8035001;
        case 0x44: return 8;
        case 0x70: return 0x01420010;
        case 0x80: return (wifi ? 0xb0120048u : 0xb0430048u) | control;
        case 0x728: return 0x11;
        default:
            if (off==(wifi ? 0x1ec : 0x1fc)) return 0x1fc1001e;
            assert(off==(wifi ? 0x1f4 : 0x204));
            return 0x404b460f;
        }
    }
};
int main() {
    unsigned nr=0,nc=0;
    for (unsigned r=0;r<4096;r++) {
        nr+=allowed(r,false);
        nc+=allowed(r,true);
    }
    assert(nr==10 && nc==4);
    for (unsigned w=0;w<2;w++) {
        Sample s{};
        for (unsigned c=0;c<4;c++) {
            Fake b{bool(w),false};
            b.control=c;
            assert(root(b,w,s) && b.reads==8 && s.sub==15 && s.aspm==c && s.ltssm==17);
        }
        for (unsigned f=1;f<=8;f++) {
            Fake b{bool(w),false,f};
            assert(!root(b,w,s));
        }
        for (unsigned f=0;f<=4;f++) {
            Fake b{bool(w),true,f};
            assert(transitions(b,s)==(f==0));
            if (!f) assert(s.l1==0xc0c && s.l11==0xc84 && s.l12==0xc88 && s.l2==0xc04);
        }
    }
    std::puts("PASS PCIe root layouts, all ASPM modes, sentinels and counter offsets");
}
