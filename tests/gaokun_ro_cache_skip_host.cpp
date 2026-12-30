// SPDX-License-Identifier: BSD-2-Clause-Patent
// Offline ASan/UBSan host tests for perf/resize-ro-cache-skip:
//   - gkcache::Plan per-access GPU write-bit extraction (0x80000000 / ArmSmmu4KWrite)
//   - Wrap-safe ascending-fence retirement ordering (fenceBefore / fenceAtOrBefore / oldestActiveJob)
//   - Out-of-order wait(J2) on same VM and cross-VM J_app + J_ws (gpu-ttbr=2)
//   - Scoped retirement read-only dc civac skip guarded by gpuWriteJobs == 0
//   - Balanced +1/-1 gpuWriteJobs accounting, submit() transient-failure zero-leak & poison safety
//   - skipFrame() on 32 MiB WC frame (panelUs == 0) never decrements gpuWriteJobs + live-frame unmap guard
//   - Separate sticky aliasTainted protection and gk-ro-unmap-skip=0 rollback
#include "../gpu/native/GaokunCache.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <utility>
#include <vector>

namespace gkcache {
Counters stats{};
Counters wcAudit{};
bool rotationReads(const void *, uint64_t) { return false; }
} // namespace gkcache

namespace {

constexpr uint32_t kReadFlag  = 0x40000000u; // ArmSmmu4KRead  << 30
constexpr uint32_t kWriteFlag = 0x80000000u; // ArmSmmu4KWrite << 30
constexpr size_t   k4MiB      = 4u * 1024u * 1024u;
constexpr size_t   kFrame     = gkproof::bytes; // 32 MiB

void testPlanWriteMaskExtraction() {
    gkcache::Manifest m{};
    m.flags = 3u;
    m.sequence = 1u;
    m.count = 3u;
    m.entries[0] = {10u, 0u, kReadFlag | 1024u};              // READ only (4 MiB)
    m.entries[1] = {11u, 0u, kWriteFlag | 1024u};             // WRITE only (4 MiB)
    m.entries[2] = {12u, 0u, kReadFlag | kWriteFlag | 1024u}; // READ+WRITE (4 MiB)

    gkcache::Plan plan{};
    auto resolve = [](uint64_t userH, uint64_t &mapped, uint64_t &extent, unsigned &allowed) {
        mapped = userH + 100u;
        extent = k4MiB;
        allowed = 3u;
        return true;
    };
    assert(plan.resolve(m, resolve) == gkcache::Complete);
    assert(plan.count == 3u);
    assert(plan.handles[0] == 110u && !plan.isWrite(0));
    assert(plan.handles[1] == 111u && plan.isWrite(1));
    assert(plan.handles[2] == 112u && plan.isWrite(2));
    assert(!plan.isWrite(3));

    // Wide Flex manifest spanning all 3 writeMask words (indices 0..159).
    gkcache::Manifest wide{};
    wide.flags = 3u;
    wide.sequence = 2u;
    wide.count = gkcache::flexLimit;
    for (unsigned i = 0; i < gkcache::flexLimit; ++i) {
        const bool wr = (i == 0u || i == 63u || i == 64u || i == 127u || i == 128u || i == 159u);
        wide.entries[i] = {uint64_t(i + 1u), 0u, (wr ? (kReadFlag | kWriteFlag) : kReadFlag) | 16u};
    }
    assert(plan.resolve(wide, resolve) == gkcache::Complete);
    assert(plan.count == gkcache::flexLimit);
    for (unsigned i = 0; i < gkcache::flexLimit; ++i) {
        const bool expect = (i == 0u || i == 63u || i == 64u || i == 127u || i == 128u || i == 159u);
        assert(plan.isWrite(i) == expect);
    }

    // Re-resolving a smaller read-only manifest clears all prior high writeMask bits.
    gkcache::Manifest smallRo{};
    smallRo.flags = 3u;
    smallRo.sequence = 3u;
    smallRo.count = 1u;
    smallRo.entries[0] = {10u, 0u, kReadFlag | 16u};
    assert(plan.resolve(smallRo, resolve) == gkcache::Complete);
    assert(plan.count == 1u && !plan.isWrite(0));
    for (auto w : plan.writeMask) assert(w == 0ull);
}

void testFenceOrderingAndOldestActiveJob() {
    assert(gkcache::fenceAtOrBefore(100u, 100u));
    assert(gkcache::fenceAtOrBefore(100u, 101u));
    assert(!gkcache::fenceAtOrBefore(101u, 100u));
    assert(gkcache::fenceBefore(100u, 101u));
    assert(!gkcache::fenceBefore(100u, 100u));
    assert(!gkcache::fenceBefore(101u, 100u));

    // Wraparound across 0xffffffff -> 1.
    assert(gkcache::fenceBefore(0xfffffffeu, 0xffffffffu));
    assert(gkcache::fenceBefore(0xffffffffu, 1u));
    assert(gkcache::fenceBefore(0xfffffffeu, 2u));
    assert(!gkcache::fenceAtOrBefore(2u, 0xfffffffeu));
    // Half-range tie has no cycle.
    assert(!gkcache::fenceAtOrBefore(0u, 0x80000000u));
    assert(!gkcache::fenceBefore(0u, 0x80000000u));

    struct MiniJob {
        uint32_t fence = 0;
        bool active = false;
    };
    MiniJob jobs[6]{};
    jobs[0] = {2u, true};
    jobs[1] = {0u, true}; // poisoned job (fence == 0) must be ignored
    jobs[2] = {0xffffffffu, true};
    jobs[3] = {1u, true};
    jobs[4] = {0xfffffffeu, true};
    jobs[5] = {5u, false};

    // Bounded up to fence 1u retires [0xfffffffeu, 0xffffffffu, 1u], leaving 2u active.
    std::vector<uint32_t> order;
    while (auto *j = gkcache::oldestActiveJob(jobs, true, 1u)) {
        order.push_back(j->fence);
        j->active = false;
    }
    assert((order == std::vector<uint32_t>{0xfffffffeu, 0xffffffffu, 1u}));
    assert(jobs[0].active && jobs[0].fence == 2u);
    assert(jobs[1].active && jobs[1].fence == 0u);

    // Unbounded picks remaining valid fence 2u, never loops on poisoned fence 0.
    auto *rem = gkcache::oldestActiveJob(jobs);
    assert(rem == &jobs[0]);
    rem->active = false;
    assert(gkcache::oldestActiveJob(jobs) == nullptr);
}

void testRetireScopeAndReadOnlyPredicates() {
    struct Job {
        bool active = false;
        bool scoped = false;
        const void *vm = nullptr;
        size_t count = 0;
        uint64_t vm_next = 0;
        uint64_t handles[gkcache::flexEntries]{};
        uint64_t writeMask[gkcache::jobWriteWords]{};
    };
    const int vmWs = 1, vmApp = 2;
    Job jobs[4]{};
    jobs[0].active = true;
    jobs[0].scoped = true;
    jobs[0].vm = &vmWs;
    jobs[0].count = 4;
    jobs[0].vm_next = 200u;
    jobs[0].handles[0] = 1u;   // IB
    jobs[0].handles[1] = 100u; // H_ro
    jobs[0].handles[2] = 101u; // H_wr
    jobs[0].handles[3] = 102u; // H_scan (32 MiB)
    gkcache::setJobWrite(jobs[0].writeMask, 2);
    gkcache::setJobWrite(jobs[0].writeMask, 3);

    // Another active scoped job on vmWs + an unscoped job on a DIFFERENT VM (vmApp).
    jobs[1].active = true; jobs[1].scoped = true;  jobs[1].vm = &vmWs;
    jobs[2].active = true; jobs[2].scoped = false; jobs[2].vm = &vmApp;

    assert(gkcache::allVmJobsScoped(jobs, &vmWs, &jobs[0]));
    assert(!gkcache::allVmJobsScoped(jobs, &vmApp, &jobs[0]));

    const auto &j = jobs[0];
    gkcache::RetireScope rs{j.handles, j.writeMask, j.count, j.vm_next, true, true, true};
    assert(!rs.wroteHandle(100u));
    assert(rs.wroteHandle(101u));
    assert(rs.wroteHandle(102u));
    assert(!rs.wroteHandle(199u));

    // Read-only skip allowed ONLY when gpuWriteJobs == 0u.
    assert(gkcache::mayOmitRetireReadOnly(true, true, rs, 100u, k4MiB, kFrame, 0u));
    assert(!gkcache::mayOmitRetireReadOnly(true, true, rs, 100u, k4MiB, kFrame, 1u)); // unretired GPU write blocks skip!
    assert(!gkcache::mayOmitRetireReadOnly(true, true, rs, 199u, k4MiB, kFrame, 1u)); // even if handle absent from this job!
    assert(!gkcache::mayOmitRetireReadOnly(true, true, rs, 101u, k4MiB, kFrame, 0u));
    assert(!gkcache::mayOmitRetireReadOnly(true, true, rs, 102u, kFrame, kFrame, 0u));
    assert(!gkcache::mayOmitRetireReadOnly(true, true, rs, 100u, kFrame, kFrame, 0u));
    assert(!gkcache::mayOmitRetireReadOnly(true, false, rs, 100u, k4MiB, kFrame, 0u));
    assert(!gkcache::mayOmitRetireReadOnly(false, true, rs, 100u, k4MiB, kFrame, 0u));

    // Scoped submit that fell back to unscoped at retirement (rs.scoped == false, rs.jobScoped == true):
    // must NOT omit acquireDeviceWrites, yet wroteHandle() STILL accurately matches only 101 & 102.
    gkcache::RetireScope fallback = rs;
    fallback.scoped = false;
    assert(!gkcache::mayOmitRetireReadOnly(true, true, fallback, 100u, k4MiB, kFrame, 0u));
    assert(!fallback.wroteHandle(100u) && fallback.wroteHandle(101u));

    // Unscoped submit (jobScoped == false, vmNext == 200): wroteHandle matches handle < 200 only.
    gkcache::RetireScope unscoped{nullptr, nullptr, 0, 200u, false, false, false};
    assert(!gkcache::mayOmitRetireReadOnly(true, true, unscoped, 100u, k4MiB, kFrame, 0u));
    assert(unscoped.wroteHandle(100u));
    assert(unscoped.wroteHandle(199u));
    assert(!unscoped.wroteHandle(200u));
    assert(!unscoped.wroteHandle(250u));

    // Unscoped peer job on same VM blocks read-only skip.
    jobs[1].scoped = false;
    assert(!gkcache::allVmJobsScoped(jobs, &vmWs, &jobs[0]));
    gkcache::RetireScope peerUnscoped = rs;
    peerUnscoped.scopedOnlyActive = false;
    assert(!gkcache::mayOmitRetireReadOnly(true, true, peerUnscoped, 100u, k4MiB, kFrame, 0u));

    // Unmap guard: liveInputBytes-sized frames (32 MiB) ALWAYS keep unmap dc civac even if
    // gpuWriteJobs == 0 and panelUs == 0 (wc-frames.patch "Map/unmap are unchanged" contract).
    assert(gkcache::mayOmitUnmapReadOnly(true, true, true, false, true, true, false, 0u, 0u, k4MiB, kFrame));
    assert(!gkcache::mayOmitUnmapReadOnly(true, true, true, false, true, true, false, 0u, 0u, kFrame, kFrame));
    assert(!gkcache::mayOmitUnmapReadOnly(true, true, true, false, true, true, false, 0u, 0u, kFrame + 4096u, kFrame));
    assert(!gkcache::mayOmitUnmapReadOnly(true, true, true, false, true, true, false, 0u, 0u, 0u, kFrame));
}

// Shared physical backing for multi-VM coherency simulation (models PIPT dc civac).
struct PhysSurface {
    size_t bytes = k4MiB;
    bool allWc = false;
    bool cpuCacheStale = false; // true after GPU write until PIPT dc civac runs
    unsigned civacTotal = 0;
};

struct SimMapping {
    bool live = false;
    bool imported = true;
    bool coherent = false;
    bool writable = true;
    bool aliased = false;
    bool aliasTainted = false;
    uint64_t handle = 0;
    size_t bytes = k4MiB;
    uint64_t panelUs = 0;
    unsigned jobs = 0;
    uint32_t gpuWriteJobs = 0;
    unsigned civacRetire = 0;
    unsigned civacUnmap = 0;
    PhysSurface *phys = nullptr;
};

struct SimVm {
    bool roSkip = true;
    bool scopedMode = true;
    bool wcSkipFrameEnabled = false;
    uint64_t nextHandle = 100u;
    std::vector<SimMapping> maps;

