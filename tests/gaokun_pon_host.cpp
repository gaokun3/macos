// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
static constexpr uint8_t kPowerBit = 128;
#include "GaokunPonProbe.h"
struct Gate {
    bool permitted=true, enableOk=true, maskOk=true, masked=true;
    unsigned count=0, fire=1, after=0, enables=0, masks=0;
    bool deliveryReady(){return permitted && !count && bit && high==2;}
    bool setMasked(bool value){
        if (!value) { ++enables; if (!enableOk) return false; }
        else { ++masks; if (!maskOk) return false; }
        masked=value; return true;
    }
    unsigned irqCount(){ return count; }
    bool ready=true, refuse=false, stuck=false;
    unsigned reads=0, writes=0, bit=0, high=2, low=0, waits=0;
    bool gateReady(){return ready;}
    void gateWrite(unsigned v) {
        assert((writes==0 && v==1) || (writes==1 && !v));
        ++writes;
        bit=v ? !refuse : stuck;
    }
    unsigned gateRead(){ ++reads; return bit; }
    unsigned parentState(){ return writes==1 ? high : low; }
    void settle(){
        ++waits;
        if (!masked && waits>after && fire) { count=fire; masked=true; }
    }
};
struct Fake {
    bool route=true, attachOk=true, dispatched=false;
    unsigned attaches=0, calls=0, gate=0, flags=0, opens=0, masks=0;
    bool masked=true, canOpen=true, canEnable=true, fault=false;
    unsigned irqCount(){ return calls; }
    bool configured(){ return !fault; }
    bool directReady(){ return !calls && !pic && masked && !gate && canOpen; }
    void directWrite(unsigned value) {
        assert(value<=1 && opened>closed);
        if (value) {assert(masked && !gate && reg[0x15]==128); ++opens;}
        else assert(masked);
        gate=value;
    }
    unsigned gateRead(){ return gate; }
    bool setMasked(bool m) {
        if (!m) {assert(gate==1 && !pic); if (!canEnable) return false;}
        else ++masks;
        masked=m;
        return true;
    }
    unsigned parentState(){return masked ? 0u : 1u;}
    bool directLive(){return gate && !masked && !pic && !fault;}
    void recordGate(unsigned f){flags=f;}
    bool attachMasked(){ ++attaches; return attachOk; }
    unsigned pulses=0;
    bool parentReady(){return route;}
    void sampleGate(bool deliver){assert(pic==128 && reg[0x15]==0); ++pulses; dispatched=deliver;}
    uint8_t reg[32] = {};
    unsigned openError=0, opened=0, closed=0, writes=0, reads=0, failRead=0, failWrite=0;
    bool blocked=false, ignore=false, timeout=false;
    Fake() {
        reg[0x11]=reg[0x12]=128;
        reg[0x15]=1;
        reg[0x18]=2;
    }
    unsigned open() { if (!openError) ++opened; return openError; }
    unsigned pic=0, acks=0, waits=0;
    bool hideOnMask=false, witnessed=false;
    unsigned enabledLatch=0, enabledPic=0, rechecks=0;
    bool heldOnEnable=false;
    void recordRecheck() { ++rechecks; }
    unsigned onMask=256;
    bool deny=false, stuck=false, changed=false, slow=false;
    bool parentMasked() { return !blocked; }
    bool gateClosed() { return !changed; }
    unsigned pending() { return pic; }
    bool quiet() { return !blocked && gateClosed() && !pic; }
    void settle() { ++waits; if (slow) pic=0; }
    bool ackPower() {
        assert(pic==128 && ((reg[0x18]&128) || witnessed) && !(reg[0x15]&128));
        if (deny || blocked || changed) return false;
        ++acks;
        if (!stuck && !slow) pic=0;
        return true;
    }
    void close() { assert(closed < opened); ++closed; }
    uint64_t time() { return 42; }
    bool expired(uint64_t t) { assert(t==42); return timeout; }
    bool read(uint8_t i, uint8_t &v) {
        assert(opened>closed);
        if (++reads==failRead) return false;
        v=reg[i]; return true;
    }
    unsigned write(unsigned i) {
        assert(opened>closed && i>=0x14 && i<=0x16);
        if (++writes==failWrite) return 16;
        if (i==0x15 && !ignore) {
            reg[i]|=128;
            reg[0x18]|=enabledLatch;
            pic|=enabledPic;
            if (heldOnEnable) reg[0x10]|=128;
        }
        if (i==0x16) {
            reg[0x15]&=127;
            witnessed=(reg[0x18]&128) && pic==128;
            if (hideOnMask) reg[0x18]&=127;
            if (onMask<=255) pic=onMask;
        }
        if (i==0x14) { assert(!(reg[0x15]&128)); reg[0x18]&=127; }
        return 0;
    }
};
static void arm(PonProbe &p,Fake &io) {
    assert(!p.request(2) && p.request(1) && !p.request(1));
    p.step(io,false);
    assert(p.get()==(PonProbe::Checked|(25u<<16)) && io.writes==2 && io.closed==1);
    assert(!p.request(1) && p.request(2));
    p.step(io,false);
    assert((p.get()&255)==PonProbe::Armed && io.reg[0x15]==129);
}
struct WaitMock {
    unsigned calls=0, queued=0, canceled=0, blocked=0;
    bool refuse=false, during=false;
    PonWait result=PonTick;
    bool signaled() { return calls!=0; }
    bool beginWait() { ++queued; if (during) ++calls; return !refuse; }
    void cancel() { assert(queued && calls && !blocked); ++canceled; }
    PonWait block() { assert(queued && !canceled); ++blocked; return result; }
};
int main() {
    for (unsigned status : {0x7f0005u,0x7d0005u}) {
        PonProbe p{};
        p.status=status;
        unsigned calls=1;
        constexpr unsigned lines=0xa04708u;
        for (unsigned bit : {0u,1u,2u,3u,8u,9u,10u,12u,14u,16u,23u})
            assert(!p.recycle(219,1,&calls,0,lines^(1u<<bit)));
        assert(!p.recycle(67,1,&calls,0,lines));
        assert(!p.recycle(219,1,&calls,1,lines));
        assert(!p.recycle(219,0,&calls,0,lines));
        assert(calls==1 && p.get()==status);
        assert(p.recycle(219,1,&calls,0,lines));
        assert(!calls && !p.get() && !p.request(5) && p.request(1));
    }
    for (unsigned count : {0u,1u,2u}) {
        for (unsigned bit : {1u,4u,8u,16u,32u,64u}) {
            PonProbe bad{};
            bad.status=0x7f0005u^(bit<<16);
            unsigned calls=count;
            assert(!bad.recycle(219,1,&calls,0,0xa04708u));
            assert(calls==count);
        }
        if (count!=1) {
            PonProbe bad{};
            bad.status=0x7f0005u;
            unsigned calls=count;
            assert(!bad.recycle(219,1,&calls,0,0xa04708u));
            assert(calls==count && !bad.request(1) && !bad.request(5));
        }
    }

    {
        PonProbe p;
        constexpr unsigned live=0xa04f09u;
        assert(!p.napReady(67,1,0,0,live));
        p.publish(PonProbe::Armed,0,1,0);
        assert(p.napReady(67,1,0,0,live));
        assert(p.napReady(67,1,0,0,live|0x20f0u));
        for (unsigned i=0;i<24;++i)
            if ((1u<<i)&0xff570fu) assert(!p.napReady(67,1,0,0,live^(1u<<i)));
        assert(!p.napReady(67,0,0,0,live));
        assert(!p.napReady(67,1,1,0,live));
        assert(!p.napReady(67,1,0,1,live));
        for (unsigned gate : {0u,1u,3u,91u,219u}) assert(!p.napReady(gate,1,0,0,live));
        p.publish(PonProbe::Hit,0,127,0);
        assert(!p.napReady(67,1,0,0,live));
    }
    {
        WaitMock before; before.calls=1;
        assert(ponWaitOnce(before)==PonRace && !before.queued);
        WaitMock during; during.during=true;
        assert(ponWaitOnce(during)==PonRace && during.canceled==1 && !during.blocked);
        WaitMock refused; refused.refuse=true;
        assert(ponWaitOnce(refused)==PonWaitError && !refused.blocked && !refused.canceled);
        for (auto v : {PonWoken,PonTick,PonWaitError}) {
            WaitMock w; w.result=v;
            assert(ponWaitOnce(w)==v && w.blocked==1 && w.queued==1 && !w.canceled);
        }
    }
    for (unsigned i=0;i<8;i++) {
        Fake io; PonProbe p;
        io.reg[0x15]=io.reg[0x18]=0;
        assert(p.request(1)); p.step(io,false);
        assert(p.request(5)); p.step(io,false);
        assert(!io.masked && io.gate==1);
        io.timeout=i==1;
        io.calls=i==2 || i==7;
        if (i==3 || i==7) io.pic=io.reg[0x18]=128;
        if (i==4) io.fault=true;
        if (i==5) io.failRead=io.reads+1;
        p.step(io,i==6 || i==7,i!=1);
        constexpr unsigned lines=0xa04708u;
        assert(io.masked && !io.gate && io.closed==2);
        if (i) {
            assert(!p.recycleTimer(91,1,&io.calls,0,lines));
            assert((p.get()&255)==(i==1?PonProbe::Expired:PonProbe::Failed));
            continue;
        }
        assert(p.get()==(PonProbe::TimerClosed|(25u<<16)) && io.flags==91 && !io.acks);
        assert(!p.recycle(219,1,&io.calls,0,lines));
        assert(!p.recycleTimer(219,1,&io.calls,0,lines));
        assert(!p.recycleTimer(91,0,&io.calls,0,lines));
        assert(!p.recycleTimer(91,1,&io.calls,1,lines));
        for (unsigned b : {0u,1u,2u,3u,8u,9u,10u,12u,14u,16u,23u})
            assert(!p.recycleTimer(91,1,&io.calls,0,lines^(1u<<b)));
        io.calls=1;
        assert(!p.recycleTimer(91,1,&io.calls,0,lines) && io.calls==1);
        io.calls=0;
        assert(p.recycleTimer(91,1,&io.calls,0,lines) && !p.get());
        assert(!p.recycleTimer(91,1,&io.calls,0,lines) && p.request(1));
    }
    {
        Fake io; PonProbe p;
        io.reg[0x15]=io.reg[0x18]=0;
        assert(p.request(1));p.step(io,false);
        assert(p.request(5));p.step(io,false);
        io.calls=1;io.masked=true;
        p.step(io,false,false,true);
        assert(io.flags==219 && !io.acks && !io.gate && io.masked);
        assert(p.get()==(PonProbe::AlarmClosed|(25u<<16)));
    }
    puts("PASS timer closure, masked parent, late event, expiry and fresh preflight");
    for(unsigned i=0;i<13;++i){
        Fake io; PonProbe p;
        io.reg[0x15]=io.reg[0x18]=0;
        assert(!p.request(5) && p.request(1)); p.step(io,false);
        assert(p.request(5) && !p.request(5) && !p.request(4));
        io.canOpen=i!=1; io.canEnable=i!=2;
        if(i==3)io.reg[0x15]=1;
        p.step(io,false);
        if (i>=1 && i<=3) {
            assert((p.get()&255)==PonProbe::Failed && io.masked && !io.gate);
            assert(io.reg[0x15]==(i==3?1:0) && !io.acks && io.closed==2);
            continue;
        }
        assert((p.get()&255)==PonProbe::Armed && !io.masked && io.gate && io.flags==67);
        p.step(io,false); assert(!io.masked && io.gate);
        if (i==4) io.timeout=true;
        else if(i==5) io.failRead=io.reads+1;
        else if(i==6) { io.calls=1; io.masked=true; }
        else if(i==7) io.fault=true;
        else {
            io.calls=i==8?0:i==9?2:1;
            io.masked=io.calls>0;
            io.pic=i==10?129:128; io.reg[0x18]=128;
            io.hideOnMask=true;
        }
        p.step(io,i==0 || i==8 || i==9 || i==10 || i==12);
        assert(io.masked && !io.gate && io.masks==1 && io.closed==2);
        assert(io.reg[0x15]==0 && !io.pulses && !io.dispatched);
        if(i==0 || i==11 || i==12) {
            assert(io.flags==219 && io.acks==1 && (p.get()&255)==PonProbe::Hit);
        } else if(i==4) {
            assert(io.flags==91 && (p.get()&255)==PonProbe::Expired);
            assert(p.request(5));
        } else {
            assert((p.get()&255)==PonProbe::Failed && !p.request(5));
            assert(io.acks==unsigned(i==8 || i==9));
        }
    }
    puts("PASS direct IRQ before poll, timeout, failure, missing or double delivery, sibling and cleanup");
    for (unsigned i=0;i<11;i++) {
        Gate io;
        if (i==1) io.permitted=false;
        if (i==2) io.high=0;
        if (i==3) io.fire=0;
        if (i==4) io.fire=2;
        if (i==5) io.count=1;
        if (i==6) io.maskOk=false;
        if (i==7) io.enableOk=false;
        if (i==8) io.after=19;
        if (i==9) io.after=20;
        if (i==10) io.high=4;
        const unsigned flags=ponGateSample(io,true);
        const unsigned expected[]={223,31,27,95,127,31,255,31,223,95,59};
        assert(flags==expected[i]);
        assert(io.masked && !io.bit && io.waits<=20);
        assert(io.enables==io.masks && io.enables==unsigned(i!=1 && i!=2 && i!=5 && i!=10));
    }
    for(unsigned i=0;i<6;i++) {
        Fake io; PonProbe p;
        io.reg[0x15]=io.reg[0x18]=0;
        assert(!p.request(4) && p.request(1)); p.step(io,false);
        assert(p.request(4) && !p.request(3) && !p.request(4));
        if (i==1) io.attachOk=false;
        if (i==2) io.route=false;
        if (i==3) io.reg[0x18]=1;
        p.step(io,false);
        if (i>=1 && i<=3) {
            assert((p.get()&255)==PonProbe::Failed && io.writes==2);
            assert(io.attaches==unsigned(i==1));
            continue;
        }
        assert((p.get()&255)==PonProbe::Armed && io.attaches==1);
        io.pic=i==4?129:128; io.reg[0x18]=128;
        p.step(io,i!=5);
        assert(io.dispatched==(i==0));
    }
    puts("PASS one-shot IRQ isolation, failed attachment, retries and cleanup");
    for (unsigned i=0;i<8;i++) {
        Gate io;
        io.ready=i!=1; io.refuse=i==2; io.stuck=i==3;
        if (i==4) io.high=0;
        if (i==5) io.high=1;
        if (i==6) io.low=2;
        if (i==7) io.low=4;
        const unsigned expect[]={31,0,25,23,27,59,15,47};
        assert(ponGateSample(io)==expect[i]);
        assert(io.writes==(i==1?0u:2u) && io.reads==io.writes && io.waits<=6);
    }
    for (unsigned i=0;i<8;i++) {
        Fake io; PonProbe p;
        io.reg[0x15]=io.reg[0x18]=0;
        assert(!p.request(3) && p.request(1)); p.step(io,false);
        assert(p.request(3) && !p.request(2) && !p.request(3));
        if (i==1) io.route=false;
        if (i==2) io.reg[0x15]=1;
        if (i==3) io.reg[0x18]=1;
        p.step(io,false);
        if (i>=1 && i<=3) {
            assert((p.get()&255)==PonProbe::Failed && !io.pulses && io.writes==2);
            continue;
        }
        assert((p.get()&255)==PonProbe::Armed);
        io.pic=i==4?129:128;
        io.reg[0x18]=i==5?0:128;
        if (i==6) io.reg[0x15]|=1;
        p.step(io,i!=7);
        assert(io.pulses==(i==0?1u:0u) && !io.dispatched);
        if (!i) assert(p.get()==(PonProbe::Hit|(127u<<16)) && io.acks==1);
    }
    puts("PASS PON isolated gate guard, failed readback, pending and restoration");
    for (unsigned i=0;i<11;++i) {
        Fake io; PonProbe p;
        p.step(io,false); assert(!io.opened && !io.writes);
        if (i<3) io.openError=i+1;
        if (i==3) io.blocked=true;
        const unsigned offset[]={0,0,0,0,0x10,0x11,0x12,0x13,0x15,0x18};
        if (i>=4 && i<10) io.reg[offset[i]]^=128;
        assert(p.request(1)); p.step(io,i==10);
        assert(!io.writes && (p.get()&255)==PonProbe::Failed && io.opened==io.closed);
        assert(!p.request(2) && !p.request(1));
    }
    // CI79: a released key edge can be unmasked by the preflight
    // itself. The PMIC indication then disappears before the PIC bit.
    for (unsigned i=0;i<12;i++) {
        Fake io; PonProbe p;
        io.reg[0x15]=io.reg[0x18]=0;
        io.enabledLatch=io.enabledPic=128;
        io.hideOnMask=i!=1;
        if (i==2) io.enabledLatch=0;
        if (i==3) io.enabledPic=129;
        if (i==4) io.heldOnEnable=true;
        if (i==5) io.onMask=129;
        if (i==6) io.deny=true;
        if (i==7) io.stuck=true;
        if (i==8) io.onMask=0;
        if (i==9) io.enabledLatch=129;
        if (i==10) io.failWrite=3;
        assert(p.request(1)); p.step(io,false);
        assert(!io.reg[0x15] && io.closed==1 && !io.opens && !io.pulses);
        if (i<2 || i==11) {
            assert(io.rechecks==1 && io.acks==1 && !io.pic);
            assert((p.get()&255)==PonProbe::Check && !p.request(5));
            if (i!=11) io.enabledLatch=io.enabledPic=0;
            p.step(io,false);
            assert(io.closed==2 && io.rechecks==1);
            if (i!=11) assert(p.get()==(PonProbe::Checked|(25u<<16)) && p.request(5));
            else assert((p.get()&255)==PonProbe::Failed && !p.request(5));
        } else {
            assert((p.get()&255)==PonProbe::Failed && !io.rechecks && !p.request(5));
            assert(io.acks==unsigned(i==7 || i==10));
        }
    }
    puts("PASS preflight isolated released edge, clean recheck and bounded failure");
    for(unsigned i=1;i<=12;i++) {
        Fake io; PonProbe p;
        io.failRead=i;
        assert(p.request(1)); p.step(io,false);
        assert((p.get()&255)==PonProbe::Failed && io.closed==1 && io.reg[0x15]==1);
    }
    for(unsigned i=1;i<=2;i++) {
        Fake io; PonProbe p;io.failWrite=i;
        assert(p.request(1));p.step(io,false);
        assert((p.get()&255)==PonProbe::Failed && (p.get()>>24)==16 && io.writes==i);
        p.step(io,false);assert(io.writes==i && io.closed==1);
    }
    for(unsigned i=0;i<8;i++) {
        Fake io; PonProbe p;arm(p,io);
        assert(!p.request(2));
        if (i==0) for(unsigned j=0;j<7199;j++) p.step(io,false);
        if (i==1) io.timeout=true;
        if (i==2 || i==3 || i==6) io.reg[0x18]|=128;
        if (i==5) io.failRead=io.reads+1;
        if (i==6) io.failWrite=io.writes+2;
        if (i==7) io.blocked=true;
        p.step(io,i==2 || i==4 || i==7);
        assert(io.closed==2 && io.reg[0x15]==1);
        assert(io.reg[0x18]==(i==6?130:2));
        unsigned phase=p.get()&255;
        if (i<2) assert(phase==PonProbe::Expired && p.request(2));
        else if(i<5) {
            assert(phase==PonProbe::Hit && !p.request(2));
            assert((p.get()>>16)==(i==2?31u:i==3?29u:27u));
        } else assert(phase==PonProbe::Failed && !p.request(2));
    }
    for (unsigned i=0;i<9;i++) {
        Fake io; PonProbe p; arm(p,io);
        const unsigned beforeStop=io.waits;
        if (i!=6) io.reg[0x18]|=128;
        io.pic=i==3 ? 129 : 128;
        io.deny=i==1; io.stuck=i==2; io.changed=i==4; io.blocked=i==5; io.slow=i==7;
        if (i==8) io.failWrite=io.writes+2;
        p.step(io,true);
        assert(io.closed==2 && io.reg[0x15]==1);
        const unsigned state=p.get()&255, reason=(p.get()>>8)&255;
        assert(io.acks==unsigned(i==0 || i==2 || i==7 || i==8));
        if (i==0 || i==7) {
            assert(state==PonProbe::Hit && !reason && io.reg[0x18]==2 && !io.pic);
            assert((p.get()>>16)==(i==0?127u:255u));
        } else {
            assert(state==PonProbe::Failed && !p.request(2));
            if (i==2 || i==6) assert(reason==PonProbe::PicStuck && io.waits==beforeStop+3);
            else if (i==3) assert(reason==PonProbe::Sibling && io.pic==129);
            else if (i==8) assert(reason==PonProbe::Clear);
            else assert(reason==PonProbe::AckRejected);
        }
    }
    { Fake io; PonProbe p; io.pic=128; assert(p.request(1)); p.step(io,false);
      assert(!io.acks && !io.writes && io.pic==128); }
    // Only a full clean event allows another preflight. Held keys abort it.
    for (unsigned i=0;i<3;i++) {
        Fake io; PonProbe p; arm(p,io);
        io.slow=i==1; io.reg[0x18]|=128; io.pic=128;
        p.step(io,true);
        assert(!p.request(2) && p.request(1));
        p.step(io,i==2);
        if (i==2) assert((p.get()&255)==PonProbe::Failed && io.writes==5);
        else {
            assert(p.request(2)); p.step(io,false);
            io.reg[0x18]|=128; io.pic=128; p.step(io,true);
            assert((p.get()&255)==PonProbe::Hit && io.acks==2 && io.closed==4);
        }
    }
    for (unsigned i=0;i<256;i++) {
        PonProbe p; p.publish(PonProbe::Hit,0,i,0);
        assert(p.request(1)==(i==127 || i==255));
    }
    // The CI67 failure: the latch drops on mask but PIC bit 7 remains.
    for (unsigned before : {0u,128u,129u}) for (unsigned after : {0u,128u,129u}) {
        Fake io; PonProbe p; arm(p,io);
        io.hideOnMask=true; io.reg[0x18]|=128; io.pic=before; io.onMask=after;
        p.step(io,true);
        const bool valid=before==128 && after==128;
        assert(io.acks==unsigned(valid) && io.writes==(valid?5u:4u));
        assert(io.closed==2 && io.reg[0x15]==1 && io.reg[0x18]==2);
        if (valid) assert(p.get()==(PonProbe::Hit|(127u<<16)) && !io.pic);
        else if (after) assert((p.get()&255)==PonProbe::Failed && io.pic==after);
        else assert((p.get()&255)==PonProbe::Hit);
    }
    for (unsigned i=0;i<4;i++) {
        Fake io; PonProbe p; arm(p,io); io.hideOnMask=true;
        io.reg[0x18]|=128; io.pic=128;
        io.deny=i==0; io.blocked=i==1; io.changed=i==2;
        if (i==3) io.failRead=io.reads+1;
        p.step(io,true);
        assert(!io.acks && io.writes==4 && (p.get()&255)==PonProbe::Failed);
    }
    puts("PASS disappearing latch, double PIC witness and refusal cases");
    puts("PASS masked PIC ack ordering, races, siblings, timeout, stale and delayed events");
    puts("PASS PON preflight, W1C bit isolation, failures, press, missed polling and timeout");
}