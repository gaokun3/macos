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