    size_t map(size_t bytes, PhysSurface *phys = nullptr, bool imported = true,
               bool aliased = false, uint64_t panelUs = 0) {
        SimMapping m{};
        m.live = true;
        m.imported = imported;
        m.writable = true;
        m.aliased = aliased;
        m.aliasTainted = aliased;
        m.handle = nextHandle++;
        m.bytes = bytes;
        m.panelUs = panelUs;
        m.phys = phys;
        if (aliased) {
            for (auto &peer : maps)
                if (peer.live && peer.aliased) peer.aliasTainted = true;
        }
        maps.push_back(m);
        return maps.size() - 1;
    }

    SimMapping *find(uint64_t h) {
        for (auto &m : maps)
            if (m.live && m.handle == h) return &m;
        return nullptr;
    }

    void markGpuWrite(uint64_t h) {
        if (auto *m = find(h)) {
            if (m->imported && m->writable && !m->coherent && m->gpuWriteJobs < UINT32_MAX)
                ++m->gpuWriteJobs;
        }
    }

    void markAllWritableGpuWritten(uint64_t vmNext) {
        for (auto &m : maps) {
            if (m.live && m.imported && m.writable && !m.coherent &&
                m.handle < vmNext && m.gpuWriteJobs < UINT32_MAX)
                ++m.gpuWriteJobs;
        }
    }

