// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunWifiD3.h"
#include <cassert>
#include <initializer_list>
using namespace GaokunWifiD3;
struct Fake {
    unsigned regs[64]{}, reads=0, writes=0, delays=0, fault=0;
    bool valid=true, refuse=false, lose=false, stuck=false;
    Fake() {
        regs[0]=0x110317cb;
        regs[1]=6;
        regs[2]=0x02800001;
        regs[4]=0x30300004;
        regs[0x40/4]=0xc8035001;
        regs[0x44/4]=8;
        regs[0x50/4]=0x00807005;
        regs[0x54/4]=0xa0000000;
        regs[0x70/4]=0x0002b010;
    }
    bool route() const { return valid; }
    unsigned read(unsigned off) {
        assert(delays==writes && !(off&3) && off<256);
        return ++reads==fault ? UINT32_MAX : regs[off/4];
    }
    void power(unsigned state) {
        assert(writes==delays && writes<2);
        assert(state==(writes ? 0u : 3u));
        ++writes;
        if (state && refuse) return;
        if (!state && stuck) return;
        regs[0x44/4]=8|state;
        if (!state && lose) regs[4]+=0x100000;
    }
    void settle() { assert(writes==delays+1); ++delays; }
};
Result trial(Fake &b) {
    Transaction tx;
    tx.stop(b);
    return tx.start(b);
}
int main() {
    Transaction tx;
    Fake test;
    assert(tx.start(test)==Idle && !test.writes);
    assert(tx.stop(test)==Held && test.writes==1);
    assert(tx.stop(test)==Held && test.writes==1);
    test.valid=false;
    assert(tx.start(test)==UpUnknown && test.writes==1);
    test.valid=true;
    assert(tx.start(test)==UpUnknown && test.writes==1);
    Transaction tx2;
    Fake stale;
    assert(tx2.stop(stale)==Held);
    stale.regs[0x44/4]=8;
    assert(tx2.start(stale)==UpUnknown && stale.writes==1);
    Transaction repeated;
    for (unsigned i=0;i<3;++i) {
        Fake radio;
        assert(repeated.stop(radio)==Held && radio.writes==1);
        assert(repeated.start(radio)==Returned && radio.writes==2);
        assert(repeated.start(radio)==Returned && radio.writes==2);
    }
    Fake a;
    assert(trial(a)==Returned && a.writes==2 && a.delays==2);
    for (unsigned i=1;i<=a.reads;++i) {
        Fake b;
        b.fault=i;
        assert(trial(b)!=Returned);
        assert(b.writes==b.delays);
    }
    for (unsigned bit : {1,2,4,8,0x100,0x8000,0x10000}) {
        Fake b;
        b.regs[0x44/4]^=bit;
        assert(trial(b)==Power && !b.writes);
    }
    Fake b;
    b.regs[0x50/4]=0x7005;
    b.regs[0x5c/4]=UINT32_MAX;
    assert(trial(b)==Returned32 && b.writes==2 && b.delays==2);
    b=Fake{};
    b.regs[0x54/4]=0x90000000;
    assert(trial(b)==BadTarget && !b.writes);
    b=Fake{};
    b.valid=false;
    assert(trial(b)==Route && !b.writes);
    b=Fake{};
    b.regs[0]=0x1001126f;
    assert(trial(b)==Identity && !b.writes);
    b=Fake{};
    b.regs[0x50/4]|=0x10000;
    assert(trial(b)==Interrupt && !b.writes);
    b=Fake{};
    b.regs[0x78/4]|=0x200000;
    assert(trial(b)==Pending && !b.writes);
    b=Fake{};
    b.refuse=true;
    assert(trial(b)==Refused && b.writes==1);
    b=Fake{};
    b.stuck=true;
    assert(trial(b)==UpUnknown && b.writes==2);
    b=Fake{};
    b.lose=true;
    assert(trial(b)==LostConfig && b.writes==2);
}
