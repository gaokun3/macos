// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "Timeline.h"
#include "NativeAdrenoABI.h"
#include <algorithm>
#include <cstddef>
#include <thread>

// Use upstream's portable locking backend, not its test GPU. The only
// hardware interface here is NativeAdreno on the caller's real connection.
// This header belongs to one translation unit in the bundle.
#define GPU_HOST_TEST
#include "kernel/GpuScheduler.cpp"
#undef GPU_HOST_TEST
inline uint64_t GpuNow() { return mach_absolute_time(); }
// This scheduler never attaches kernel waiters to process-local views.
// All client waits use Timelines::wake after the ordered completion.
inline void GpuWakeup(void *) { std::terminate(); }

namespace gktm {
struct Packet {
    // Upstream GpuJob has a variable-length tail for waits and signals.
    GpuJob job{};
    GpuMoment points[(GpuMaxInput-sizeof(GpuSubmit))/sizeof(GpuPoint)]{};
    uint64_t queue=0,fence=0,frame=0,update=0;
    size_t bytes=0;
    unsigned imports=0;
    uint32_t method=0;
    bool active=false,granted=false;
    alignas(8) uint8_t payload[NativeAdrenoAbiMaxManifestFlexWireBytes]{};
};
static_assert(offsetof(Packet,points)==sizeof(GpuJob));
static_assert(sizeof(NativeAdrenoAbiSubmit)<=sizeof(Packet::payload));

// The owner supplies submit/wait and delayed release. All methods except
// waitFence run under the existing connection lock. No worker retains
// caller pointers, stack IBs or borrowed Metal objects.
template<class Device>
class Scheduler final : private GpuRings {
    static constexpr unsigned capacity=16,depth=GpuScheduler::RingDepth;
    static_assert(depth==2);
    struct State {
        GpuTimeline time{};
        uint64_t handle=0;
        unsigned refs=0;
        bool closing=false;
    };
    std::mutex &lock;
    Timelines &api;
    Device &device;
    GpuScheduler core{};
    GpuConnection owner{};
    GpuTimes times{};
    State states[Timelines::count]{};
    Packet packets[capacity]{};
    Packet *submitted[depth]{};
    unsigned count=0,heads=0;
    uint32_t next=0,retired=0;
    uint64_t serial=0;
    bool stopping=false;
    std::thread worker;
    using Guard=std::unique_lock<std::mutex>;

    State *state(uint64_t h) {
        int k=api.find(h);
        if(k<0)return nullptr;
        auto &s=states[k/2];
        if(s.handle!=h) {
            s=State{};
            s.handle=h;
            s.time.advance(api.value(k));
        }
        return s.closing?nullptr:&s;
    }
    void refresh(State &s) {
        int slot=api.find(s.handle);
        GpuPoint point{s.handle,0};
        if(slot>=0 && api.ready(&point,1,false)==Timelines::Ready)
            s.time.advance(api.value(slot));
    }
    static State &from(GpuTimeline *t) {
        static_assert(std::is_standard_layout_v<State>);
        return *reinterpret_cast<State*>(t);
    }
    void release(State &s) {
        if(!--s.refs && s.closing)api.close(s.handle);
    }
    bool lost() const {return __atomic_load_n(&api.status.lost,__ATOMIC_ACQUIRE)!=0;}
    void fail() {
        core.halt(true);
        __atomic_store_n(&api.status.lost,1u,__ATOMIC_RELEASE);
        api.wake.notify_all();
    }

    // One actual native ring per connection. Job placement and relative
    // sequence numbers are local. Only the 64-bit NativeAdreno fence can
    // advance a hardware job. Never advertise synthetic preemption.
    IOReturn submit(unsigned lane,uint32_t context,const GpuIb *,unsigned,uint32_t *seq) override {
        if(lane!=1 || context>=capacity || heads>=depth)return kIOReturnError;
        auto &p=packets[context];
        if(!p.active || p.fence)return kIOReturnError;
        if(p.method) {
            auto rc=device.submit(p,heads);
            if(rc==kIOReturnBusy && !heads)return kIOReturnNotReady;
            if(rc || !p.fence)return rc ? rc : kIOReturnError;
        }
        submitted[heads++]=&p;
        *seq=++next;
        return kIOReturnSuccess;
    }
    uint32_t completed(unsigned i) const override {return i==1?retired:0;}
    unsigned current() const override {return 1;}
    void look() override {}
    void enter(unsigned,uint64_t) override {}
    uint64_t used(unsigned) const override {return 0;}
    void stop() override {}
    GpuTimes &switches() override {return times;}

