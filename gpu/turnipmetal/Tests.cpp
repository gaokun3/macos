// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Submit.h"
#include <cassert>
#include <cstdio>
#include <map>
struct BO { uint64_t handle, va, size, cpu; };
int main() {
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
