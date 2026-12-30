// SPDX-License-Identifier: GPL-2.0-only
#ifdef KERNEL
#error host only
#endif
#include <initializer_list>
#include "GaokunVideoArp.h"
#include <cassert>
#include <cstdio>
using namespace gaokun::video::arp;
static void lifecycle();
int main() {
    lifecycle();
    alignas(64) unsigned char data[page];
    const Block ctl{0x100000000,page};
    u64 regs[4]{};
    assert(prepare_bridge(ctl.base,page,regs) && regs[0]==ctl.base+6 && regs[1]==regs[0] &&
        regs[2]==(page|0x21a) && regs[3]==3);
    assert(!prepare_bridge(0,page,regs) && !prepare_bridge(ctl.base+1,page,regs));
    for(bool table:{false,true})for(bool grant:{false,true}) {
        const Block run{0x110000000,table ? page : arpBytes};
        const auto kind=table ? Region::table : Region::buffer;
        const auto op=grant ? Direction::grant : Direction::reclaim;
        memset(data,0xaa,sizeof data);
        assert(prepare(data,ctl,run,kind,op,regs));
        assert(regs[0]==ctl.base+64 && regs[1]==16 && regs[2]==ctl.base && regs[3]==ctl.base+192);
        unsigned char ref[256]{};
        auto put=[&](int n,u64 x){memcpy(ref+n,&x,8);};
        put(0,grant ? 3 : table ? 3|(11ull<<32) : 11);
        put(64,run.base);put(72,run.size);
        put(128,grant ? table ? 3|(6ull<<32) : 11|(6ull<<32) : 3|(7ull<<32));
        if(grant && table)put(152,11|(4ull<<32));
        put(192,!grant && table ? 8 : 4);put(200,ctl.base+128);
        put(208,grant && table ? 48 : 24);
        assert(!memcmp(data,ref,256) && data[256]==0xaa);
        assert(!prepare(data,ctl,{run.base,run.size-4096},kind,op,regs));
        assert(!prepare(data,ctl,{ctl.base,run.size},kind,op,regs));
        assert(!prepare(data,ctl,{limit,run.size},kind,op,regs));
        assert(!prepare(data,ctl,{run.base+4096,run.size},kind,op,regs));
        assert(!prepare(data,ctl,{0,run.size},kind,op,regs));
        assert(!prepare(data,ctl,run,Region(3),op,regs));
    }
    puts("PASS Linux SMCCC64 MP_ASSIGN request layouts, table sharing, private ARP and return");
}
#include "GaokunVideoArpTrial.h"
struct Model {
    alignas(64) unsigned char scratch[page]{};
    unsigned current=0,fail=0,live=0,secondFailure=0;
    bool pending=false,waiting=false,deleted=false;
    Block control() const {return {0x100000000,page};}
    Block tables() const {return {0x100004000,page};}
    Block payload() const {return {0x100008000,arpBytes};}
    unsigned char *commands() {assert(!waiting);return scratch;}
    Reply result(unsigned step){
        assert(!waiting && !deleted);
        current=step;
        if(step==fail || step==secondFailure) {
            waiting=pending;
            return {waiting ? 1 : 0,1};
        }
        return {0,0,99};
    }
    Reply create(u64 *args) {assert(!current && args[0]==control().base+6);return result(2);}
    Reply assign(u64 *args,u32 info) {
        assert(info==0x1117 && args[0]==control().base+64 && args[3]==control().base+192);
        u64 pa=0;memcpy(&pa,scratch+64,8);
        const bool shared=pa==tables().base;
        assert(shared || pa==payload().base);
        const auto bit=shared ? kTable : kPayload;
        const bool grant=!(live&bit);
        assert(grant ? scratch[128]==(shared ? 3 : 11) : scratch[128]==3);
        assert(scratch[192]==(!grant && shared ? 8 : 4));
        auto reply=result(grant ? shared ? 3 : 4 : shared ? 6 : 5);
        if(reply.ok()) live^=bit;
        return reply;
    }
    Reply remove(u64 id) {assert(id==99);auto ret=result(7);deleted=ret.ok();return ret;}
};
static void lifecycle(){
    for(bool pending:{false,true})for(unsigned fail=0;fail<=7;++fail) {
        if(fail==1)continue;
        Model m{};m.pending=pending;m.fail=fail;
        Outcome result{};
        assert(trial(m,result)==!fail);
        assert((unsigned)result.step==fail && !(m.live&~result.held) && m.deleted==result.deleted);
        assert(!fail ? !result.held && result.grants==6 && result.returns==6 :
            pending ? (result.held&kControl) && !m.deleted : fail==2 ? !m.deleted : result.held);
        if (fail==4 && !pending) assert(result.returns==kTable && result.held==kPayload);
        if (fail==5 && pending) assert(result.held==7);
        if (fail==6)assert(result.held&kTable);
    }
    // If cleanup fails too, keep the first error and quarantine the union.
    Model m{};Outcome s{};
    m.fail=4;m.secondFailure=6;
    assert(!trial(m,s) && s.step==4 && s.held==6 && !s.returns && s.deleted);
    m={};m.fail=5;m.secondFailure=7;
    assert(!trial(m,s) && s.step==5 && s.held==5 && s.returns==2 && !s.deleted);
    m={};m.fail=6;m.secondFailure=7;
    assert(!trial(m,s) && s.step==6 && s.held==3 && s.returns==4 && !s.deleted);
    // A late disconnect must not return either backing store, even
    // when the bridge is independently safe to drop.
    for(auto mode:{Mapping::passed, Mapping::rejected, Mapping::retain}){
        for(unsigned fail:{0u,3u,4u}){
            m={};m.fail=fail;
            unsigned calls=0;
            const bool ok=trial(m,s,[&]{
                assert(m.live==6 && m.current==4 && !m.deleted);
                ++calls;return mode;
            });
            assert(ok==(!fail && mode==Mapping::passed));
            assert(calls==!fail && m.deleted);
            if(!fail){
                assert(s.grants==6 && s.held==m.live);
                assert(s.returns==(mode==Mapping::retain?0u:6u));
                assert(s.held==(mode==Mapping::retain?6u:0u));
                assert(s.step==(mode==Mapping::passed?0:8));
            }
        }
    }
    m={};m.fail=7;
    assert(!trial(m,s,[]{return Mapping::retain;}) && s.held==7 && s.step==8);
    // No service calls when the data and control spans overlap.
    struct Overlap: Model {Block payload() const {return {control().base,arpBytes};}};
    Overlap bad{};
    assert(!trial(bad,s) && s.step==1 && !bad.current && !s.held);
    puts("PASS assignment and rollback at every service boundary, interrupted calls quarantined");
}
