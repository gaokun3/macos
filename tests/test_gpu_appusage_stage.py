#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Dry-run desktop_gpu.core() staging and ASan/UBSan execution tests for S1-a AppUsage."""

import os
from pathlib import Path
import shutil
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))

SUBMIT_STUB_HEADERS = {
    "IOKit/IOLib.h": r"""
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
typedef int IOReturn;
enum {
    kIOReturnSuccess     = 0,
    kIOReturnBusy        = -536870187,
    kIOReturnBadArgument = -536870206,
    kIOReturnNotReady    = -536870184,
    kIOReturnNoResources = -536870210,
    kIOReturnTimeout     = -536870186,
    kIOReturnIOError     = -536870165,
    kIOReturnUnsupported = -536870201,
    ArmSmmu4KRead        = 1u,
};
extern "C" uint64_t mach_absolute_time(void);
""",
    "kern/clock.h": r"""
#pragma once
#include <stdint.h>
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *ns) { *ns = t; }
""",
    "AdrenoPM4.h": r"""
#pragma once
#include <stdint.h>
enum { AdrenoPM4Success = 0 };
inline int AdrenoPM4Type7(uint32_t op, uint32_t n, uint32_t *out) {
    if (out) *out = (7u << 28) | ((op & 0x7fu) << 16) | (n & 0x7fffu);
    return AdrenoPM4Success;
}
""",
    "NativeAdrenoRing.h": r"""
#pragma once
#include <IOKit/IOLib.h>
enum NativeAdrenoRingFence {
    NativeAdrenoRingFenceComplete = 0,
    NativeAdrenoRingFenceTimeout  = 1,
    NativeAdrenoRingFenceArgument = 2,
    NativeAdrenoRingFencePoisoned = 3,
};
enum { NativeAdrenoRingStallWords = 24 };
struct NativeAdrenoRingClock {
    void *cookie = nullptr;
    uint64_t (*now_us)(void *) = nullptr;
    int (*idle)(void *) = nullptr;
};
class NativeAdrenoRing {
public:
    uint32_t seqno = 0u;
    uint32_t hwCompleted = 0u;
    bool isPoisoned = false;
    void (*onSubmitKick)(uint32_t assignedFence) = nullptr;

    bool poisoned() const { return isPoisoned; }
    uint32_t lastSubmitted() const { return seqno; }
    uint32_t completedFence() const { return hwCompleted; }
    void useTable(uint64_t) {}
    void tableInstalled(uint64_t) {}
    IOReturn submitFramed(const uint32_t *, size_t, uint32_t *outFence) {
        const uint32_t f = ++seqno;
        if (onSubmitKick) onSubmitKick(f);
        if (outFence) *outFence = f;
        return kIOReturnSuccess;
    }
    NativeAdrenoRingFence observeFence(uint32_t fence, const NativeAdrenoRingClock *, uint32_t, uint32_t *obs) {
        if (obs) *obs = hwCompleted;
        if (isPoisoned) return NativeAdrenoRingFencePoisoned;
        if (!fence || fence > seqno) return NativeAdrenoRingFenceArgument;
        return (hwCompleted >= fence) ? NativeAdrenoRingFenceComplete : NativeAdrenoRingFenceTimeout;
    }
    NativeAdrenoRingFence wait(uint32_t fence, const NativeAdrenoRingClock *clk, uint32_t us, uint32_t *obs) {
        return observeFence(fence, clk, us, obs);
    }
    IOReturn setTable(uint64_t) { return kIOReturnSuccess; }
    IOReturn kick() { return kIOReturnSuccess; }
    IOReturn drainBus(uint32_t ack[2]) { ack[0] = ack[1] = 0u; return kIOReturnSuccess; }
    IOReturn stallState(uint32_t *) { return kIOReturnIOError; }
    IOReturn ibBefore(uint32_t, uint64_t *, uint32_t *) const { return kIOReturnIOError; }
};
""",
    "NativeAdrenoVm.h": r"""
#pragma once
#include <IOKit/IOLib.h>
#include <cassert>
#include "GaokunCache.h"
class NativeAdrenoVm {
public:
    uint64_t tableVal = 0x1000ULL;
    uint64_t nextH = 10ULL;
    uint32_t heldCount = 0u;
    uint32_t retiredCount = 0u;

    bool poisoned() const { return false; }
    bool resetLost_ = false;
    bool resetLost() const { return resetLost_; }
    void markResetLost() { resetLost_=true; }
    uint64_t ttbr0() const { return tableVal; }
    uint64_t table() const { return tableVal; }
    uint64_t nextHandle() const { return nextH; }
    bool cacheScopedReady() const { return true; }
    bool writeCombinedTrusted() const { return false; }
    void distrustWriteCombined() {}
    IOReturn describe(uint64_t, uint64_t *iova, size_t *bytes, unsigned *permissions) const {
        if (iova) *iova = 0x20000000ULL;
        if (bytes) *bytes = 0x10000u;
        if (permissions) *permissions = ArmSmmu4KRead;
        return kIOReturnSuccess;
    }
    IOReturn holdJob(uint64_t) { ++heldCount; return kIOReturnSuccess; }
    IOReturn retireJobAfterCompletion(uint64_t) { ++retiredCount; return kIOReturnSuccess; }
    IOReturn publishMapped(const gkcache::Plan * = nullptr, bool = false, gkcache::PinLookup = {}) {
        return kIOReturnSuccess;
    }
    void markGpuWrite(uint64_t h) { assert(h == 3u); ++writeMarks; }
    void markAllWritableGpuWritten(uint64_t) { ++fullMarks; }
    uint32_t writeMarks = 0, fullMarks = 0, scopedRetires = 0;
    IOReturn acquireImported(const uint64_t * = nullptr, size_t = 0, bool = false,
                             gkcache::PinLookup = {}, const gkcache::RetireScope &scope = {}) {
        if (scope.jobScoped) {
            // IB 1 and imported reader 2 precede the optional writer 3.
            assert(scope.scoped && scope.scopedOnlyActive);
            assert(!scope.wroteHandle(1u) && !scope.wroteHandle(2u));
            assert(scope.wroteHandle(3u) == (scopedRetires == 0u));
            ++scopedRetires;
        }
        return kIOReturnSuccess;
    }
    IOReturn invalidateTlb() { return kIOReturnSuccess; }
    IOReturn auditRange(uint64_t, size_t, uint32_t *, uint32_t *, uint32_t *) { return kIOReturnSuccess; }
    IOReturn reassertWriteCombined(uint32_t *reset) { if (reset) *reset = 0u; return kIOReturnSuccess; }
    IOReturn sampleWord(uint64_t, uint32_t *, uint32_t *) { return kIOReturnSuccess; }
    IOReturn peekWords(uint64_t, uint32_t *out, size_t n) const {
        if (out) memset(out, 0, n * sizeof(uint32_t));
        return kIOReturnSuccess;
    }
    IOReturn faultState(uint32_t f[4]) { f[0]=f[1]=f[2]=f[3]=0u; return kIOReturnSuccess; }
    uint64_t handleAt(uint64_t) const { return 0ULL; }
};
""",
}