    void place() {
        if(!core.pending() || lost())return;
        core.eachPending([&](GpuJob *j) {
            for(unsigned i=0;i<j->waits;i++)refresh(from(j->wait()[i].timeline));
        });
        bool placed=false,ended=false;
        if(core.place(&placed,&ended)!=kIOReturnSuccess)fail();
        if(placed)api.wake.notify_all();
    }
    void retire(Packet &p) {
        retired=p.job.seq;
        if(heads==2)submitted[0]=submitted[1];
        submitted[--heads]=nullptr;
        if(!core.complete() || core.takeDone()!=&p.job || p.job.next!=nullptr) {
            fail();return;
        }
        for(unsigned i=0;i<p.job.signals;i++) {
            auto &point=p.job.signal()[i];
            auto &event=from(point.timeline);
            if(!api.signal({event.handle,point.value})){fail();return;}
        }
        // Publish only after cache acquisition and event delivery.
        api.publish(api.find(p.queue),p.job.value);
        release(from(p.job.queue));
        for(unsigned i=0;i<p.job.waits+p.job.signals;i++)release(from(p.points[i].timeline));
        p.active=false;
        --count;
        uint64_t oldest=serial+1;
        for(const auto &other:packets)if(other.active)oldest=std::min(oldest,other.job.serial);
        if(!device.collect(oldest))fail();
        api.wake.notify_all();
    }
    void run() {
        Guard guard(lock);
        while(!stopping && !lost()) {
            place();
            if(lost())break;
            if(!heads) {
                // A shared event can advance in another process.
                if(count)api.wake.wait_for(guard,std::chrono::milliseconds(1));
                else api.wake.wait(guard);
                continue;
            }
            auto &p=*submitted[0];
            if(p.method) {
                guard.unlock();
                bool ok=device.waitFence(p);
                guard.lock();
                if(!ok){fail();break;}
                if(lost())break;
            }
            retire(p);
        }
    }
public:
    Scheduler(std::mutex &m,Timelines &t,Device &d):lock(m),api(t),device(d) {}
    Scheduler(const Scheduler &)=delete;
    ~Scheduler() {
        if(worker.joinable()) {
            {Guard guard(lock);stopping=true;api.wake.notify_all();}
            worker.join();
        }
    }
    // Drop the connection lock *before* looking up the first IB/BO.
    // Its VA, handle and the queue are all revalidated after admission.
    bool room(Guard &guard) {
        if(count==capacity && heads)
            api.wake.wait(guard,[&]{return count<capacity || !heads || lost() || stopping;});
        return !lost() && !stopping && count<capacity;
    }
    // A conservative chunk wait must not stall the committing thread
    // behind an earlier same-queue dependency still waiting in software.
    bool canDrain(uint64_t handle) {
        auto *q=state(handle);
        if(!q || !api.isQueue(handle))return false;
        bool ready=true;
        core.eachPending([&](GpuJob *j){if(j->queue==&q->time)ready=false;});
        return ready;
    }
    bool busy() const {return count!=0;}
    uint64_t newest() const {return serial;}
    bool close(uint64_t h) {
        auto *s=state(h);
        if(!s)return false;
        if(!s->refs)return api.close(h);
        s->closing=true;
        return true;
    }
    // Packet contents are copied before returning. Queues with pending
    // dependency waits never block independent queues from making progress.
    kern_return_t enqueue(Guard &guard,const GpuSubmit &h,const GpuPoint *points,
                          uint32_t method,const void *payload,size_t bytes,uint64_t frame,
                          GpuSubmitted &out,bool synchronousWrites,uint64_t update=0) {
        out={};
        unsigned total=unsigned(h.waits)+h.signals;
        if(total>std::size(packets[0].points) || (total && !points) ||
           bytes>sizeof(Packet::payload) || (bytes && !payload) || (!!method!=!!bytes) ||
           (!!method!=!!h.ibs))return kIOReturnBadArgument;
        if(!worker.joinable()){
            if(!core.init(this))return kIOReturnNoResources;
            try {worker=std::thread(&Scheduler::run,this);}
            catch(...) {return kIOReturnNoResources;}
        }
        if(stopping || lost())return kIOReturnAborted;
        if(count==capacity)return kIOReturnNoResources;
        auto *queue=state(h.queue);
        if(!queue || !api.isQueue(h.queue) || queue->time.submitted==UINT64_MAX ||
           serial>=UINT64_MAX-1)return kIOReturnBadArgument;
        unsigned index=0;
        while(index<capacity && packets[index].active)++index;
        if(index==capacity)return kIOReturnNoResources;
        auto &p=packets[index];
        p.job=GpuJob{};
        for(unsigned i=0;i<total;i++){
            auto *s=state(points[i].handle);
            if(!s || (i>=h.waits && api.isQueue(points[i].handle)))return kIOReturnBadArgument;
            p.points[i]={&s->time,points[i].value};
        }
        for(unsigned i=0;i<total;i++)++from(p.points[i].timeline).refs;
        ++queue->refs;
        p.method=method;p.bytes=bytes;p.queue=h.queue;p.fence=0;p.frame=frame;p.update=update;
        p.imports=h.surfaces;p.active=true;p.granted=false;
        if(bytes)std::memcpy(p.payload,payload,bytes);
        p.job.context=index;p.job.owner=&owner;p.job.queue=&queue->time;
        p.job.value=++queue->time.submitted;
        p.job.serial=++serial;
        p.job.waits=h.waits;p.job.signals=h.signals;
        // The native payload holds the validated IBs. No pointer into
        // the original submit request survives the call.
        ++count;
        core.add(&p.job);
        const auto expected=p.job.serial,value=p.job.value;
        place();
        api.wake.notify_all();
        if(synchronousWrites && !p.granted) {
            if(!api.wake.wait_for(guard,std::chrono::seconds(2),
                [&]{return !p.active || expected!=p.job.serial || lost() || stopping;}))fail();
        }
        if(lost() || stopping)return kIOReturnIOError;
        out.value=value;
        return KERN_SUCCESS;
    }
};
}
