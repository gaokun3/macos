// SPDX-License-Identifier: GPL-2.0-only
// Stage-1 encoder DMA only, using the production page builder and register kit.
#ifdef KERNEL
#error host only
#endif
#include "IrisStreams.h"
#include "GaokunAdspDma.h"
#include "GaokunSlpiDma.h"
#include "GaokunVideoCpBank.h"
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <initializer_list>
#define GK3_IRIS_VT 1
#define GK3_IRIS_ARP_TRIAL 1
namespace gaokun::video {
namespace gkusb {
struct Window {
    volatile uint32_t *ptr=nullptr;
    uint32_t read(unsigned off) const {return ptr[off/4];}
};
}
inline void barrier() {}
bool firmwareRouteWrite(unsigned, size_t, uint32_t);
#include "IrisCpTransport.inc"
}
using namespace gaokun::video;
using namespace gaokun::video::cp;
namespace {
constexpr uint64_t pt=0x223000000ull, payload=0x258000000ull;
constexpr unsigned match=0x800+4*(kSmmuGroups-1);
constexpr unsigned routing=match+0x400;
alignas(16384) uint64_t tables[pool/8];
alignas(8) uint32_t mem[kAperture/4], old[kAperture/4];
bool stuck=false;
unsigned writes=0, drop=0, observed=0;
uint32_t& reg(size_t at){
    assert(!(at&3) && (at<0x2000 || (at>=context && at<context+kPage)));
    return mem[at/4];
}
int read32(void *,size_t at,uint32_t *r){
    *r=reg(at);
    if(at==context+0x58 && reg(attr+0x800)==1) *r|=0x400;
    return 0;
}
int read64(void *,size_t at,uint64_t *r){
    assert(at==context+0x20||at==context+0x28);
    *r=reg(at)|(uint64_t(reg(at+4))<<32);return 0;
}
int write32(void *,size_t at,uint32_t n){
    const ArmSmmu4KStream pair[]={{kSmmuGroups-1,0x2a04},{kSmmuGroups-2,0x2e04}};
    uint32_t prev[2]{};
    assert(allows(pair,prev,2,at,n));
    assert(!allows(pair,prev,0,at,n));
    assert(at==attr||at==attr+0x800||at==match||at==routing||
           at==match-4||at==routing-4||(at>=context && at<context+kPage));
    if(at==attr)assert(n==kFault||n==GK_CPNP_CBAR);
    if(at==routing||at==routing-4)assert(!n || n==kFault || n==15);
    if((at==match||at==match-4) && n && reg(at+0x400)==15){
        assert((reg(context)&1) && reg(attr)==GK_CPNP_CBAR);
        assert(n==(at==match ? 0x80002a04u : 0x80002e04u));++observed;
    }
    if(at==context && !n)assert(reg(routing)!=15 && reg(routing-4)!=15);
    if(at==context+0x58)reg(at)&=~n;
    else if(at==context+0x7f0)reg(context+0x7f4)=stuck;
    else if(at!=context+0x610)reg(at)=n;
    return ++writes==drop;
}
int write64(void *,size_t at,uint64_t n){
    assert(at==context+0x20||at==context+0x28);
    reg(at)=uint32_t(n);reg(at+4)=uint32_t(n>>32);
    return ++writes==drop;
}
ArmSmmu4KIo io{nullptr,kAperture,read32,read64,write32,write64,[](void*){return 0;}};
void reset(){
    writes=drop=observed=0;stuck=false;
    memset(mem,0,sizeof(mem));memset(tables,0,sizeof(tables));
    reg(0)=0x230406;reg(0x20)=0x7c017ed4;
    reg(0x24)=0x6000007f;reg(0x28)=0x5111;
    reg(attr)=kFault;
    reg(0x800+4*171)=0x84002a02;reg(0xc00+4*171)=0x03000078;
    reg(0x1000+4*120)=12;reg(0x1800+4*120)=1;
    memcpy(old,mem,sizeof(mem));
}
}
int main(){
    for(unsigned v:{0u,0x200u,0x400u,0x600u}) {
        assert(contextClean(v));
        for(unsigned bit=0;bit<32;++bit)
            if (bit!=9 && bit!=10) assert(!contextClean(v|(1u<<bit)));
    }
    puts("PASS FSR format bits only, reject all other fault / unknown flags");
    reset();
    reg(context)=0x0900450a; // observed disabled CB15, not a zero-filled mock
    DomainIo<kArpBank> transport{};
    transport.gr.ptr=mem;
    transport.cb.ptr=mem+context/4;
    auto &kit=transport.kit;
    Report probe{};
    Bank survey{kit,probe};
    assert(survey.survey() && !probe.code && probe.step==1);
    assert(kit.write32(kit.cookie,context,0) && kit.write32(kit.cookie,attr,GK_CPNP_CBAR));
    assert(kit.write64(kit.cookie,context+0x20,pt));
    uint64_t ignored=0;
    assert(kit.read64(kit.cookie,context+0x18,&ignored));
    for(unsigned i=0;i<2;++i) transport.routes[i]=survey.route[i];
    transport.reservedSlots=2;
    assert(kit.write32(kit.cookie,0x800,0x80002a04));
    assert(kit.write32(kit.cookie,match,0x80002e04));
    assert(kit.write32(kit.cookie,attr+4,GK_CPNP_CBAR));
    assert(kit.write32(kit.cookie,context+0x58,0));
    assert(kit.write64(kit.cookie,context+0x620,0));
    assert(!kit.write64(kit.cookie,context+0x20,pt));
    assert(!kit.read64(kit.cookie,context+0x20,&ignored) && ignored==pt);
    puts("PASS real CB15 transport survey before reservation and scoped writes");
    reset();Report r{};Bank b{io,r};
    bool ok=b.check(tables,pt,payload);
    printf("cp: ok=%d step=%u rc=%u written=%u leaves=%u seen=%u attached=%u held=%u restored=%u\n",
        ok,r.step,r.code,writes,r.leaves,r.seen,r.attached,r.held,r.restored);
    assert(ok && r.step==8 && r.leaves==52 && r.seen==52 && r.attached==2);
    assert(r.restored && !r.held && observed==2 && !memcmp(mem,old,sizeof(mem)));
    unsigned count=writes;
    for(unsigned i=1;i<=count;i++){
        reset();drop=i;Report v{};Bank f{io,v};
        assert(!f.check(tables,pt,payload));
        assert(v.held || (!memcmp(mem,old,sizeof(mem)) && v.restored));
    }
    reset();Report dirty{};Bank live{io,dirty};
    assert(live.survey() && live.build(tables,pt,payload) && live.start());
    reg(context+0x58)=2;
    assert(!live.finish());
    reset();stuck=true;Report v{};Bank f{io,v};
    assert(!f.check(tables,pt,payload) && v.held && !observed);
    for (auto at:{0x48u,context,context+0x58,attr+0x800,0x20u}){
        reset();reg(at)=at==context+0x58?2u:1u;Report w{};Bank g{io,w};
        assert(!g.check(tables,pt,payload) && !writes);
    }
    for (auto sid:{0x80002a04u,0x80002e04u,0x84002a04u}){
        reset();reg(0x800)=sid;reg(0xc00)=7;
        Report w{};Bank g{io,w};assert(!g.check(tables,pt,payload) && !writes);
    }
    // Firmware left an unused context with non-zero control and both
    // table bases. A stale base is never followed, even by the audit.
    reset();
    reg(context)=0x0900450a;
    reg(context+0x10)=0x101;
    reg(context+0x30)=0x20;
    reg(context+0x20)=0x1000;
    reg(context+0x28)=0x2000;
    reg(context+0x38)=0x4400;
    memcpy(old,mem,sizeof(mem));
    Report cold{};Bank coldBoot{io,cold};
    assert(coldBoot.check(tables,pt,payload) && cold.ttbr==3 && cold.restored);
    assert(!memcmp(mem,old,sizeof(mem)));
    for (auto off:{0x10u,0x20u,0x24u,0x28u,0x2cu,0x30u,0x38u,0x3cu}){
        reset();Report race{};Bank reader{io,race};assert(reader.survey());
        reg(context+off)^=0x100;
        assert(!reader.unchanged(reader.initial));
        assert(!reader.execute(tables,pt,payload) && !writes);
    }
    reset();Report rr{};Bank pending{io,rr};
    assert(pending.survey() && !writes);
    reg(context+0x20)=16384;
    assert(!pending.execute(tables,pt,payload) && !writes);
    reset();reg(0x1000+4*11)=(3u<<16)|(15u<<8);
    Report a{};Bank g{io,a};assert(!g.check(tables,pt,payload) && !writes);
    reset();Report z{};Bank bad{io,z};
    assert(!bad.check(tables,pt,pt) && !writes);
    assert(bad.build(tables,pt,payload));
    tables[1024+52]=tables[1024];
    assert(!bad.audit(false));
    reset();
    Report multi{};Bank bank8{io,multi};
    assert(bank8.survey() && !bank8.build(tables,pt,payload,9));
    assert(!bank8.build(tables,payload+bytes,payload,gk_enc_slots));
    assert(bank8.build(tables,pt,payload,gk_enc_slots));
    assert(bank8.start() && multi.leaves==416 && multi.seen==416 && bank8.finish());
    for (unsigned j=0;j<gk_enc_slots;++j) {
        auto *leaf=tables+1024+(gk_enc_stride/kPage)*j;
        assert(leaf[0] && leaf[51] && !leaf[52] && !leaf[63]);
    }
    tables[1024+52]=tables[1024];assert(!bank8.audit(false));
    puts("PASS CB15 pool with 8 guarded ARP slots and 416 audited leaves");
    puts("PASS CB15 aliases, 52-leaf physical walk, all write-ack failures and TLB timeout");
}