SUBMIT_HARNESS = r"""
#include "NativeAdrenoSubmit.h"
#include <cassert>
#include <cstdio>

using namespace gaokun::appusage;

static uint64_t gNowNs = 0ULL;
static CompletionLog *gActiveLog = nullptr;

extern "C" uint64_t mach_absolute_time(void) { return gNowNs; }
extern "C" unsigned gaokun_ttbr_mode(void) { return 0u; }
extern "C" IOReturn gaokun_write_ttbr0(uint64_t) { return kIOReturnSuccess; }
extern "C" void gaokun_perproc_note_submit(void) {}
extern "C" bool gaokun_defer_surface_flush(void) { return false; }
extern "C" void gaokun_revoke_coherence(void) {}
extern "C" void gaokun_publish_window(bool) {}
extern "C" unsigned gk_display_submit = 0u;
extern "C" void gaokun_frame_trace_submit(uint32_t) {}
extern "C" void gaokun_dcvs_notify_submit(void) {}
bool gaokun_gpu_recovery() {return false;}
static uint64_t gFaultCount = 0;
extern "C" void gaokun_gpu_note_fault(void) { ++gFaultCount; }
namespace gkcache {
Counters stats{};
bool singleClient(const NativeAdrenoVm *) { return true; }
bool rotationReads(const void *, uint64_t) { return false; }
}
extern "C" bool gaokun_flush_lookup_fence(uint32_t targetFence, uint32_t *outRecFence, uint64_t *outTicks) {
    if (!gActiveLog) return false;
    uint32_t rf = 0u; uint64_t rt = 0ULL;
    if (!gActiveLog->lookupUpperBound(targetFence, rf, rt)) return false;
    if (outRecFence) *outRecFence = rf;
    if (outTicks) *outTicks = rt;
    return true;
}

static constexpr uint64_t kMs = 1000000ULL;

static IOReturn submitOne(NativeAdrenoSubmit &sub, uint32_t q, uint32_t *fence,
                          ClientSlot *slot, uint64_t gen) {
    NativeAdrenoSubmitBuffer buf{1ULL, 0x20000000ULL, 16u};
    return sub.submit(&buf, 1u, q, fence, nullptr, nullptr, nullptr, slot, gen);
}

int main() {
    // Mode 1: Retire after each IRQ (A @ 1ms->3ms, B @ 2ms->5ms) => A=2ms, B=2ms, Total=4ms
    {
        static LedgerPool pool{};
        uint64_t gA = 0, gB = 0;
        ClientSlot *sA = pool.acquire(101, "ClientA", gA);
        ClientSlot *sB = pool.acquire(102, "ClientB", gB);
        CompletionLog log{}; gActiveLog = &log;
        NativeAdrenoVm vm{}; NativeAdrenoRing ring{}; NativeAdrenoSubmit sub{};
        assert(sub.attach(&vm, &ring) == kIOReturnSuccess);

        uint32_t fA = 0, fB = 0;
        gNowNs = 1u * kMs; assert(submitOne(sub, 0, &fA, sA, gA) == kIOReturnSuccess);
        gNowNs = 2u * kMs; assert(submitOne(sub, 1, &fB, sB, gB) == kIOReturnSuccess);
        assert(fA == 1u && fB == 2u);

        ring.hwCompleted = 1u; log.record(1u, 3u * kMs);
        gNowNs = 3u * kMs; assert(sub.retireCompleted() == kIOReturnSuccess);

        ring.hwCompleted = 2u; log.record(2u, 5u * kMs);
        gNowNs = 5u * kMs; assert(sub.retireCompleted() == kIOReturnSuccess);

        assert(sA->ledger.readAccumulatedGpuNs() == 2u * kMs);
        assert(sB->ledger.readAccumulatedGpuNs() == 2u * kMs);
        assert(sA->ledger.drainPendingCoalitionNs() == 2u * kMs);
        assert(sB->ledger.drainPendingCoalitionNs() == 2u * kMs);
        pool.release(sA, gA); pool.release(sB, gB);
    }

    // Mode 2: Both retired together at 6ms FIFO (separate IRQs @ 3ms & 5ms) => A=2ms, B=2ms, Total=4ms
    {
        static LedgerPool pool{};
        uint64_t gA = 0, gB = 0;
        ClientSlot *sA = pool.acquire(101, "ClientA", gA);
        ClientSlot *sB = pool.acquire(102, "ClientB", gB);
        CompletionLog log{}; gActiveLog = &log;
        NativeAdrenoVm vm{}; NativeAdrenoRing ring{}; NativeAdrenoSubmit sub{};
        assert(sub.attach(&vm, &ring) == kIOReturnSuccess);

        uint32_t fA = 0, fB = 0;
        gNowNs = 1u * kMs; assert(submitOne(sub, 0, &fA, sA, gA) == kIOReturnSuccess);
        gNowNs = 2u * kMs; assert(submitOne(sub, 1, &fB, sB, gB) == kIOReturnSuccess);

        ring.hwCompleted = 1u; log.record(1u, 3u * kMs);
        ring.hwCompleted = 2u; log.record(2u, 5u * kMs);

        gNowNs = 6u * kMs; assert(sub.retireCompleted() == kIOReturnSuccess);
        assert(sub.outstanding() == 0u);
        assert(sA->ledger.readAccumulatedGpuNs() == 2u * kMs);
        assert(sB->ledger.readAccumulatedGpuNs() == 2u * kMs);
        assert(sA->ledger.drainPendingCoalitionNs() == 2u * kMs);
        assert(sB->ledger.drainPendingCoalitionNs() == 2u * kMs);
        pool.release(sA, gA); pool.release(sB, gB);
    }

    // Mode 3: wait(B) FIRST at 6ms then sweep retireCompleted() => A=2ms, B=2ms, Total=4ms (NOT A=0/B=3ms!)
    {
        static LedgerPool pool{};
        uint64_t gA = 0, gB = 0;
        ClientSlot *sA = pool.acquire(101, "ClientA", gA);
        ClientSlot *sB = pool.acquire(102, "ClientB", gB);
        CompletionLog log{}; gActiveLog = &log;
        NativeAdrenoVm vm{}; NativeAdrenoRing ring{}; NativeAdrenoSubmit sub{};
        assert(sub.attach(&vm, &ring) == kIOReturnSuccess);

        uint32_t fA = 0, fB = 0;
        gNowNs = 1u * kMs; assert(submitOne(sub, 0, &fA, sA, gA) == kIOReturnSuccess);
        gNowNs = 2u * kMs; assert(submitOne(sub, 1, &fB, sB, gB) == kIOReturnSuccess);

        ring.hwCompleted = 1u; log.record(1u, 3u * kMs);
        ring.hwCompleted = 2u; log.record(2u, 5u * kMs);

        gNowNs = 6u * kMs;
        assert(sub.wait(fB, nullptr, 0u) == kIOReturnSuccess);
        assert(sub.outstanding() == 0u);
        assert(sub.retireCompleted() == kIOReturnSuccess);
        assert(sA->ledger.readAccumulatedGpuNs() == 2u * kMs);
        assert(sB->ledger.readAccumulatedGpuNs() == 2u * kMs);
        assert(sA->ledger.drainPendingCoalitionNs() == 2u * kMs);
        assert(sB->ledger.drainPendingCoalitionNs() == 2u * kMs);
        pool.release(sA, gA); pool.release(sB, gB);
    }

    // Mode 4: Fast GPU job finishes INSIDE submitFramed() kick before submit() returns!
    // Verifies submitNs is sampled strictly BEFORE submitFramed() so IRQ stamp >= submitNs is accepted.
    {
        static LedgerPool pool{};
        uint64_t gA = 0;
        ClientSlot *sA = pool.acquire(101, "FastClient", gA);
        static CompletionLog *sLog = nullptr;
        static NativeAdrenoRing *sRing = nullptr;
        CompletionLog log{}; gActiveLog = &log; sLog = &log;
        NativeAdrenoVm vm{}; NativeAdrenoRing ring{}; sRing = &ring;
        ring.onSubmitKick = [](uint32_t f) {
            // Simulate GPU finishing 200 us after WPTR kick while submitting CPU is delayed by 5 ms!
            sRing->hwCompleted = f;
            sLog->record(f, gNowNs + 200000ULL);
            gNowNs += 5u * kMs;
        };
        NativeAdrenoSubmit sub{};
        assert(sub.attach(&vm, &ring) == kIOReturnSuccess);

        uint32_t fA = 0;
        gNowNs = 10u * kMs;
        assert(submitOne(sub, 0, &fA, sA, gA) == kIOReturnSuccess);
        gNowNs = 20u * kMs;
        assert(sub.retireCompleted() == kIOReturnSuccess);
        // Must credit exact 200 us from IRQ stamp (NOT 5 ms or 10 ms fallback to nowNs!).
        assert(sA->ledger.readAccumulatedGpuNs() == 200000ULL);
        pool.release(sA, gA);
    }

    // Mode 5: Hardware-coalesced completion (single IRQ for fence 2 @ 5ms) + detached client isolation.
    {
        static LedgerPool pool{};
        uint64_t gA = 0, gB = 0;
        ClientSlot *sA = pool.acquire(101, "ClientA", gA);
        ClientSlot *sB = pool.acquire(102, "ClientB", gB);
        CompletionLog log{}; gActiveLog = &log;
        NativeAdrenoVm vm{}; NativeAdrenoRing ring{}; NativeAdrenoSubmit sub{};
        assert(sub.attach(&vm, &ring) == kIOReturnSuccess);

        uint32_t fA = 0, fB = 0;
        gNowNs = 1u * kMs; assert(submitOne(sub, 0, &fA, sA, gA) == kIOReturnSuccess);
        gNowNs = 2u * kMs; assert(submitOne(sub, 1, &fB, sB, gB) == kIOReturnSuccess);

        // Single coalesced IRQ completes both fences @ 5ms; client A closes & detaches BEFORE retirement!
        sub.detachAccounting(sA, gA);
        pool.markClosing(sA, gA);
        ring.hwCompleted = 2u; log.record(2u, 5u * kMs);

        gNowNs = 6u * kMs;
        assert(sub.wait(fB, nullptr, 0u) == kIOReturnSuccess);
        // Live client B gets only its fair 2 ms share (does NOT steal closed client A's 2 ms!).
        assert(sA->ledger.readAccumulatedGpuNs() == 0ULL);
        assert(sB->ledger.readAccumulatedGpuNs() == 2u * kMs);
        pool.release(sA, gA); pool.release(sB, gB);
    }

    // A wait for B must retire A first and preserve both the write mask
    // and the timestamp associated with each fence.
    {
        static LedgerPool pool{};
        uint64_t gA = 0, gB = 0;
        ClientSlot *sA = pool.acquire(101, "ClientA", gA);
        ClientSlot *sB = pool.acquire(102, "ClientB", gB);
        CompletionLog log{}; gActiveLog = &log;
        NativeAdrenoVm vm{}; NativeAdrenoRing ring{}; NativeAdrenoSubmit sub{};
        assert(sub.attach(&vm, &ring) == kIOReturnSuccess);
        gkcache::stats.mode = gkcache::scoped;
        NativeAdrenoSubmitBuffer buf{1ULL, 0x20000000ULL, 16u};
        gkcache::Plan plan{};
        plan.handles[0] = 2u; plan.handles[1] = 3u; plan.count = 2u;
        gkcache::setJobWrite(plan.writeMask, 1u);
        uint32_t fA = 0, fB = 0;
        gNowNs = 1u * kMs;
        assert(sub.submit(&buf, 1u, 0u, &fA, &plan, nullptr, nullptr, sA, gA) == kIOReturnSuccess);
        plan.writeMask[0] = 0u;
        gNowNs = 2u * kMs;
        assert(sub.submit(&buf, 1u, 1u, &fB, &plan, nullptr, nullptr, sB, gB) == kIOReturnSuccess);
        assert(vm.writeMarks == 1u && vm.fullMarks == 0u);
        log.record(fA, 3u * kMs); log.record(fB, 5u * kMs);
        gNowNs = 6u * kMs; ring.hwCompleted = fB;
        assert(sub.wait(fB, nullptr, 0u) == kIOReturnSuccess);
        assert(sub.outstanding() == 0u && vm.scopedRetires == 2u);
        assert(vm.heldCount == 6u && vm.retiredCount == 6u);
        assert(sA->ledger.readAccumulatedGpuNs() == 2u * kMs);
        assert(sB->ledger.readAccumulatedGpuNs() == 2u * kMs);
        assert(sA->ledger.readLastSubmittedNs() == 1u * kMs);
        assert(sB->ledger.readLastSubmittedNs() == 2u * kMs);
        pool.release(sA, gA); pool.release(sB, gB);
        gkcache::stats.mode = 0u;
    }
    gActiveLog = nullptr;
    puts("PASS staged NativeAdrenoSubmit wait/retireCompleted order-invariance & coalescing (ASan/UBSan)");
    return 0;
}
"""


