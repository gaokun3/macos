// SPDX-License-Identifier: BSD-2-Clause-Patent
// One pre-publication NM14 run on the already verified A690 ring. No client ABI.
// Owned pages, live transactions and cache operations come from the same
// Adreno650 VM as the desktop. NM13 supplies the actual A6xx IB packets.
#pragma once
#include <stdint.h>
// Exact for every legal 16-bit extent, including odd sizes. XNU may not
// touch FP/SIMD registers. A zero dimension is rejected by the NM encoder.
inline constexpr uint32_t gkHalfExtent(uint32_t size) {
    if (!size || size>65535U) return 0;
    const unsigned top=31U-unsigned(__builtin_clz(size));
    return ((126U+top)<<23) | ((size<<(23U-top)) & 0x7fffffU);
}
#if GK3_NM_KERNEL
#include "nm14/GaokunA690CanaryRunner.h"
#else
#include "../nativemetal/GaokunA690CanaryRunner.h"
#endif

namespace gaokun::nm {
namespace runner = a690::runner;
namespace compute = a690::canary;
namespace graphics = a690::gfxcanary;
constexpr size_t roBytes = graphics::kRoPrefixBytes;
constexpr size_t rwBytes = graphics::kRwSuffixBytes;
static_assert(roBytes == 3*4096 && rwBytes == 6*4096);
static_assert(compute::kCanaryRingDwords == 4 && graphics::kRingDwords == 4);
static_assert(compute::kCanaryRoPrefixBytes == roBytes &&
              compute::kCanaryRwSuffixBytes <= rwBytes);

// The owner and both memory descriptors stay pinned on *any* incomplete
// transaction. The only success path removes both mappings before publication.
// Never instantiate this on a kernel stack.
template<class Memory> struct Probe {
    Memory ro, rw;
    runner::A690CanaryRunnerWorkspace work{};
    runner::A690CanaryRunnerResult result{};
    uint32_t verifyScratch[a690::batch::kBatchOpScratchDwords]{};
    uint64_t roHandle = 0, rwHandle = 0;
    uint32_t completed = 0, previous = 0, observed = 0;
    int error = 0;
    bool started = false, coherent = false, retired = false;

    // Reuse the split packet decoders, including their own arena checks.
    // Do not interpret an address or length from a caller-supplied command.
    const uint32_t *packet(uint32_t count) {
        const auto *src = static_cast<const uint8_t *>(ro.mapping());
        const auto *dst = static_cast<const uint8_t *>(rw.mapping());
        if (!count || count > graphics::kIbPageDwords) return nullptr;
        if (!completed) {
            auto &pkg = work.computePackage;
            compute::A690CanaryVerification verification{};
            if (pkg.ibDwords != count ||
                compute::verifyA690CanaryPackageSplit(pkg,src,roBytes,dst,
                    compute::kCanaryRwSuffixBytes,&verification) != compute::A690CanaryError::Ok)
                return nullptr;
            return pkg.ring;
        }
        auto &pkg = work.graphicsPackage;
        graphics::A690GraphicsCanaryVerification verification{};
        if (completed != 1 || pkg.ibDwords != count ||
            graphics::verifyA690GraphicsCanaryPackageSplit(pkg,src,roBytes,dst,rwBytes,
                verifyScratch,a690::batch::kBatchOpScratchDwords,&verification) !=
                graphics::A690GraphicsCanaryError::Ok) return nullptr;
        return pkg.ring;
    }

    template<class Port> int execute(Port &port, uint64_t base, uint32_t trial,
                                     bool computeOnly = false) {
        if (started || !trial || (base & 0x3fff) || !base ||
            base > (1ULL<<34)-roBytes-rwBytes) return -1;
#if !GK3_NM_KERNEL
        if (computeOnly) return -15; // The unmodified reference runner always performs both IBs.
#endif
        started = true;
        previous = trial;
        auto &vm = port.vm;
        auto &ring = port.ring;
        if (!port.ready() || ring.completedFence() != trial) return -2;
        // The project's host16k patch rounds allocations only. map() sees
        // exactly 3 + 6 GPU pages, with no CPU padding exposed to the GPU.
        if (ro.allocate(roBytes,36,true,16384) || rw.allocate(rwBytes,36,true,32768) ||
            !ro.mapping() || !rw.mapping() ||
            ((uintptr_t(ro.mapping()) | uintptr_t(rw.mapping())) & 0x3fff) ||
            ro.bytes()!=roBytes || rw.bytes()!=rwBytes ||
            a690::arena::arenaByteRangesOverlap(ro.mapping(),16384,rw.mapping(),32768))
            return -3;
        const unsigned wb=coherent?1u:0u, sh=coherent?3u:2u;
        if (!port.ready() || vm.map(&ro,0,base,ArmSmmu4KRead,wb,sh,&roHandle) ||
            !roHandle || !port.ready() ||
            vm.map(&rw,0,base+roBytes,ArmSmmu4KRead|ArmSmmu4KWrite,wb,sh,&rwHandle) ||
            !rwHandle || rwHandle==roHandle || !port.ready()) return -4;
        struct Context { Probe &probe; Port &port; uint64_t base; } ctx{*this,port,base};
        runner::A690CanaryRunnerRequest request{};
#if GK3_NM_KERNEL
        request.computeOnly = computeOnly;
#endif
        request.roCpu = static_cast<uint8_t *>(ro.mapping());
        request.rwCpu = static_cast<uint8_t *>(rw.mapping());
        request.roSize = roBytes; request.rwSize = rwBytes;
        request.roIova = base; request.rwIova = base+roBytes;
        request.workspace = &work;
        request.submitContext = &ctx;
        request.submitIb1 = [](void *cookie,uint64_t ib,uint32_t words,uint32_t *seq) -> int {
            auto &c = *static_cast<Context *>(cookie);
            auto &p = c.probe;
            auto &io = c.port;
            auto &q = io.ring;
            if (!seq || ib != c.base || !io.ready() || q.completedFence()!=p.previous)
                return p.error = -5;
            const auto *cmd = p.packet(words);
            if (!cmd || cmd[1]!=uint32_t(ib) || cmd[2]!=uint32_t(ib>>32) || cmd[3]!=words)
                return p.error = -6;
            // publishForDevice cleans RO and cleans+invalidates RW with DSBs.
            // Always maintain executable IB/code. In the data qualifier,
            // both the compute and graphics output must pass on WB-IS.
            if (p.ro.publishForDevice(0,roBytes,false) ||
                (!p.coherent && p.rw.publishForDevice(0,rwBytes,true)) || !io.ready()) return p.error = -7;
            if(p.coherent)__atomic_thread_fence(__ATOMIC_SEQ_CST);
            // NM1 reuses the NM0 IB and shader IOVAs. Use the same A6xx
            // UCHE + CCU invalidation prologue as NativeAdrenoSubmit.
            // Plain submit() is reserved for CP bring-up.
            if (q.submitFramed(cmd,compute::kCanaryRingDwords,seq) || !*seq || *seq != p.previous+1)
                return p.error = -8;
            p.observed = 0;
            auto rc = q.wait(*seq,&io.clock,200000,&p.observed);
            if (rc == NativeAdrenoRingFenceTimeout) {
                p.error = -9;
                return runner::kA690CanarySubmitTimedOut;
            }
            if (rc != NativeAdrenoRingFenceComplete || p.observed!=*seq ||
                q.completedFence()!=*seq || !io.ready()) return p.error = -10;
            if(p.coherent)__atomic_thread_fence(__ATOMIC_SEQ_CST);
            if ((!p.coherent && p.rw.acquireDeviceWrites(0,rwBytes)) || !io.ready()) return p.error = -11;
            p.previous = *seq;
            ++p.completed;
            return runner::kA690CanarySubmitOk;
        };
        const bool bad=runner::runA690CanaryRunner(request,&result) != runner::A690CanaryRunnerStatus::Ok ||
            completed!=(computeOnly ? 1U : 2U) || error ||
            (computeOnly && (result.nm1!=runner::A690CanaryNm1Code::NotRun ||
                             result.fenceSeq[1] || result.ibDwords[1]));
        if(bad && (!coherent || error || !completed || ring.completedFence()!=previous))
            return error ? error : -12;
        if (coherent && rw.publishForDevice(0,rwBytes,true)) return -13;
        if (!port.ready() || vm.unmap(rwHandle) || !port.ready() || vm.unmap(roHandle) ||
            !port.ready()) return -13;
        if (rw.release() || ro.release()) return -14;
        retired=true;
        return bad ? -12 : 0;
    }
};
} // namespace gaokun::nm
