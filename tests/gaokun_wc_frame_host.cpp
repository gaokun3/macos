// SPDX-License-Identifier: MIT
// clang++ -std=c++17 tests/gaokun_wc_frame_host.cpp -o /tmp/gk-wc
#include <cassert>
#include "../gpu/native/GaokunCache.h"

namespace {
constexpr uint64_t frame = gkproof::bytes;
constexpr uint64_t handle = 73;
constexpr uint64_t other = 82;
const int vm = 1;
const int foreign = 2;
struct Memory {
    unsigned pins = 3;
    unsigned deviceReferences() const {return pins;}
    uint64_t bytes() const {return frame;}
    bool imported() const {return true;}
    bool readOnly() const {return false;}
    bool quarantined() const {return false;}
    bool writeCombined() const {return false;}
    struct Span {uint64_t offset,physical,bytes;};
    Span span = {0,0x10000000,frame};
    unsigned spanCount() const {return 1;}
    const Span *spans() const {return &span;}
};
struct Mapping {
    Memory *memory;
    uint64_t handle, iova = gkproof::frameBase;
    unsigned jobs = 2, shareability = 2, permissions = 3, mapped_spans = 1, spans = 1;
    bool coherent = false, writeback = false;
};
} // namespace

bool gkcache::rotationReads(const void *owner, uint64_t source) {
    return owner==&vm && source==handle;
}

static void testAliasRetirement() {
    Memory memory;
    Mapping live[] = {{&memory, 1}, {&memory, 2}, {&memory, 3}, {&memory, 4}};
    // Slots 1 and 2 alias slot 0. Slot 3 has no provable owner.
    uint32_t blockers[] = {0, 1, 1, UINT32_MAX};
    unsigned count = 3;
    unsigned probes = 0;
    auto remove = [&](size_t slot) {
        live[slot].memory = nullptr;
        gkcache::retireAliases(blockers, count, slot, live, 4, [&](const Mapping &m) {
            ++probes;
            // After 0 retires, 1 and 2 still overlap each other.
            if (m.handle == 2) return live[2].memory ? 3u : 0u;
            assert(m.handle == 3);
            return live[1].memory ? 2u : 0u;
        });
    };
    remove(0);
    assert(probes == 2 && count == 3 && blockers[1] == 3 && blockers[2] == 2);
    assert(blockers[3] == UINT32_MAX);
    // Reusing the old peer slot must not inherit a dependency.
    live[0] = {&memory, 5};
    remove(0);
    assert(probes == 2 && count == 3);
    remove(2);
    assert(probes == 3 && count == 1 && !blockers[1] && !blockers[2]);
    remove(3);
    assert(!count && !blockers[3] && probes == 3);

    // An isolated pair must stop blocking in either unmap order.
    for (size_t first = 0; first < 2; ++first) {
        live[0] = {&memory, 1};
        live[1] = {&memory, 2};
        blockers[1] = 1;
        count = 1;
        probes = 0;
        remove(first);
        assert(!count && !blockers[1] && probes == (first == 0));
        remove(1 - first);
        assert(!count && probes == (first == 0));
    }
}

