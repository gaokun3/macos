// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunAlarm.h"
#include <initializer_list>
#include <cassert>
using namespace GaokunAlarm;
struct Fake {
    int fail, step=0;
    bool ok(){return ++step!=fail;}
    bool channel(uint32_t &,uint32_t &){return ok();}
    bool byte(uint8_t off,uint8_t &) {
        constexpr uint8_t offsets[]={0x46,0x48,0x10,0x11,0x12,0x13,0x15,0x18};
        assert(step>=1 && step<=8 && offsets[step-1]==off);
        return ok();
    }
    bool target(uint32_t &){return ok();}
};
namespace { void testTrial(); }
int main() {
    testTrial();
    Route r;
    r.observe(389,0x1000800,0);
    assert(!r.valid());
    r.observe(Apid,0x1006200,0);
    assert(r.valid());
    r.observe(12,0x6200,1);
    assert(!r.valid());
    for (unsigned i=0;i<=512;++i) {
        Route t;
        t.observe(i,0x1006200,0);
        assert(t.valid()==(i==Apid));
    }
    for(unsigned k=1;k<16;++k) {
        Route t;
        t.observe(Apid,(k&8 ? 0 : 1u<<24)|0x6200,k&7);
        assert(!t.valid());
    }
    for (int fail=0;fail<=10;++fail) {
        State s{};
        Fake b{fail};
        assert(snapshot(b,s)==!fail && b.step==(fail?fail:10));
    }
    for (auto f:{&State::ctrl,&State::status,&State::rt,&State::enable,&State::latch}) {
        State s{};
        assert(s.idle());
        s.*f=Bit;
        assert(!s.idle());
    }
    for (auto f:{&State::gate,&State::pending,&State::target}) {
        State s{};
        s.*f=1;
        assert(!s.idle());
    }
}
#include "GaokunAlarmTrial.h"
#include <cstdio>
namespace {
struct Comparator {
    State s{};
    uint32_t now=100;
    unsigned writes=0,fail=0;
    bool valid=true, stale=false;
    Comparator(){s.high=2;}
    bool route() const {return valid;}
    bool counter(uint32_t &v){v=now;return true;}
    bool forward(bool on){s.gate=on;return true;}
    bool channel(uint32_t &g,uint32_t &p){g=s.gate;p=s.pending;return true;}
    bool byte(uint8_t off,uint8_t &v) {
        switch(off) {
            case 0x46:v=s.ctrl;break;
            case 0x48:v=s.status;break;
            case 0x10:v=s.rt;break;
            case 0x11:v=s.type;break;
            case 0x12:v=s.high;break;
            case 0x13:v=s.low;break;
            case 0x15:v=s.enable;break;
            case 0x18:v=s.latch;break;
            default:assert(false);
        }
        return true;
    }
    bool target(uint32_t &v){v=s.target;return true;}
    bool write(unsigned reg,uint32_t v){
        assert(!s.gate);
        if(++writes==fail)return false;
        switch(reg){
            case 0x46:s.ctrl=v;break;
            case 0x48:s.status=v;s.rt=0;break;
            case 0x40:s.target=v;break;
            case 0x11:s.type=v;break;
            case 0x15:assert(false);break;
            case 0x16:s.enable&=~v;break;
            case 0x14:
                assert(v==2 || v==0x202);
                s.latch&=~v;
                if (v==0x202) {
                    assert(!s.ctrl && !s.enable && !s.pending && !s.rt);
                    stale=false;
                    s.enable=2;
                }
                break;
            default:assert(false);
        }
        return true;
    }
    bool ack(){assert(!s.gate && !s.enable && s.pending==2);s.pending=0;return true;}
    void fire(){
        assert(s.enable==2 && s.ctrl==128 && s.type==2);
        now=s.target;
        s.rt=s.pending=s.latch=2;s.status=1;
    }
};
void testExpired(){
    // Only the explicit test can borrow an expired, disabled comparator.
    for(unsigned i=0;i<14;i++){
        Comparator b; Trial t;
        b.s.target=40;
        if(i==0)b.s.target=41;
        if(i==1)b.s.target=100;
        if(i==2)b.s.target=101;
        if(i==3)b.s.target=0;
        if(i==4)b.now=0x80000028u;
        if(i==5)b.s.ctrl=128;
        if(i==6)b.s.pending=2;
        if(i==7)b.s.latch=2;
        if(i==8)b.s.status=1;
        if(i==9)b.s.type=2;
        if(i==10)b.s.gate=1;
        if(i==11)b.s.rt=2;
        if(i==12)b.s.enable=2;
        if(i==13)b.s.low=2;
        assert(t.start(b,false,true) && !b.writes);
    }
    Comparator b;
    b.s.target=40;
    Trial check;
    assert(check.start(b,false) && !b.writes);
    assert(!check.start(b,false,true) && check.retained==40);
    b.fire();
    bool fired=false;
    assert(!check.stop(b,fired) && fired && Trial::baseline(b.s,40));
    Trial wake;
    const auto writes=b.writes;
    b.s.target=39;
    assert(wake.start(b,true,true,check.retained) && b.writes==writes);
    b.s.target=40;
    assert(!wake.start(b,true,true,check.retained));
    b.fire();
    b.s.status=0;
    assert(wake.stop(b,fired)==22 && fired && Trial::residue(b.s,40)==22);
    assert(Trial::residue(b.s,39)==21);
    b.s.rt=0;
    assert(Trial::baseline(b.s,40) && !Trial::residue(b.s,40));

    for(unsigned i=1;i<=9;++i){
        Comparator c; Trial t;
        c.s.target=40;
        c.fail=i;
        const unsigned e=t.start(c,true,true,40);
        if(e){
            assert(!t.stop(c,fired) && !fired && Trial::baseline(c.s,40));
        }else{
            c.fire();
            assert(t.stop(c,fired) && !fired);
        }
    }
    for(unsigned i=0;i<3;i++){
        Comparator c; Trial t;
        c.s.target=40;
        assert(!t.start(c,true,true,40));
        c.s.target=i==0?0:(i==1?40:41);
        const unsigned before=c.writes;
        assert(t.stop(c,fired)==12 && !fired && c.writes==before);
    }
}
void testBackstop(){
    for(unsigned i=0;i<10;++i) {
        Comparator c;
        c.s.target=40;
        Trial t;
        bool fired=false;
        assert(t.start(c,false,true,0,true) && !c.writes);
        assert(!t.start(c,true,true,40,true) && c.s.target==190);
        c.now=120;
        if(i==1)c.now=187;
        if(i==2)c.now=188;
        if(i==3)c.now=99;
        if(i==4)c.s.rt=2;
        if(i==5)c.s.status=1;
        if(i==6)c.s.pending=2;
        if(i==7)c.fire();
        if(i==8)c.fail=c.writes+1;
        if(i==9)c.s.ctrl=0;
        const unsigned rc=t.stop(c,fired);
        assert(t.cancelled==(i<2));
        assert(fired==(i==7));
        if(i==8)assert(rc && !t.cancelled);
        else assert((!rc || (i==4 && rc==22)) && c.s.target==40 && !c.s.ctrl);
    }
}
void testTrial(){
    testBackstop();
    testExpired();
    for(unsigned i=0;i<10;++i){
        Comparator b; Trial t;
        if(i==0)b.valid=false;
        if(i==1)b.s.ctrl=128;
        if(i==2)b.s.target=111;
        if(i==3)b.s.rt=1;
        if(i==4)b.s.pending=2;
        if(i==5)b.s.latch=2;
        if(i==6)b.s.enable=2;
        if(i==7)b.s.type=2;
        if(i==8)b.now=0xfffffffe;
        if(i==9)b.s.gate=1;
        assert(t.start(b,true) && !b.writes);
    }
    for(bool wake:{false,true}) for(unsigned i=0;i<10;++i){
        Comparator b; Trial t;
        b.fail=i;
        bool fired=true;
        const unsigned err=t.start(b,wake);
        if(i && i<=4){
            assert(err && !t.stop(b,fired) && !fired && Trial::baseline(b.s));
            continue;
        }
        assert(!err && b.s.gate==wake && b.s.target==(wake?115:104));
        b.fire();
        const unsigned cleanup=t.stop(b,fired);
        if(!i)assert(!cleanup && fired && t.evidence==31 && Trial::baseline(b.s));
        else assert(cleanup && !fired);
    }
    for(int i=0;i<4;i++){
        Comparator b;Trial t;bool fired=true;
        assert(!t.start(b,true));
        if(i)b.fire();
        if(i==1)b.s.pending|=1;
        if(i==2)b.s.target++;
        if(i==3)b.s.latch=0;
        const auto err=t.stop(b,fired);
        assert(!b.s.gate && !fired);
        if(i==1 || i==2)assert(err);
        else assert(!err && Trial::baseline(b.s));
    }
    for(bool wake : {false,true}){
        Comparator b; Trial t; bool fired=false;
        assert(!t.start(b,wake));
        b.fire();
        b.s.status=0; // CI97, RT remains asserted with CTRL2 already clear
        assert(t.stop(b,fired)==22 && fired && t.evidence==23);
        const unsigned writes=b.writes;
        for(unsigned i=0;i<80;++i) {
            State s{};
            assert(snapshot(b,s) && Trial::residue(s)==22);
            for(auto field:{&State::enable,&State::latch,&State::ctrl,&State::type,&State::low}) {
                State changed=s;
                changed.*field=1;
                assert(Trial::residue(changed)==21);
            }
            s.pending=2;
            assert(Trial::residue(s)==21);
            s.pending=0;s.target=5;
            assert(Trial::residue(s)==21);
        }
        b.s.rt=0;
        assert(!Trial::residue(b.s) && writes==b.writes);
    }
    {
        Comparator b; Trial t; bool fired=false;
        b.stale=true;
        assert(!t.start(b,true) && !b.stale && b.s.enable==2 && !b.s.pending);
        b.fire();
        assert(!t.stop(b,fired) && fired && Trial::baseline(b.s));
    }
    puts("PASS CI98 combined clear then enable, high byte is isolated to bit 1");
    puts("PASS CI97 RT-only residue, reject changed registers, no repeated write");
    puts("PASS RTC eligibility, comparator, IRQ evidence, cancellation, sibling, stale and failed writes");
}
}
