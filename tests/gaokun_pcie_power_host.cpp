// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunPciePower.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace GaokunPciePower;

struct Fake {
    uint32_t regs[2048]={};
    unsigned reads=0, fail=0;
    bool bridge;
    Fake(bool root,bool wifi) : bridge(root) {
        regs[0]=root ? 0x010e17cb : (wifi ? 0x110317cb : 0x1001126f);
        regs[1]=6;
        regs[2]=root ? 0x06040000 : (wifi ? 0x02800001 : 0x01080203);
        regs[0x40/4]=0xc8035001;
        regs[0x44/4]=8;
        regs[0x70/4]=root ? 0x01420010 : (wifi ? 0x00020010 : 0x0002b010);
        regs[0x78/4]=0x100000;
        regs[0x18/4]=0x10100;
        regs[0x80/4]=0x3043004a;
        regs[0x72c/4]=0x10;
    }
    void route(unsigned off,uint32_t cfg) {
        unsigned i=off/4;
        regs[i]=4;
        regs[i+1]=0x80000000;
        regs[i+2]=cfg;
        regs[i+4]=cfg+4095;
        regs[i+5]=1u<<24;
    }
    uint32_t read(unsigned off) {
        assert(allowed(off,bridge));
        if (++reads==fail) return UINT32_MAX;
        return regs[off/4];
    }
};
int main() {
    unsigned rc=0,ep=0;
    for (unsigned off=0;off<0x4000;off++) {
        rc+=allowed(off,true);
        ep+=allowed(off,false);
    }
    assert(rc==66 && ep==7);
    for (unsigned w=0;w<2;w++) {
        const unsigned cfg=w ? 0x30100000 : 0x3c100000;
        Fake a(true,w),b(false,w);
        auto reject=[&](Fake r) {
            auto d=b;
            d.reads=0;
            assert(sample(r,d,w,cfg)&0x8000);
            assert(!d.reads);
        };
        reject(a);
        a.route(0x1e00,cfg);
        assert(sample(a,b,w,cfg)==0x6464);
        for (unsigned i=1;i<=a.reads;i++) {
            auto r=a,d=b;
            r.reads=0;
            r.fail=i;
            assert(sample(r,d,w,cfg)&0x8000);
        }
        for (unsigned i=1;i<=b.reads;i++) {
            auto d=b;
            d.reads=0;
            d.fail=i;
            assert(sample(a,d,w,cfg)&0x8000);
        }
        for (unsigned off:{0u,8u,0x18u,0x40u,0x70u,0x80u,0x72cu,0x1e00u,0x1e04u,0x1e08u,0x1e10u,0x1e14u}) {
            auto r=a;
            r.regs[off/4]=0;
            reject(r);
        }
        auto r=a;
        r.route(0x1000,cfg);
        reject(r);
        r=a;
        r.regs[0x44/4]=3;
        reject(r);
        r=a;
        r.regs[0x72c/4]|=1u<<29;
        reject(r);
        for (unsigned flags=0;flags<64;flags++) {
            Fake d(false,w);
            d.regs[1]=flags&4;
            d.regs[0x44/4]=(flags&3)|((flags&8)<<5)|((flags&32)>>2);
            d.regs[0x78/4]=(flags&16)<<17;
            assert(sample(a,d,w,cfg)==(((flags|Valid)<<8)|0x64));
        }
    }
    std::puts("PASS both PCI paths, all status flags, failed reads, inactive and overlapping routes");
}
