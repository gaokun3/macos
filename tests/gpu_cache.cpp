// SPDX-License-Identifier: MIT
// Wire layout and parser checks only. No GPU or journal emulation.
#include "GaokunCache.h"
#include "NativeAdrenoABI.h"
#include <cassert>

using namespace gkcache;
static_assert(NativeAdrenoParamsSubmitManifest==capability);
static_assert(NativeAdrenoMethodSubmitManifest==method);
static_assert(NativeAdrenoAbiMaxManifestLegacyAccesses==limit);
static_assert(sizeof(Access)==sizeof(NativeAdrenoAbiSubmitAccessLegacy));
static_assert(offsetof(Access,offsetPages)==offsetof(NativeAdrenoAbiSubmitAccessLegacy,offset_pages));
static_assert(offsetof(Access,pagesAndFlags)==offsetof(NativeAdrenoAbiSubmitAccessLegacy,pages_and_flags));
static_assert(sizeof(NativeAdrenoAbiSubmit)+sizeof(Tail)==sizeof(NativeAdrenoAbiSubmitManifest));
static_assert(sizeof(NativeAdrenoAbiSubmit)+offsetof(Tail,entries)==offsetof(NativeAdrenoAbiSubmitManifest,accesses));
static_assert(NativeAdrenoManifestFlagHasManifest+NativeAdrenoManifestFlagComplete==3);
static_assert(NativeAdrenoAccessFlagRead==(1u<<30) && NativeAdrenoAccessFlagWrite==(1u<<31));

int main() {
    Tail t{3,1,1,{{1,3,NativeAdrenoAccessFlagRead|1u}}};
    Plan p{};
    auto parse=[&]() {
        return p.resolve(t,[](uint64_t handle,uint64_t &vm,uint64_t &bytes,unsigned &allowed) {
            if(handle>limit)return false;
            vm=handle+100; bytes=16384; allowed=handle==1?1:3;
            return true;
        });
    };
    assert(parse()==Complete && p.count==1 && p.handles[0]==101);
    assert(!absent(nullptr,1,102) && !absent(p.handles,0,102));
    assert(!absent(p.handles,p.count,101) && absent(p.handles,p.count,102));
    t.flags=NativeAdrenoManifestFlagHasManifest;
    assert(parse()==Incomplete);
    t.flags=3|(1u<<15); // chunk split
    assert(parse()==Incomplete);
    t.flags=3|NativeAdrenoManifestFlagHasCpuTags;
    assert(parse()==Incomplete);
    t.flags=3; t.count=0;
    assert(parse()==Empty);
    t.count=limit+1;
    assert(parse()==Invalid);
    t.count=1; t.sequence=0;
    assert(parse()==Invalid);
    t.sequence=1;
    t.entries[0]={1,0,NativeAdrenoAccessFlagWrite|1u};
    assert(parse()==Invalid);
    t.entries[0]={1,UINT32_MAX,NativeAdrenoAccessFlagRead|1u};
    assert(parse()==Invalid);
    t.entries[0]={1,0,NativeAdrenoAccessFlagRead};
    assert(parse()==Invalid);
    t.entries[0]={1,0,4};
    assert(parse()==Invalid);
    t.entries[0]={2,3,NativeAdrenoAccessFlagWrite|2u};
    assert(parse()==Invalid);
    for(unsigned i=0;i<limit;i++)t.entries[i]={i+1,0,NativeAdrenoAccessFlagRead|4u};
    t.count=limit;
    assert(parse()==Complete && p.count==limit && p.handles[limit-1]==100+limit);
    t.entries[limit-1].handle=1;
    assert(parse()==Invalid && p.count==0);
    t.entries[limit-1].handle=limit+1;
    assert(parse()==Invalid && p.count==0);
}
