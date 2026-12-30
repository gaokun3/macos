// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <cstdio>
#define GK3_SHARED_APFS 1
#include "GaokunQueueSample.h"
#include "GaokunBootLog.h"

namespace GaokunNvme {
bool sharedMutable(uint64_t,uint64_t,uint64_t) { return false; }
}
using namespace GaokunNvme::Log;
struct IO {
    uint64_t clock=0;
    bool live() const { return clock<200; }
    uint64_t ms() { return clock++; }
    void sync(void *,unsigned) {}
    unsigned sends=0,acks=0;
    void doorbell(unsigned off,unsigned next) {
        assert(next==1);
        if (off==0x1010) ++sends;
        else { assert(off==0x1014); ++acks; }
    }
};
// A new NVMe queue starts at slot zero with phase one. The journal's
// durable record number and the boot-wide telemetry must keep advancing.
struct Ring {
    uint32_t *sq, *cq;
    unsigned sent=0, acked=0;
    bool live() const { return true; }
    uint64_t ms() const { return 0; }
    void sync(void *,unsigned) {}
    void doorbell(unsigned off,unsigned next) {
        if (off==0x1010) {
            assert(sent==acked && next==((sent+1)&15));
            auto cmd=sq+16*(sent&15);
            auto cqe=cq+4*(sent&15);
            assert((cmd[0]&65535)==1 && cmd[12]==((1u<<30)|7));
            cqe[2]=2u<<16;
            cqe[3]=(cmd[0]>>16) | ((1u^((sent>>4)&1))<<16);
            ++sent;
        } else {
            assert(off==0x1014 && sent==acked+1 && next==(sent&15));
            ++acked;
        }
    }
};

static void checkRestart() {
    uint32_t sq[256]{}, cq[64]{};
    Record r{};
    Journal j{100,100,4096,1,0,sq,cq,&r,512};
    unsigned total=UINT32_MAX-20;
    j.submitted=total;
    j.seq=100ull+total;
    uint64_t seq=j.seq;
    assert(j.rebaseEmptyQueue());
    const unsigned rounds[]={1,15,16,17,33,32};
    for (unsigned n:rounds) {
        Ring ring{sq,cq};
        for (unsigned i=0;i<n;++i) {
            assert(j.commit(ring,Hud,0));
            assert(r.boot==100 && r.seq==seq);
            const auto slot=(r.seq-1)%records;
            assert(sq[16*(i&15)+10]==512+8*(1+slot));
            ++seq;
            ++total;
            assert(total==j.submitted);
        }
        assert(valid(r,(r.seq-1)%records) && ring.acked==n);
        // Test harness supplies fresh queue memory, never a live controller.
        assert(!j.rebaseEmptyQueue());
        memset(sq,0,sizeof(sq));
        assert(!j.rebaseEmptyQueue());
        memset(cq,0,sizeof(cq));
        assert(j.rebaseEmptyQueue());
        assert(j.seq==seq && j.boot==100 && j.submitted==total);
    }
}

int main() {
    checkRestart();
    GaokunQueueSample::Trace t{};
    uint64_t a=0,b=0;
    assert(!t.snapshot(a,b));
    t.disk.record(false);
    t.disk.record(true);
    t.log.record(false);
    t.capture();
    t.log.record(true);
    t.capture();
    assert(t.snapshot(a,b) && a==0x100000001ULL && b==1);
    assert(t.log.load()==a);
    for (unsigned i=0;i<8;++i) {
        uint32_t sq[256]{}, cq[64]{};
        Record record{};
        Journal j{1,1,4096,1,0,sq,cq,&record,512};
        IO io{};
        cq[2]=2u<<16;
        cq[3]=0x10001;
        unsigned expected=Journal::None;
        switch(i) {
        case 1: j.file=0;expected=Journal::BadInput;break;
        case 2: io.clock=200;expected=Journal::Budget;break;
        case 3: j.file=UINT64_MAX;expected=Journal::Range;break;
        case 4: cq[3]++;expected=Journal::Identity;break;
        case 5: cq[2]=0;expected=Journal::Identity;break;
        case 6: cq[3]|=1<<17;expected=Journal::Status;break;
        case 7: cq[3]=0;expected=Journal::Timeout;break;
        }
        assert(j.commit(io,Hud,8)==(i==0));
        assert(j.lastFailure==expected && io.acks==(i==0));
        assert(io.sends==(i==0 || i>=4));
        if (i>=4) assert(!j.boot && !j.submitted);
        if (!i) assert(j.submitted==1 && j.seq==2);
        else {
            memset(sq,0,sizeof(sq));
            memset(cq,0,sizeof(cq));
            assert(!j.rebaseEmptyQueue());
        }
    }
    std::puts("PASS queue samples, journal ring restarts and completion faults");
}
