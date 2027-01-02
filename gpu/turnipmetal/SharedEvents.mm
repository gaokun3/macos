// SPDX-License-Identifier: BSD-2-Clause-Patent
// The port is supplied by the API's own _MTLSharedEvent, never looked up by name.
#import <Metal/Metal.h>
#import "MetalSPI.h"
#include <unordered_map>
namespace {
std::unordered_map<uint64_t,id<MTLSharedEvent>> events;
}
bool gktmOpenEvent(uint64_t handle, mach_port_t port) {
    if (!MACH_PORT_VALID(port) || mach_port_mod_refs(mach_task_self(),port,MACH_PORT_RIGHT_SEND,1)!=KERN_SUCCESS)
        return false;
    // The framework initializer consumes its own send right.
    auto shared=[[_MTLSharedEvent alloc] initWithMachPort:port];
    if (!shared) return false;
    events.emplace(handle,shared);
    return true;
}
void gktmCloseEvent(uint64_t handle) {events.erase(handle);}
uint64_t gktmEventValue(uint64_t handle) {
    auto i=events.find(handle);
    return i==events.end()?0:i->second.signaledValue;
}
void gktmPublish(uint64_t handle,uint64_t value) {
    auto i=events.find(handle);
    if (i!=events.end() && i->second.signaledValue<value)i->second.signaledValue=value;
}

// Same external-update boundaries as the NativeMetal compositor on 26C91.
// Hook only in WindowServer. Missing or unexpected methods leave handoff off.
#import <objc/runtime.h>
#include <atomic>
#include <mach/mach_time.h>
namespace {
std::atomic<uint64_t> activeUpdate{};
}
uint64_t gktmUpdate(){return activeUpdate.load(std::memory_order_acquire);}
void gktmObserveDisplay(){
    if(strcmp(getprogname(),"WindowServer"))return;
    static dispatch_once_t once;
    dispatch_once(&once,^{
        Class display=objc_getClass("CAWindowServerDisplay");
        if(!display)return;
        SEL first=sel_registerName("beginExternalUpdate:usingSoftwareRenderer:");
        SEL last=sel_registerName("finishExternalUpdate:withFlags:debugInfo:");
        Method begin=class_getInstanceMethod(display,first),end=class_getInstanceMethod(display,last);
        if(!begin || !end || method_getNumberOfArguments(begin)!=4 || method_getNumberOfArguments(end)!=5)return;
        using Begin=uint64_t(*)(id,SEL,void *,uint64_t);
        using End=BOOL(*)(id,SEL,void *,uint32_t,uint64_t);
        Begin start=reinterpret_cast<Begin>(method_getImplementation(begin));
        End finish=reinterpret_cast<End>(method_getImplementation(end));
        if(!start || !finish)return;
        method_setImplementation(end,imp_implementationWithBlock(^BOOL(id receiver,void *update,uint32_t flags,uint64_t info){
            activeUpdate.store(0,std::memory_order_release);
            return finish(receiver,last,update,flags,info);
        }));
        method_setImplementation(begin,imp_implementationWithBlock(^uint64_t(id receiver,void *update,uint64_t software){
            activeUpdate.store(software?0:clock_gettime_nsec_np(CLOCK_UPTIME_RAW),std::memory_order_release);
            return start(receiver,first,update,software);
        }));
    });
}
