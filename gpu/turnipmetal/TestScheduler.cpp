// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Scheduler.h"
#include <cassert>
#include <cstdio>
#include <future>

struct Native {
    std::atomic<unsigned> issued{},allow{},peak{},finished{};
    unsigned failOn=0;
    std::atomic<uint64_t> collected{};
    IOReturn submit(gktm::Packet &p,unsigned inflight) {
        assert(inflight<2 && p.bytes==16 && p.payload[0]==0x47);
        p.fence=++issued;
        peak=std::max(peak.load(),inflight+1);
        return KERN_SUCCESS;
    }
    bool waitFence(const gktm::Packet &p) {
        while(allow<p.fence)std::this_thread::yield();
        assert(p.fence==++finished);
        return p.fence!=failOn;
    }
    bool collect(uint64_t first){collected=first;return true;}
};

int main() {
    using namespace gktm;
    for(unsigned fault:{0,2}){
        std::mutex mutex;
        GpuPage page{};
        Timelines api{page};
        Native dev{};
        dev.failOn=fault;
        Scheduler engine(mutex,api,dev);
        std::unique_lock guard(mutex);
        uint32_t x,y,z;
        auto a=api.make(true,0,x),b=api.make(true,0,y),e=api.make(false,0,z);
        GpuSubmitted out{};
        uint8_t data[16]={0x47};
        auto issue=[&](uint64_t q,unsigned waits=0,unsigned signals=0,bool empty=false) {
            GpuPoint p{e,1};
            GpuSubmit h{q,uint16_t(!empty),0,uint16_t(waits),uint16_t(signals)};
            assert(engine.enqueue(guard,h,&p,empty?0:5,data,empty?0:sizeof data,0,out,false)==0);
            return out.value;
        };
        auto wait=[&](auto test) {
            assert(api.wake.wait_for(guard,std::chrono::seconds(3),test));
        };
        assert(engine.canDrain(a) && engine.canDrain(b) && !engine.canDrain(e));
        assert(issue(a,1)==1 && !dev.issued);
        assert(!engine.canDrain(a) && engine.canDrain(b));
        assert(issue(b,0,1)==1 && dev.issued==2 && dev.peak==2);
        assert(engine.canDrain(a) && engine.canDrain(b));
        assert(!api.value(x) && !api.value(y) && !api.value(z));
        assert(issue(a,0,0,true)==2);
        assert(issue(a)==3 && issue(a)==4);
        assert(engine.close(e) && api.find(e)>=0);
        assert(!engine.close(e));
        dev.allow=1;
        wait([&]{return api.value(y)==1;});
        assert(!api.value(x) && api.value(z)==1 && dev.collected==1);
        dev.allow=5;
        wait([&]{return page.lost || !engine.busy();});
        if(fault){
            assert(page.lost && api.value(x)==0 && engine.busy());
        } else {
            assert(api.value(x)==4 && api.find(e)<0 && !page.lost && dev.finished==4);
            assert(dev.collected==engine.newest()+1);
            assert(engine.close(a) && engine.close(b));
            assert(!api.busy());
        }
    }
    puts("PASS upstream Scheduler: delayed dependencies, two slots, CPU markers, ordered retirement, deferred close, lost fence");
}