    void acquireImported(const uint64_t *refs, size_t count, const gkcache::RetireScope &rs) {
        for (auto &m : maps) {
            if (!m.live || !m.imported || !m.writable || m.coherent) continue;
            const bool isolated = !m.aliased;
            // Models wc-frames skipFrame() on 32 MiB all-WC frames: NEVER decrements gpuWriteJobs.
            if (wcSkipFrameEnabled && rs.scoped && isolated && m.bytes == kFrame &&
                m.phys && m.phys->allWc && m.jobs == 0u) {
                continue;
            }
            if (rs.scoped && isolated &&
                gkcache::mayOmit(refs, count, m.handle, m.bytes, m.jobs, kFrame)) {
                continue;
            }
            if (rs.scoped && gkcache::mayOmitRetireReadOnly(
                    roSkip, isolated, rs, m.handle, m.bytes, kFrame, m.gpuWriteJobs)) {
                continue;
            }
            ++m.civacRetire;
            if (m.phys) {
                m.phys->cpuCacheStale = false; // PIPT dc civac invalidates across all VMs
                ++m.phys->civacTotal;
            }
            if (rs.wroteHandle(m.handle) && m.gpuWriteJobs && m.gpuWriteJobs < UINT32_MAX)
                --m.gpuWriteJobs;
        }
    }

