// SPDX-License-Identifier: GPL-2.0-only
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <deque>
#include <vector>
#include "GaokunBtTty.h"
#include "GaokunBtPower.h"
using namespace gaokun::bt;
using Bytes=std::vector<uint8_t>;
static uint64_t ms;
static bool opened,failWrite,sealed;
static unsigned drained;
static unsigned generation,cut,blocked;
static std::deque<uint8_t> tx,rx;
static Bytes sent,got;
static void (*schedule)();
static void push(std::deque<uint8_t>& q,Bytes data){q.insert(q.end(),data.begin(),data.end());}
struct Owner {
    enum State{Ready,Verified} state=Ready;
    unsigned phase=0;
    struct {unsigned events=0,queries=0,sessions=0,wake=0,sleep=0,ack=0,quietMs=0;} metrics;
    uint64_t (*streamClock)()=[](){return ms;};
    State get(){return state;}
    bool move(State a,State b){if(state!=a)return false;state=b;return true;}
};
static TtyLink linkOps{
    [](bool b){opened=b;}, [](){return opened;}, [](){return generation;},
    [](){return unsigned(tx.size());},
    [](unsigned g,uint8_t *p,unsigned n){
        assert(g==generation);
        unsigned len=std::min({cut,n,unsigned(tx.size())});
        for(unsigned i=0;i<len;i++){p[i]=tx.front();tx.pop_front();}
        return len;
    },
    [](unsigned g,const uint8_t *p,unsigned n){
        assert(g==generation);
        if(ms<blocked)return 0u;
        n=std::min(7u,n);
        got.insert(got.end(),p,p+n);
        return n;
    },
    [](unsigned g){return g && (g==drained || (generation==g && !opened && tx.empty()));},
    [](bool *a,unsigned *d,bool *stop){*a=opened;*d=drained;*stop=sealed;return generation;}
};
struct Port {
    bool rxErrors(){return false;}
    bool pendingRx(){return !rx.empty();}
    bool readBytes(uint8_t *p,size_t n){assert(n==1&&pendingRx());*p=rx.front();rx.pop_front();return true;}
    bool writeBytes(const uint8_t *p,size_t n){
        assert(n&&n<=32);
        sent.insert(sent.end(),p,p+n);
        return !failWrite;
    }
};
static Owner run(void (*tick)(),const char *want,bool resident=false){
    ms=0;generation=1;cut=128;blocked=0;failWrite=false;
    tx.clear();rx.clear();sent.clear();got.clear();
    Owner o;
    Port uart;
    TtySession tty(&linkOps,true,0);
    drained=0;sealed=false;
    if(resident){generation=0;opened=false;}
    schedule=tick;tick();
    const char *rc=CorePump<Port,Owner>{uart,o,tty}.run([](unsigned n){ms+=n;assert(ms<300000);schedule();},resident);
    printf("%s at %llu ms\n",rc,(unsigned long long)ms);
    assert(!strcmp(rc,want));
    assert((o.state==Owner::Verified)==(!strcmp(rc,"power-ok")));
    return o;
}
static Bytes packet(){Bytes b{2,1,0,0x2c,1};for(unsigned i=0;i<300;++i)b.push_back(uint8_t(i));return b;}
static void testPowerOwner() {
    PowerRequest p;
    p.tty=&linkOps;
    p.streamClock=[](){return ms;};
    assert(p.claim() && !p.claim());
    assert(p.arm() && !p.arm() && !p.begin(true));
    assert(p.begin(false) && !p.begin(false));
    p.close();
    assert(p.get()==PowerRequest::Stopping);
    p.finish(true);
    assert(p.get()==PowerRequest::Off && !p.arm());
    PowerRequest cancelled;
    cancelled.tty=&linkOps;
    cancelled.streamClock=p.streamClock;
    assert(cancelled.claim() && cancelled.arm());
    cancelled.close();
    assert(cancelled.get()==PowerRequest::Failed && !cancelled.begin(false));
}
int main(){
    testPowerOwner();
    setbuf(stdout,nullptr);
    auto o=run([]{
        if(!ms){cut=1;push(tx,{1,1,16,0});push(rx,{0xfd,4,0xff,3,0xfc,0xfd,0xfe});}
        if(ms==20)opened=false;
    },"power-ok");
    assert(o.metrics.ack==1 && o.phase==4);
    assert(sent==Bytes({0xfc,1,1,16,0})&&got==Bytes({4,0xff,3,0xfc,0xfd,0xfe}));
    run([]{
        if(!ms){blocked=15;push(tx,packet());push(rx,packet());push(rx,{4,0xff,0});}
        if(ms==150)opened=false;
    },"power-ok");
    auto want=packet();want.insert(want.end(),{4,0xff,0});
    assert(sent==packet()&&got==want);
    o=run([]{
        if(!ms||ms==2500||ms==6500||ms==12500)
            for(int j=0;j<6;++j)push(tx,{1,1,16,0});
        if(ms==2501||ms==6501||ms==12501){assert(sent.back()==0xfd);push(rx,{0xfc});}
        if(ms==12530)opened=false;
    },"power-ok");
    assert(o.metrics.sleep==3&&o.metrics.wake==3&&sent.size()==102);
    run([]{if(!ms)push(tx,{1,1,16});},"core-stall");assert(sent.empty());
    run([]{if(!ms)push(rx,{4,0xff,2,42});},"core-stall");
    run([]{if(!ms)push(tx,{1,1,16,0});else generation=2;},"core-undrained");
    run([]{if(!ms){failWrite=true;push(tx,{1,1,16,0});}},"core-fault");
    assert(sent.size()==4);
    run([]{if(!ms)push(rx,{0xaa});},"core-frame");
    run([]{if(!ms||ms==2500)push(tx,{1,1,16,0});},"core-tx");
    assert(sent.size()==15&&sent[4]==0xfe&&std::count(sent.begin(),sent.end(),0xfd)==10);
    // Serve a fresh process on each open. Simulated client exits release
    // the same descriptor as an explicit close.
    o=run([]{
        if(ms<7000)return;
        unsigned t=unsigned(ms-7000);
        if(t==60000){sealed=true;return;}
        if(t%10000==0){opened=true;++generation;push(tx,{1,1,16,0});}
        if(t%10000==1 && generation>1)push(rx,{0xfc});
        if(t%10000==10)push(rx,{4,14,4,1,1,16,0});
        if(t%10000==30){opened=false;drained=generation;}
        if(t%10000==70)push(rx,{0xfe,0xfd,0xfe});
    },"power-ok",true);
    assert(o.metrics.sessions==6 && o.phase==6 && o.metrics.events==42 && got.size()==42);
    assert(o.metrics.sleep==6 && o.metrics.wake==5 && o.metrics.ack==6);
    // Reopen immediately, before the worker even observes the close.
    o=run([]{
        if(!ms){opened=true;generation=1;}
        else if(ms<=4095){drained=generation;++generation;}
        else {opened=false;drained=generation;sealed=true;}
    },"power-ok",true);
    assert(o.metrics.sessions==4096 && !o.phase);
    run([]{if(ms==120000)sealed=true;},"power-ok",true);
    run([]{if(ms==1)push(rx,{4,1,0});},"core-gap",true);
    run([]{if(ms==1)push(rx,Bytes(33,0xfe));},"core-gap",true);
    run([]{if(ms==1){failWrite=true;push(rx,{0xfd});}},"core-gap-tx",true);
    run([]{if(!ms){generation=2;opened=true;}},"core-generation",true);
    run([]{if(!ms){generation=1;opened=true;sealed=true;}},"core-generation",true);
    run([]{if(!ms){generation=1;opened=true;push(tx,{1,1,16,0});}
           if(ms==3){drained=1;opened=false;}},"core-undrained",true);
    run([]{if(!ms){generation=1;opened=true;push(tx,{1,1,16,0});}
           if(ms==1)push(rx,{4,14,4,1,3,16,0});
           if(ms==3){drained=1;opened=false;}},"core-undrained",true);
    run([]{if(!ms){generation=1;opened=true;push(tx,{1,1,16,0});}
           if(ms==1)push(rx,{4,15,4,0,1,1,16});
           if(ms==3){drained=1;opened=false;sealed=true;}},"power-ok",true);
    run([]{if(!ms){generation=1;opened=true;push(tx,{1,1,16,0});}
           if(ms==4){drained=1;generation=2;}},"core-undrained",true);
    run([]{if(!ms){generation=1;opened=true;push(tx,{1,1,16,0});}},"core-stall",true);
    run([]{if(!ms){generation=1;opened=true;push(tx,{1,1,16});}
           if(ms==3){drained=1;opened=false;}},"core-undrained",true);
    run([]{if(!ms){generation=1;opened=true;}if(ms==1)opened=false;},"core-undrained",true);
    run([]{if(!ms){generation=1;opened=true;for(int i=0;i<33;++i)push(tx,{1,1,16,0});}},"core-fault",true);
    puts("PASS 4096 immediate handoffs, 120 s idle, late RX, command mismatch, incomplete close, IBS and contention");
}