class TestGpuAppUsageStage(unittest.TestCase):
    def test_desktop_gpu_core_stages_appusage_hooks(self):
        src650 = ROOT / ".build/src/Adreno650"
        src740 = ROOT / ".build/src/Adreno740"
        if not (src650 / "NativeAdrenoPublish.cpp").is_file() or not (src740 / "NativeAdrenoVm.cpp").is_file():
            self.skipTest("pinned Adreno650/Adreno740 source cache not present")
        import desktop_gpu

        with tempfile.TemporaryDirectory() as tmp:
            # As in kernel_board, apply the A6xx ring port before instrumentation.
            import native
            ring = Path(tmp) / "Adreno690"
            native.patch(ring)
            with mock.patch.dict(os.environ, {"GK3_BUILD_KIND": "stable"}, clear=False):
                outs = desktop_gpu.core(ring)
            self.assertTrue(any(p.name == "NativeAdrenoPublish.cpp" for p in outs))

            pub = (ring / "NativeAdrenoPublish.cpp").read_text()
            sub_h = (ring / "NativeAdrenoSubmit.h").read_text()
            sub_c = (ring / "NativeAdrenoSubmit.cpp").read_text()
            uc_h = (ring / "NativeAdrenoUserClient.h").read_text()
            uc_c = (ring / "NativeAdrenoUserClient.cpp").read_text()

            self.assertIn("#include <libkern/c++/OSSerialize.h>", pub)
            self.assertIn('setProperty("IOUserClientCreator",creator)', pub)
            self.assertIn('setProperty("AppUsage",ser)', pub)
            self.assertIn("gAppUsagePool.acquire(", pub)
            self.assertIn("LedgerPool::readSnapshot(", pub)
            self.assertIn("OSSerializer::forTarget(accountingSlot_,&serializeClientAppUsage", pub)
            self.assertIn('dict->setObject("lastSubmittedTime",lastSubNs)', pub)
            self.assertIn("class IOGPUDeviceUserClient : public IOUserClient {", pub)
            self.assertIn("static_assert(sizeof(IOUserClient)==216 && sizeof(IOGPUDeviceUserClient)==304,", pub)
            self.assertIn("class AGXDeviceUserClient : public IOGPUDeviceUserClient {", pub)
            self.assertIn("OSDefineMetaClassAndStructors(AGXDeviceUserClient,IOGPUDeviceUserClient)", pub)
            self.assertIn("bool start(IOService *provider) APPLE_KEXT_OVERRIDE {return IOUserClient::start(provider);}", pub)
            self.assertIn("void stop(IOService *provider) APPLE_KEXT_OVERRIDE {IOUserClient::stop(provider);}", pub)
            self.assertIn("IOUserClient::registerNotificationPort(port,type,refCon)", pub)
            self.assertIn("IOUserClient::getTargetAndTrapForIndex(targetP,index)", pub)
            self.assertIn("IOReturn deviceUserClientStart() APPLE_KEXT_OVERRIDE", pub)
            self.assertIn("void deviceUserClientStop() APPLE_KEXT_OVERRIDE", pub)
            self.assertIn("IOReturn set_display_params_for_gpu(uint64_t,uint64_t) APPLE_KEXT_OVERRIDE", pub)
            self.assertNotIn("super::", pub)
            self.assertIn("ownerTask_ && current_task()==ownerTask_", pub)
            self.assertIn("ml_gpu_stat_update(deltaNs)", pub)
            self.assertIn('removeProperty("AppUsage")', pub)
            self.assertEqual(pub.count('removeProperty("AppUsage")'), 2)
            self.assertIn('if(!status){removeProperty("AppUsage");if(accountingSlot_)gAppUsagePool.markClosing(accountingSlot_,accountingGen_);terminate();}', pub)
            self.assertIn("__atomic_load_n(&state,__ATOMIC_RELAXED)", pub)
            self.assertIn("detachAccounting(accountingSlot_,accountingGen_)", pub)
            self.assertIn("gk-gpustat", pub)

            self.assertIn("gaokun::appusage::RingTimeline timeline_{};", sub_h)
            self.assertIn("IOReturn retireUpTo(uint32_t completedFence);", sub_h)
            self.assertIn("timeline_.retireBatch(batch,released,nowNs);", sub_c)
            self.assertIn("return retireUpTo(observed?observed:fence);", sub_c)
            self.assertIn("return retireUpTo(observed?observed:oldest->fence);", sub_c)
            self.assertIn("gaokun_flush_lookup_fence", sub_c)
            self.assertIn("LedgerPool::noteSubmittedIfLive(acct,acctGen,submitNs);", sub_c)
            # Ensure submitNs is sampled strictly BEFORE submitFramed kicks WPTR.
            self.assertLess(sub_c.index("absolutetime_to_nanoseconds(mach_absolute_time(),&submitNs);"),
                            sub_c.index("status=ring_->submitFramed(words,word_count,&value);"))
            self.assertIn("attachAccounting(gaokun::appusage::ClientSlot *acct,uint64_t gen)", uc_h)
            self.assertIn("accounting_->ledger.setQueueCount(activeQueueCount())", uc_c)

            # Compile and run the ACTUAL staged NativeAdrenoSubmit.cpp under ASan/UBSan!
            stubs = ring / "stubs"
            for rel, body in SUBMIT_STUB_HEADERS.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(body)
            shutil.copyfile(ring / "NativeAdrenoSubmit.h", stubs / "NativeAdrenoSubmit.h")
            shutil.copyfile(ring / "NativeAdrenoSubmit.cpp", stubs / "NativeAdrenoSubmit.cpp")
            harness = stubs / "harness_submit.cpp"
            harness.write_text(SUBMIT_HARNESS)
            exe = ring / "test_staged_submit"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-Wno-sign-conversion",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "gpu/native",
                stubs / "NativeAdrenoSubmit.cpp", harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
