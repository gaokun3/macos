// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "gpu_abi.h"
#include <IOKit/IOKitLib.h>
#include <array>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cstring>
#include <mach/mach_time.h>

// Per-connection timelines, protected by the same lock as the physical queue.
// The completion worker can sleep before a submit, so waits must drop that lock.
#ifdef GKTM_EVENTS
bool gktmOpenEvent(uint64_t,mach_port_t);
void gktmCloseEvent(uint64_t);
uint64_t gktmEventValue(uint64_t);
void gktmPublish(uint64_t,uint64_t);
#endif

namespace gktm {
struct Timelines {
    static constexpr unsigned count=GpuPageSlots/2;
    static constexpr uint64_t tag=1ULL<<63;
    struct Entry {uint64_t handle=0;bool queue=false;bool shared=false;};
    std::array<Entry,count> entries{};
    std::condition_variable wake;
    uint64_t serial=0;
    GpuPage &status;
    explicit Timelines(GpuPage &s):status(s) {}
    int find(uint64_t h) const {
        if (!(h&tag)) return -1;
        unsigned i=unsigned(h&0xffff);
        return i<count && entries[i].handle==h ? int(2*i) : -1;
    }
    bool isQueue(uint64_t h) const {
        int slot=find(h);
        return slot>=0 && entries[slot/2].queue;
    }
    uint64_t value(int slot) const {return __atomic_load_n(&status.slots[slot],__ATOMIC_ACQUIRE);}
    void publish(int slot,uint64_t v) {
        __atomic_store_n(&status.slots[slot],v,__ATOMIC_RELEASE);
        wake.notify_all();
    }
    uint64_t make(bool queue,uint64_t initial,uint32_t &slot) {
        if (serial >= (tag>>16)-1) return 0;
        for (unsigned i=0;i<count;i++) if (!entries[i].handle) {
            slot=i*2;
            auto h=tag|(++serial<<16)|i;
            entries[i]={h,queue};
            publish(slot,initial);publish(slot+1,0);
            return h;
        }
        return 0;
    }
    bool close(uint64_t h) {
        const int slot=find(h);
        if (slot<0)return false;
#ifdef GKTM_EVENTS
        if(entries[slot/2].shared)gktmCloseEvent(h);
#endif
        entries[slot/2]={};wake.notify_all();return true;
    }
    bool busy() const {
        for (auto &e:entries) if (e.handle)return true;
        return false;
    }
    enum Result { Invalid, Pending, Ready };
    Result ready(const GpuPoint *points,unsigned n,bool any) {
        unsigned good=0;
        for (unsigned i=0;i<n;++i) {
            int slot=find(points[i].handle);
            if(slot<0)return Invalid;
#ifdef GKTM_EVENTS
            if(entries[slot/2].shared) {
                auto v=gktmEventValue(points[i].handle);
                if (v>value(slot))publish(slot,v);
            }
#endif
            good+=value(slot)>=points[i].value;
        }
        return (any?good>0:good==n)?Ready:Pending;
    }
    bool signal(GpuPoint p) {
        const int slot=find(p.handle);
        if (slot<0 || entries[slot/2].queue)return false;
#ifdef GKTM_EVENTS
        if(entries[slot/2].shared)gktmPublish(p.handle,p.value);
#endif
        if (value(slot)<p.value)publish(slot,p.value);
        return true;
    }
    kern_return_t wait(std::unique_lock<std::mutex> &lock,const void *data,size_t n) {
        if (!data || n<sizeof(GpuWait) || n>GpuMaxInput) return kIOReturnBadArgument;
        GpuWait h{};
        std::memcpy(&h,data,sizeof h);
        if (!h.count || (h.flags&~GpuWaitAny) || n!=sizeof h+size_t(h.count)*sizeof(GpuPoint))
            return kIOReturnBadArgument;
        GpuPoint points[GpuMaxInput/sizeof(GpuPoint)]{};
        std::memcpy(points,static_cast<const char*>(data)+sizeof h,n-sizeof h);
        bool external=false;
        for(unsigned i=0;i<h.count;i++) {
            int slot=find(points[i].handle);
            if(slot>=0 && entries[slot/2].shared)external=true;
        }
        for (;;) {
            if (__atomic_load_n(&status.lost,__ATOMIC_ACQUIRE))return kIOReturnAborted;
            auto state=ready(points,h.count,h.flags&GpuWaitAny);
            if(state==Ready)return KERN_SUCCESS;
            if(state==Invalid)return kIOReturnAborted;
            if(h.deadline==UINT64_MAX) {
                if(external)wake.wait_for(lock,std::chrono::milliseconds(1));
                else wake.wait(lock);
                continue;
            }
            uint64_t now=mach_absolute_time();
            if(now>=h.deadline)return kIOReturnTimeout;
            mach_timebase_info_data_t clock{};
            if(mach_timebase_info(&clock)!=KERN_SUCCESS || !clock.denom)return kIOReturnError;
            const auto ns=__uint128_t(h.deadline-now)*clock.numer/clock.denom;
            const unsigned cap=external?1000000u:1000000000u;
            wake.wait_for(lock,std::chrono::nanoseconds(uint64_t(ns>cap?cap:ns)));
        }
    }
};
}
