// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Timeline.h"
#include <thread>
#include <cassert>
#include <cstdio>

int main() {
    GpuPage page{};
    gktm::Timelines t(page);
    std::mutex mutex;
    std::unique_lock lock(mutex);
    uint32_t slot{}, alarm{};
    const auto q=t.make(true,0,slot);
    const auto e=t.make(false,0,alarm);
    assert(t.isQueue(q) && !t.isQueue(e) && slot!=alarm && t.busy());
    struct {GpuWait header;GpuPoint points[2];} msg={{0,2,GpuWaitAny},{{q,1},{e,2}}};
    assert(!t.signal({q,1}));
    assert(t.wait(lock,&msg,sizeof msg)==kIOReturnTimeout);
    assert(t.wait(lock,&msg,sizeof msg-1)==kIOReturnBadArgument);
    msg.header.deadline=UINT64_MAX;
    std::thread signal([&]{std::lock_guard g(mutex);assert(t.signal({e,2}));});
    assert(t.wait(lock,&msg,sizeof msg)==KERN_SUCCESS);
    signal.join();
    msg.header.flags=0;msg.header.deadline=0;
    assert(t.wait(lock,&msg,sizeof msg)==kIOReturnTimeout);
    t.publish(slot,1);
    assert(t.wait(lock,&msg,sizeof msg)==KERN_SUCCESS);
    assert(t.signal({e,1}) && t.value(alarm)==2);
    assert(t.close(e) && !t.close(e));
    const auto e2=t.make(false,0,alarm);
    assert(e2!=e && !t.signal({e,4}) && t.value(alarm)==0);
    assert(t.wait(lock,&msg,sizeof msg)==kIOReturnAborted);
    assert(t.close(e2) && t.close(q) && !t.busy());
    std::puts("PASS event ordering, wait-any/all, deadline, stale slot rejection");
}