    void unmap(size_t idx) {
        auto &m = maps[idx];
        assert(m.live && m.jobs == 0u);
        if (!m.coherent && m.writable) {
            if (!gkcache::mayOmitUnmapReadOnly(roSkip, scopedMode, m.imported, m.coherent,
                                               m.writable, !m.aliased, m.aliasTainted,
                                               m.gpuWriteJobs, m.panelUs, m.bytes, kFrame)) {
                ++m.civacUnmap;
                if (m.phys) {
                    m.phys->cpuCacheStale = false;
                    ++m.phys->civacTotal;
                }
            }
        }
        m.live = false;
    }
};

struct SimSubmit {
    struct Job {
        uint32_t fence = 0;
        size_t count = 0;
        uint64_t handles[gkcache::flexEntries]{};
        uint64_t writeMask[gkcache::jobWriteWords]{};
        bool active = false;
        bool scoped = false;
        SimVm *vm = nullptr;
        uint64_t vm_next = 0;
    } jobs[8]{};

    uint32_t seqno = 99u;
    uint32_t completedFence = 99u;
    bool ringPoisoned = false;
    std::vector<uint32_t> retireOrder;

    enum class SubmitOutcome { Ok, TransientFail, PoisonFail };

    // Allocates an explicit slot (to test adversarial out-of-order slot layouts)
    // and mirrors NativeAdrenoSubmit::submit() commit-then-mark ordering.
    uint32_t submitInto(size_t slot, SimVm *vm, bool scoped,
                        const std::vector<std::pair<uint64_t, bool>> &accesses,
                        SubmitOutcome outcome = SubmitOutcome::Ok) {
        assert(!jobs[slot].active);
        uint64_t handles[gkcache::flexEntries]{};
        uint64_t writeMask[gkcache::jobWriteWords]{};
        size_t handleCount = 0;
        if (scoped) {
            for (auto [h, wr] : accesses) {
                const size_t idx = handleCount++;
                handles[idx] = h;
                if (wr) gkcache::setJobWrite(writeMask, idx);
                auto *m = vm->find(h);
                assert(m);
                ++m->jobs;
            }
        }
        if (outcome == SubmitOutcome::TransientFail) {
            // Unwind holdJob ONLY — zero gpuWriteJobs mutation!
            for (size_t i = 0; i < handleCount; ++i) {
                auto *m = vm->find(handles[i]);
                assert(m && m->jobs);
                --m->jobs;
            }
            return 0u;
        }
        if (outcome == SubmitOutcome::PoisonFail) {
            ringPoisoned = true;
            const uint64_t submitVmNext = vm->nextHandle;
            jobs[slot] = Job{};
            for (size_t i = 0; i < handleCount; ++i) jobs[slot].handles[i] = handles[i];
            jobs[slot].count = handleCount;
            jobs[slot].active = true;
            jobs[slot].vm = vm;
            jobs[slot].vm_next = submitVmNext;
            vm->markAllWritableGpuWritten(submitVmNext);
            return 0u;
        }
        const uint32_t f = ++seqno;
        const uint64_t submitVmNext = vm->nextHandle;
        if (scoped) {
            for (auto [h, wr] : accesses) {
                if (wr) {
                    vm->markGpuWrite(h);
                    if (auto *m = vm->find(h); m && m->phys) m->phys->cpuCacheStale = true;
                }
            }
        } else {
            vm->markAllWritableGpuWritten(submitVmNext);
            for (auto &m : vm->maps)
                if (m.live && m.handle < submitVmNext && m.phys) m.phys->cpuCacheStale = true;
        }
        auto &job = jobs[slot];
        job = Job{};
        for (size_t i = 0; i < handleCount; ++i) job.handles[i] = handles[i];
        for (size_t i = 0; i < gkcache::jobWriteWords; ++i) job.writeMask[i] = writeMask[i];
        job.count = handleCount;
        job.fence = f;
        job.active = true;
        job.scoped = scoped;
        job.vm = vm;
        job.vm_next = submitVmNext;
        return f;
    }

