// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Submit.h"
#include "../native/GaokunCache.h"
#include <cassert>
#include <cstdio>
#include <map>
#include <array>
struct BO { uint64_t handle, va, size, cpu; };
static void testImports() {
    using namespace gktm;
    // A client-owned read-only page plus a separate RGhA output.
    gkcache::Manifest wire{};
    gkcache::Plan plan{};
    wire.sequence=1;wire.flags=3;wire.count=2;
    auto set=[&](unsigned i,uint32_t mode) {
        NativeAdrenoAbiSubmitAccess access{};
        assert(accessFor({i+1,mode,0},i?gkproof::bytes:16384,access));
        assert(!access.offset_pages && !access.cpu_tag);
        wire.entries[i]={access.handle,access.offset_pages,access.pages_and_flags};
    };
    const auto lookup=[](uint64_t id,uint64_t &h,uint64_t &n,unsigned &allowed) {
        h=id+10;n=id==1?16384:gkproof::bytes;allowed=id==1?1:3;
        return id==1 || id==2;
    };
    set(0,GpuSurfaceRead);set(1,GpuSurfaceRead|GpuSurfaceWrite);
    assert(plan.resolve(wire,lookup)==gkcache::Complete);
    assert(!plan.isWrite(0) && plan.isWrite(1));
    assert(gkproof::qualify({27,gkproof::frameBase},27,27,1,wire,plan,
        [](uint64_t h,uint64_t){return h==12;})==gkproof::Eligible);
    set(0,GpuSurfaceRead|GpuSurfaceWrite);
    assert(plan.resolve(wire,lookup)==gkcache::Invalid);
    set(0,GpuSurfaceWrite);
    assert(plan.resolve(wire,lookup)==gkcache::Invalid);
    NativeAdrenoAbiSubmitAccess bad{};
    for(auto flags:{0u,4u,5u,~0u})assert(!accessFor({1,flags,0},4096,bad));
    assert(!accessFor({0,1,0},4096,bad) && !accessFor({1,1,1},4096,bad));
    for(uint64_t size:std::array<uint64_t,4>{0,4095,4097,1ull<<42})
        assert(!accessFor({1,1,0},size,bad));
    std::puts("PASS read-only import and distinct writable scanout, invalid access refused");
}
int main() {
    testImports();
    using namespace gktm;
    Profile p;
    NativeAdrenoAbiParams params{2,34,36,0x49,256ULL<<20};
    NativeAdrenoAbiDeviceInfo d{chip,4u<<20,0,trap,0x20000000,0xe0000000,16,6,1,4,1,0};
    assert(p.init(params,d) && p.info.cores==8);
    assert(!p.reserve(0) && !p.reserve(UINT64_MAX));
    assert(p.reserve(1)==d.va_start && p.reserve(page)==d.va_start+page);
    d.va_start=0xffff0000; d.va_size=page*4;
    assert(p.init(params,d) && p.reserve(page*2)==0x100000000ULL);
    assert(!p.reserve(page*2) && p.reserve(page)==0xffff0000 && p.reserve(page)==0x100020000ULL && !p.reserve(1));
    p.release(0x100000000ULL,page*2);
    p.release(0xffff0000,page);
    p.release(0x100020000ULL,page);
    assert(p.freeRanges.size()==1 && p.reserve(3*page)==0x100000000ULL);
    const uint32_t oldTimestamp[]={0x70590001,1}, safe[]={0x70100001,0x70590001};
    assert(!validStream(oldTimestamp,2) && validStream(safe,2) && !validStream(safe,1));
    d.va_size=UINT64_MAX;
    assert(!p.init(params,d) && !p.reserve(1));
    d.va_size=page*4;
    d.chip_id=0x44050001;
    assert(!p.init(params,d));
    d.chip_id=chip;
    d.ubwc_version=5;
    assert(!p.init(params,d));
    std::map<int,BO> owned{{1,{25,0x20000000,page,1}}};
    struct { GpuSubmit header; GpuIb ib; } msg{{4,1,0,0,0},{0x20000000,4,0}};
    NativeAdrenoAbiSubmit out{};
    auto test=[&]{return translate(&msg,sizeof msg,4,owned,out);};
    assert(test() && out.buffer_count==1 && out.buffers[0].handle==25 && out.buffers[0].bytes==16);
    for (size_t size=0;size<sizeof msg;size++) assert(!translate(&msg,size,4,owned,out));
    assert(!translate(&msg,sizeof msg,7,owned,out));
    msg.header.ibs=65535;assert(!test());msg.header.ibs=1;
    msg.header.surfaces=1;assert(!test());msg.header.surfaces=0;
    msg.header.signals=1;assert(!test());msg.header.signals=0;
    msg.header.waits=1;assert(!test());msg.header.waits=0;
    msg.ib.flags=GpuIbBegins;assert(!test());msg.ib.flags=0;
    msg.ib.iova++;assert(!test());msg.ib.iova--;
    msg.ib.iova+=page-16;assert(test());msg.ib.dwords++;assert(!test());
    msg.ib.dwords=0;assert(!test());
    msg.ib.dwords=1;msg.ib.iova=UINT64_MAX-3;assert(!test());
    msg.ib.iova=0x20000000;owned.at(1).cpu=0;assert(!test());
    std::puts("PASS A690 profile, VA bounds, unsupported timeline features, private IB bounds");
}
