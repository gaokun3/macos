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
static void testBatches() {
    using namespace gktm;
    const auto flex=[](uint16_t ibs,uint16_t surfaces) {
        return useFlex(GpuSubmit{1,ibs,surfaces,0,0});
    };
    assert(!flex(0,1) && !flex(1,0));
    assert(flex(1,128) && flex(1,160) && !flex(1,161));
    assert(flex(32,136) && !flex(32,137) && !flex(33,1) && !flex(128,1));
    assert(jobEnd({},128,0,slots,0)==128 && jobEnd({},129,0,slots,0)==0);
    // Each cut is a known application buffer boundary, never just where
    // the wire would be full. Leave waits at the front and signals last.
    constexpr size_t starts[]={64,120,158,248,304};
    assert(jobEnd(starts,330,0,slots,0)==120);
    assert(jobEnd(starts,330,120,slots,0)==248);
    assert(jobEnd(starts,330,248,slots,0)==330);
    assert(jobEnd(starts,330,248,90,16)==304);
    assert(jobEnd(starts,330,304,90,16)==330);
    assert(jobEnd(starts,330,0,63,0)==0);
    assert(jobEnd(starts,330,120,12,0)==120);
    assert(jobEnd(starts,330,304,26,1)==304);
    std::array<size_t,512> cuts{};
    for(size_t j=0;j<cuts.size();j++)cuts[j]=j+1;
    for(size_t imports=0;imports<slots;imports++){
        for(size_t count:{1u,32u,33u,128u,129u,254u,255u,256u,513u}){
            size_t i=0;
            while(i<count){
                size_t end=jobEnd(cuts,count,i,slots-imports,0);
                assert(end>i && end<=count && end-i<=nativeIbs && end-i+imports<=slots);
                i=end;
            }
        }
    }
    struct LocalBO {uint64_t handle,va,size,cpu;};
    std::map<int,LocalBO> owned{{1,{7,0x20000000,page,1}}};
    struct {GpuSubmit h;GpuIb ib[129];} m{};
    m.h.queue=1;
    for(auto &ib:m.ib)ib={owned.at(1).va,1,0};
    NativeAdrenoAbiSubmit out{};
    for(unsigned n=1;n<=129;n++){
        m.h.ibs=n;
        const bool ok=translate(&m,sizeof(GpuSubmit)+n*sizeof(GpuIb),1,owned,out);
        assert(ok==(n<=nativeIbs));
        if(ok)assert(out.buffer_count==n && out.buffers[n-1].handle==7);
    }
    std::puts("PASS import wire limits, 1..129 IB bounds and unsplittable primaries");
}

int main() {
    testBatches();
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
    // Exercise chunked validStream across multiple 1 KiB boundaries and large skips.
    {
        std::array<uint32_t, 900> stream{};
        size_t pos = 0;
        stream[pos++] = (7u << 28) | (0x10u << 16) | 300u; pos += 300;
        while (pos + 3 <= stream.size()) {
            stream[pos++] = (4u << 28) | 2u; pos += 2;
        }
        while (pos < stream.size()) stream[pos++] = (7u << 28) | (0x10u << 16) | 0u;
        assert(validStream(stream.data(), stream.size()));
        stream[stream.size() - 1] = (7u << 28) | (0x59u << 16) | 0u;
        assert(!validStream(stream.data(), stream.size()));
        stream[stream.size() - 1] = (4u << 28) | 1u;
        assert(!validStream(stream.data(), stream.size()));
    }
    d.va_size=UINT64_MAX;
    assert(!p.init(params,d) && !p.reserve(1));
    d.va_size=page*4;
    d.chip_id=0x44050001;
    assert(!p.init(params,d));
    d.chip_id=chip;
    d.ubwc_version=5;
    assert(!p.init(params,d));
    std::map<uint64_t,BO> owned{{25,{25,0x20000000,page,1}},{26,{26,0x20020000,page,2}}};
    std::map<uint64_t,uint64_t> vaIdx{{0x20000000,25},{0x20020000,26}};
    struct { GpuSubmit header; GpuIb ib; } msg{{4,1,0,0,0},{0x20000000,4,0}};
    NativeAdrenoAbiSubmit out{};
    auto test=[&]{
        NativeAdrenoAbiSubmit out2{};
        const bool a=translate(&msg,sizeof msg,4,owned,out);
        const bool b=translateIndexed(&msg,sizeof msg,4,owned,vaIdx,out2);
        assert(a==b);
        if(a)assert(out.buffer_count==out2.buffer_count && out.buffers[0].handle==out2.buffers[0].handle &&
                    out.buffers[0].iova==out2.buffers[0].iova && out.buffers[0].bytes==out2.buffers[0].bytes);
        return a;
    };
    assert(test() && out.buffer_count==1 && out.buffers[0].handle==25 && out.buffers[0].bytes==16);
    msg.ib.iova=0x20010000;assert(!test()); // hole between two BOs
    msg.ib.iova=0x20020000;assert(test() && out.buffers[0].handle==26);
    msg.ib.iova=0x1fffffff;assert(!test());
    msg.ib.iova=0x20000000;
    for (size_t size=0;size<sizeof msg;size++) assert(!translate(&msg,size,4,owned,out) && !translateIndexed(&msg,size,4,owned,vaIdx,out));
    assert(!translate(&msg,sizeof msg,7,owned,out) && !translateIndexed(&msg,sizeof msg,7,owned,vaIdx,out));
    msg.header.ibs=65535;assert(!test());msg.header.ibs=1;
    msg.header.surfaces=1;assert(!test());msg.header.surfaces=0;
    msg.header.signals=1;assert(!test());msg.header.signals=0;
    msg.header.waits=1;assert(!test());msg.header.waits=0;
    msg.ib.flags=GpuIbBegins;assert(!test());msg.ib.flags=0;
    msg.ib.iova++;assert(!test());msg.ib.iova--;
    msg.ib.iova+=page-16;assert(test());msg.ib.dwords++;assert(!test());
    msg.ib.dwords=0;assert(!test());
    msg.ib.dwords=1;msg.ib.iova=UINT64_MAX-3;assert(!test());
    msg.ib.iova=0x20000000;owned.at(25).cpu=0;assert(!test());
    std::puts("PASS A690 profile, VA bounds, unsupported timeline features, private IB bounds");
}