int main() {
    testAliasRetirement();
    using namespace gkcache;
    Counters c{}, audit{};
    c.mode=scoped;
    c.wcFrames=2;
    c.flex=1;
    c.liveInputBytes=frame;
    struct Job {bool active,scoped;};
    Job jobs[] = {{true,true},{false,false}};
    assert(!c.idleEnabled() && knownOwners(c,jobs));
    jobs[1].active=true;
    assert(!knownOwners(c,jobs));
    jobs[1].active=false;
    Memory memory;
    Mapping m{&memory,handle};
    unsigned badPage=0;
    auto wc=[&](const Memory *mem) {
        return wcPages(mem,0,0,2,1,[&](uint64_t page){return page==badPage?1u:2u;},audit);
    };
    auto skip=[&](const void *owner,const uint64_t *ref,bool publish=true,bool known=true) {
        return skipFrame(c,m,ref,1,publish,true,wc,known,owner);
    };
    assert(skip(&vm,&handle,true,knownOwners(c,jobs)));
    assert(c.armIdle(true));
    assert(!skip(&vm,&other));
    assert(!skip(&foreign,&handle));
    assert(!skip(nullptr,&handle));
    assert(!skip(&vm,&handle,true,false));
    assert(!skip(&vm,&handle,false));
    m.handle=other;
    assert(!skip(&vm,&other));
    m.handle=handle;
    for (unsigned jobs=1;jobs<=3;++jobs) {
        for (unsigned pins=1;pins<=4;++pins) {
            m.jobs=jobs;
            memory.pins=pins;
            assert(skip(&vm,&handle)==((jobs==1 && pins==2) || (jobs==2 && pins==3)));
        }
    }
    m.jobs=2;
    memory.pins=3;
    for (unsigned i=0;i<frame/16384;++i) {
        badPage=unsigned(memory.span.physical>>14)+i;
        assert(!skip(&vm,&handle));
    }
    badPage=0;
    m.mapped_spans=0;
    assert(!skip(&vm,&handle));
    m.mapped_spans=1;
    m.writeback=true;
    assert(!skip(&vm,&handle));
    m.writeback=false;
    assert(!skipFrame(c,m,&handle,1,true,false,wc,true,&vm));
    assert(c.read(WcRotation)==2 && c.read(WcAttr)==frame/16384);
    m.jobs=0;
    memory.pins=1;
    assert(skip(nullptr,&handle,false));
    assert(c.read(WcRetire)==1);

    // Accounted overlap cases: unused frame held by rotation, retiring frame
    // held by rotation, pipelined scoped job pins, and stacked job + rotation.
    auto skipPins=[&](const void *owner,const uint64_t *ref,bool publish,bool known,unsigned otherPins) {
        return skipFrame(c,m,ref,1,publish,true,wc,known,owner,otherPins);
    };
    // 1) publish=true, unused (ref=&other), held by rotation (jobs=1, pins=2)
    m.jobs=1; memory.pins=2;
    assert(skipPins(&vm,&other,true,true,0));
    assert(!skipPins(&foreign,&other,true,true,0));
    assert(!skipPins(&vm,&other,true,false,0));
    // 2) publish=false (retire), held by rotation (jobs=1, pins=2)
    assert(skipPins(&vm,&handle,false,true,0));
    assert(!skipPins(nullptr,&handle,false,true,0));
    // 3) publish=false (retire) on non-rotating handle held by pipelined scoped job
    m.handle=other;
    m.jobs=1; memory.pins=2;
    assert(skipPins(&vm,&handle,false,true,1));
    assert(!skipPins(&vm,&handle,false,true,0)); // unaccounted pin must fail
    assert(!skipPins(&vm,&handle,false,true,2)); // pin count mismatch must fail
    assert(!skipPins(&vm,&handle,false,false,1)); // unscoped active job must fail
    // 4) publish=true, unused on non-rotating handle held by 2 active scoped jobs
    m.jobs=2; memory.pins=3;
    assert(skipPins(&vm,&handle,true,true,2));
    assert(!skipPins(&vm,&handle,true,true,1));
    // 5) publish=true, same handle + rotation + 1 prior scoped job (jobs=3, pins=4)
    m.handle=handle;
    m.jobs=3; memory.pins=4;
    assert(skipPins(&vm,&handle,true,true,1));
    // Any single WB page must still reject overlapped skip (WcAttr).
    badPage=unsigned(memory.span.physical>>14)+17;
    assert(!skipPins(&vm,&handle,true,true,1));
    badPage=0;
    // Extra foreign deviceReference must still reject (WcHeld).
    memory.pins=5;
    assert(!skipPins(&vm,&handle,true,true,1));

    // Verify countVmJobPins & countJobPins with active/retiring/per-VM filtering.
    struct VmJob {
        bool active=false, scoped=false;
        const void *vm=nullptr;
        size_t count=0;
        uint64_t handles[4]{};
    };
    VmJob vmJobs[4]{};
    vmJobs[0]={true,true,&vm,2,{handle,other}};
    vmJobs[1]={true,true,&vm,1,{other}};
    vmJobs[2]={true,true,&foreign,1,{handle}};
    vmJobs[3]={true,false,&vm,1,{handle}}; // unscoped ignored
    assert(countVmJobPins(vmJobs,&vm,handle)==1);
    assert(countVmJobPins(vmJobs,&vm,other)==2);
    assert(countVmJobPins(vmJobs,&vm,other,&vmJobs[0])==1); // exclude retiring job
    assert(countVmJobPins(vmJobs,&foreign,handle)==1);
    assert(countJobPins(vmJobs,handle,&vmJobs[2])==1);
}