    void release(Job &job) {
        SimVm *avm = job.vm;
        for (size_t i = 0; i < job.count; ++i) {
            auto *m = avm->find(job.handles[i]);
            assert(m && m->jobs);
            --m->jobs;
        }
        const bool effScoped = job.scoped && avm->scopedMode;
        const gkcache::RetireScope rs{
            job.scoped ? job.handles : nullptr,
            job.scoped ? job.writeMask : nullptr,
            job.scoped ? job.count : 0u,
            job.vm_next,
            effScoped,
            job.scoped,
            effScoped && gkcache::allVmJobsScoped(jobs, avm, &job)
        };
        avm->acquireImported(effScoped ? job.handles : nullptr, job.count, rs);
        retireOrder.push_back(job.fence);
        job = {};
    }

    void retireUpTo(uint32_t fence) {
        while (Job *next = gkcache::oldestActiveJob(jobs, true, fence)) {
            release(*next);
        }
    }

    void wait(uint32_t fence) {
        assert(gkcache::fenceAtOrBefore(fence, completedFence));
        retireUpTo(fence);
    }

    void retireCompleted() {
        while (Job *job = gkcache::oldestActiveJob(jobs)) {
            if (!gkcache::fenceAtOrBefore(job->fence, completedFence)) break;
            release(*job);
        }
    }
};

// Bug 1a (#94): Same-VM out-of-order wait(J2) when J1 wrote M and J2 read or omitted M.
void testOutOfOrderWaitSameVm() {
    for (bool j2ReadsM : {true, false}) {
        SimVm vm;
        PhysSurface surf{k4MiB, false, false, 0};
        const size_t sM = vm.map(k4MiB, &surf);
        const size_t sOther = vm.map(k4MiB);
        SimSubmit sub;

        // Place J1 (fence 100) in slot 3 and J2 (fence 101) in slot 0.
        const uint32_t f1 = sub.submitInto(3, &vm, true, {{vm.maps[sM].handle, true}});
        const uint32_t f2 = j2ReadsM
            ? sub.submitInto(0, &vm, true, {{vm.maps[sM].handle, false}})
            : sub.submitInto(0, &vm, true, {{vm.maps[sOther].handle, false}});
        assert(f1 == 100u && f2 == 101u);
        assert(vm.maps[sM].gpuWriteJobs == 1u);
        assert(surf.cpuCacheStale);

        // Even before wait(), direct predicate check refuses read-only skip while gpuWriteJobs == 1.
        const auto &j2 = sub.jobs[0];
        gkcache::RetireScope rs2{j2.handles, j2.writeMask, j2.count, j2.vm_next, true, true, true};
        assert(!gkcache::mayOmitRetireReadOnly(true, true, rs2, vm.maps[sM].handle, k4MiB, kFrame, vm.maps[sM].gpuWriteJobs));

        // Both complete; caller invokes WaitFence(101) skipping WaitFence(100).
        sub.completedFence = 101u;
        sub.wait(101u);

        assert((sub.retireOrder == std::vector<uint32_t>{100u, 101u}));
        assert(!surf.cpuCacheStale);        // J1's GPU writes were invalidated before wait(101) returned!
        assert(surf.civacTotal == 1u);      // J1 ran dc civac once; J2 safely skipped redundant dc civac!
        assert(vm.maps[sM].gpuWriteJobs == 0u);
        assert(vm.maps[sM].jobs == 0u);
    }

    // !job path: wait(102) on a NOP/already-retired fence still retires older active J1 (fence 100).
    {
        SimVm vm;
        PhysSurface surf{k4MiB, false, false, 0};
        const size_t sM = vm.map(k4MiB, &surf);
        SimSubmit sub;
        const uint32_t f1 = sub.submitInto(2, &vm, true, {{vm.maps[sM].handle, true}});
        assert(f1 == 100u && surf.cpuCacheStale);
        sub.seqno = 102u; // e.g., NOP fence 102 has no Job entry
        sub.completedFence = 102u;
        sub.wait(102u);
        assert((sub.retireOrder == std::vector<uint32_t>{100u}));
        assert(!surf.cpuCacheStale && surf.civacTotal == 1u);
        assert(vm.maps[sM].gpuWriteJobs == 0u);
    }
}

// Bug 1b (#94): Cross-VM (gpu-ttbr=2) J_app writes shared WC IOSurface S, J_ws reads S.
// Both wait(101) and retireCompleted() must retire J_app BEFORE J_ws regardless of slot order.
void testCrossVmWaitAndRetireCompleted() {
    for (bool viaWait : {true, false}) {
        SimVm vmApp, vmWs;
        PhysSurface sharedS{k4MiB, false, false, 0};
        const size_t appS = vmApp.map(k4MiB, &sharedS);
        const size_t wsS  = vmWs.map(k4MiB, &sharedS);
        const size_t wsBg = vmWs.map(k4MiB);
        SimSubmit sub;

        // Adversarial slot order: J_ws (101) in slot 0, J_ws2 (102) in slot 1, J_app (100) in slot 3.
        const uint32_t fApp = sub.submitInto(3, &vmApp, true, {{vmApp.maps[appS].handle, true}});
        const uint32_t fWs1 = sub.submitInto(0, &vmWs,  true, {{vmWs.maps[wsS].handle, false}});
        const uint32_t fWs2 = sub.submitInto(1, &vmWs,  true, {{vmWs.maps[wsBg].handle, false}});
        assert(fApp == 100u && fWs1 == 101u && fWs2 == 102u);
        assert(sharedS.cpuCacheStale);
        assert(vmApp.maps[appS].gpuWriteJobs == 1u);
        assert(vmWs.maps[wsS].gpuWriteJobs == 0u);

        sub.completedFence = 101u; // 100 and 101 completed; 102 still in flight on GPU
        if (viaWait) sub.wait(101u);
        else sub.retireCompleted();

        assert((sub.retireOrder == std::vector<uint32_t>{100u, 101u}));
        assert(!sharedS.cpuCacheStale);    // J_app invalidated sharedS physical pages before return!
        assert(sharedS.civacTotal == 1u);  // J_app ran dc civac; J_ws safely skipped redundant dc civac!
        assert(vmApp.maps[appS].gpuWriteJobs == 0u);
        assert(sub.jobs[1].active && sub.jobs[1].fence == 102u); // newer incomplete job untouched

        // WS unmapping read-only view of sharedS skips redundant dc civac cleanly.
        vmWs.unmap(wsS);
        assert(vmWs.maps[wsS].civacUnmap == 0u);

        sub.completedFence = 102u;
        sub.wait(102u);
        assert((sub.retireOrder == std::vector<uint32_t>{100u, 101u, 102u}));
    }
}

// Bug 2 (#94): Transient ensureTable()/submitFramed() failure (!ring->poisoned()) must NOT leak +1
// into gpuWriteJobs, whereas poisoned ring failure MUST conservatively mark live writable imports.
void testSubmitFailureUnwindAndPoison() {
    // Transient scoped write failure -> zero leak.
    {
        SimVm vm;
        const size_t sWr = vm.map(k4MiB);
        SimSubmit sub;
        const uint32_t f = sub.submitInto(0, &vm, true, {{vm.maps[sWr].handle, true}},
                                          SimSubmit::SubmitOutcome::TransientFail);
        assert(f == 0u);
        assert(vm.maps[sWr].jobs == 0u);
        assert(vm.maps[sWr].gpuWriteJobs == 0u); // zero leak!
        vm.unmap(sWr);
        assert(vm.maps[sWr].civacUnmap == 0u);
    }

    // Transient unscoped failure -> zero VM-wide poison.
    {
        SimVm vm;
        const size_t s1 = vm.map(k4MiB);
        const size_t s2 = vm.map(k4MiB);
        SimSubmit sub;
        const uint32_t f = sub.submitInto(0, &vm, false, {}, SimSubmit::SubmitOutcome::TransientFail);
        assert(f == 0u);
        assert(vm.maps[s1].gpuWriteJobs == 0u && vm.maps[s2].gpuWriteJobs == 0u);
        vm.unmap(s1);
        vm.unmap(s2);
        assert(vm.maps[s1].civacUnmap == 0u && vm.maps[s2].civacUnmap == 0u);
    }

    // Poisoned ring failure -> conservatively marks all live writable imports (< submitVmNext).
    {
        SimVm vm;
        const size_t s1 = vm.map(k4MiB);
        const size_t s2 = vm.map(k4MiB);
        SimSubmit sub;
        const uint32_t f = sub.submitInto(0, &vm, false, {}, SimSubmit::SubmitOutcome::PoisonFail);
        assert(f == 0u && sub.ringPoisoned);
        assert(vm.maps[s1].gpuWriteJobs == 1u && vm.maps[s2].gpuWriteJobs == 1u);
        // Must not skip unmap dc civac after poisoned commit.
        assert(!gkcache::mayOmitUnmapReadOnly(true, true, true, false, true, true, false,
                                              vm.maps[s1].gpuWriteJobs, 0u, k4MiB, kFrame));
        vm.unmap(s1);
        assert(vm.maps[s1].civacUnmap == 1u);
    }
}

// Bug 3 (#94): skipFrame() on 32 MiB WC frame with panelUs == 0 must NOT decrement gpuWriteJobs,
// and unmap() of any 32 MiB live-frame surface must NEVER skip dc civac.
void testSkipFrameAndLiveFrameUnmapContract() {
    SimVm vm;
    vm.wcSkipFrameEnabled = true;
    PhysSurface frameF{kFrame, /*allWc=*/true, false, 0};
    PhysSurface frameNeverWritten{kFrame, /*allWc=*/true, false, 0};
    const size_t sF  = vm.map(kFrame, &frameF, /*imported=*/true, /*aliased=*/false, /*panelUs=*/0u);
    const size_t sF2 = vm.map(kFrame, &frameNeverWritten, /*imported=*/true, /*aliased=*/false, /*panelUs=*/0u);
    SimSubmit sub;

    // GPU writes 32 MiB WC frame F; never presented (panelUs == 0).
    const uint32_t f1 = sub.submitInto(0, &vm, true, {{vm.maps[sF].handle, true}});
    assert(f1 == 100u && vm.maps[sF].gpuWriteJobs == 1u && frameF.cpuCacheStale);

    // Retirement hits skipFrame() -> skips dc civac AND keeps gpuWriteJobs == 1!
    sub.completedFence = 100u;
    sub.wait(100u);
    assert(vm.maps[sF].civacRetire == 0u);
    assert(vm.maps[sF].gpuWriteJobs == 1u); // invariant: no actual acquireDeviceWrites => no decrement!
    assert(frameF.cpuCacheStale);

    // unmap(F) with panelUs == 0 MUST run dc civac (both gpuWriteJobs == 1 and bytes == kFrame block skip).
    vm.unmap(sF);
    assert(vm.maps[sF].civacUnmap == 1u);
    assert(!frameF.cpuCacheStale);

    // unmap(F2) even with gpuWriteJobs == 0 and panelUs == 0 MUST ALSO run dc civac (wc-frames contract).
    assert(vm.maps[sF2].gpuWriteJobs == 0u && vm.maps[sF2].panelUs == 0u);
    vm.unmap(sF2);
    assert(vm.maps[sF2].civacUnmap == 1u);
}

void testBalancedGpuWriteJobsLifecycle() {
    // Scenario A: resized glass backdrop / Metal target (GPU-written, retired, then unmapped)
    // + read-only sampled window texture -> BOTH skip redundant unmap dc civac.
    {
        SimVm vm;
        SimSubmit sub;
        const size_t sRo = vm.map(k4MiB);
        const size_t sWr = vm.map(k4MiB);
        const size_t sOwned = vm.map(k4MiB, nullptr, /*imported=*/false);
        const size_t sScan = vm.map(kFrame, nullptr, /*imported=*/true, /*aliased=*/false, /*panelUs=*/12345u);
        for (int i = 0; i < 5; ++i) {
            const uint32_t f = sub.submitInto(0, &vm, true, {
                {vm.maps[sRo].handle, false}, {vm.maps[sWr].handle, true}});
            assert(vm.maps[sRo].gpuWriteJobs == 0u);
            assert(vm.maps[sWr].gpuWriteJobs == 1u);
            sub.completedFence = f;
            sub.wait(f);
            assert(vm.maps[sWr].gpuWriteJobs == 0u);
        }
        assert(vm.maps[sRo].civacRetire == 0u);
        assert(vm.maps[sWr].civacRetire == 5u);

        vm.unmap(sRo);
        vm.unmap(sWr);
        vm.unmap(sOwned);
        vm.unmap(sScan);
        assert(vm.maps[sRo].civacUnmap == 0u);    // never written -> 0 unmap dc civac
        assert(vm.maps[sWr].civacUnmap == 0u);    // already acquired at retirement -> 0 redundant unmap dc civac
        assert(vm.maps[sOwned].civacUnmap == 1u); // owned BO never skips
        assert(vm.maps[sScan].civacUnmap == 1u);  // live scanout surface never skips
    }

    // Scenario B: pipelined 2 writes in flight — gpuWriteJobs stays >0 until BOTH retire.
    {
        SimVm vm;
        SimSubmit sub;
        const size_t sWr = vm.map(k4MiB);
        const uint32_t f1 = sub.submitInto(0, &vm, true, {{vm.maps[sWr].handle, true}});
        const uint32_t f2 = sub.submitInto(1, &vm, true, {{vm.maps[sWr].handle, true}});
        assert(vm.maps[sWr].gpuWriteJobs == 2u);
        sub.completedFence = f1;
        sub.wait(f1);
        assert(vm.maps[sWr].gpuWriteJobs == 1u);
        assert(!gkcache::mayOmitUnmapReadOnly(true, true, true, false, true, true, false,
                                              vm.maps[sWr].gpuWriteJobs, 0u, k4MiB, kFrame));
        sub.completedFence = f2;
        sub.wait(f2);
        assert(vm.maps[sWr].gpuWriteJobs == 0u);
        vm.unmap(sWr);
        assert(vm.maps[sWr].civacUnmap == 0u);
    }

    // Scenario C: unscoped/partial submit increments only existing mappings (< vmNext) and clears
    // them back to 0 when it retires, never permanently poisoning existing or later-mapped BOs.
    {
        SimVm vm;
        SimSubmit sub;
        const size_t sBefore = vm.map(k4MiB);
        const uint32_t fUn = sub.submitInto(0, &vm, false, {});
        const size_t sAfter = vm.map(k4MiB); // mapped AFTER unscoped submit (handle >= vmNext)
        assert(vm.maps[sBefore].gpuWriteJobs == 1u);
        assert(vm.maps[sAfter].gpuWriteJobs == 0u);
        sub.completedFence = fUn;
        sub.wait(fUn);
        assert(vm.maps[sBefore].civacRetire == 1u);
        assert(vm.maps[sBefore].gpuWriteJobs == 0u);
        assert(vm.maps[sAfter].gpuWriteJobs == 0u);
        vm.unmap(sBefore);
        vm.unmap(sAfter);
        assert(vm.maps[sBefore].civacUnmap == 0u);
        assert(vm.maps[sAfter].civacUnmap == 0u);
    }

    // Scenario D: physical alias sets sticky aliasTainted independent of gpuWriteJobs ->
    // unmap still runs dc civac even after peer unmaps and gpuWriteJobs == 0.
    {
        SimVm vm;
        const size_t sA1 = vm.map(k4MiB, nullptr, true, /*aliased=*/true);
        const size_t sA2 = vm.map(k4MiB, nullptr, true, /*aliased=*/true);
        assert(vm.maps[sA1].aliasTainted && vm.maps[sA2].aliasTainted);
        assert(vm.maps[sA1].gpuWriteJobs == 0u && vm.maps[sA2].gpuWriteJobs == 0u);
        vm.unmap(sA2);
        vm.maps[sA1].aliased = false; // peer gone, A1 isolated again
        vm.unmap(sA1);
        assert(vm.maps[sA1].civacUnmap == 1u); // aliasTainted keeps unmap conservative
        assert(vm.maps[sA2].civacUnmap == 1u);
    }

    // Scenario E: rollback gk-ro-unmap-skip=0 restores full dc civac on both paths.
    {
        SimVm vm;
        SimSubmit sub;
        vm.roSkip = false;
        const size_t sRo = vm.map(k4MiB);
        const uint32_t f = sub.submitInto(0, &vm, true, {{vm.maps[sRo].handle, false}});
        sub.completedFence = f;
        sub.wait(f);
        vm.unmap(sRo);
        assert(vm.maps[sRo].civacRetire == 1u);
        assert(vm.maps[sRo].civacUnmap == 1u);
    }

    // Scenario F: saturating UINT32_MAX gpuWriteJobs stays conservatively pinned (never decrements).
    {
        SimVm vm;
        SimSubmit sub;
        const size_t sSat = vm.map(k4MiB);
        vm.maps[sSat].gpuWriteJobs = UINT32_MAX;
        const uint32_t f = sub.submitInto(0, &vm, true, {{vm.maps[sSat].handle, true}});
        assert(vm.maps[sSat].gpuWriteJobs == UINT32_MAX);
        sub.completedFence = f;
        sub.wait(f);
        assert(vm.maps[sSat].gpuWriteJobs == UINT32_MAX);
        vm.unmap(sSat);
        assert(vm.maps[sSat].civacUnmap == 1u);
    }
}

} // namespace

int main() {
    testPlanWriteMaskExtraction();
    testFenceOrderingAndOldestActiveJob();
    testRetireScopeAndReadOnlyPredicates();
    testOutOfOrderWaitSameVm();
    testCrossVmWaitAndRetireCompleted();
    testSubmitFailureUnwindAndPoison();
    testSkipFrameAndLiveFrameUnmapContract();
    testBalancedGpuWriteJobsLifecycle();
    std::puts("PASS gaokun_ro_cache_skip_host");
    return 0;
}
