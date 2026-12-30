// SPDX-License-Identifier: BSD-2-Clause-Patent
// Single ring, A6xx SQE. Follows Linux a6xx_hw_init and Pipa cpStart.
// Called only by a platform owner, never by the offline boot-arg path.
#include "GaokunCp.h"
#include "GaokunGpuIfpc.h"

namespace gaokun {
namespace {
constexpr uint32_t sqeBase = 0x830, sqeCtl = 0x808;
constexpr uint32_t timeoutUs = 200000;
static_assert(scratchVa == GK_SCRATCH_VA);
static_assert(fenceVa - ringVa == 32768 && fenceVa + 4096 <= scratchVa);
static_assert(scratchVa + GkPageWords * 4 <= sqeVa && sqeVa + 0xb000 <= ringVa + commandBytes);
} // namespace

Failure startCp(Device &d, Cp &cp, const CpPlatform &p) {
    auto &io = p.io;
    auto &cache = p.cache;
    auto &ring = cp.ring;
    if (d.step != Step::GxReady || d.error != Failure::None || !d.retain || !d.claimed ||
        d.poisoned || !d.gx.gx_on || !d.in.command.cpu ||
        (d.in.command.bytes != commandBytes && d.in.command.bytes != priority::bytes) ||
        !d.in.sqe.data || d.in.sqe.bytes != 43292 || cp.init.completed() || cp.init.poisoned() ||
        ring.poisoned() || ring.ringIova() || ring.submissions())
        return Failure::State;
    if (!d.owner.healthy || !io.read32 || !io.write32 || !io.barrier || !io.fence_status ||
        !cache.publish || !cache.acquire || !p.clock.now_us || !p.clock.idle ||
        !p.confirmIdle || !p.authenticateZap)
        return Failure::NoOwner;
    auto unhealthy = [&]() { return d.owner.healthy(d.owner.cookie) != 0; };
    auto stop = [&](int reason) {
        d.poisoned = 1;
        d.detail = reason;
        d.cpSubmissions = ring.submissions();
        d.cpCompleted = ring.completedFence();
        return d.error = Failure::Runtime;
    };
    auto *base = static_cast<uint8_t *>(d.in.command.cpu);
    auto *scratch = reinterpret_cast<volatile uint32_t *>(base + (scratchVa - ringVa));
    auto *fence = reinterpret_cast<volatile uint32_t *>(base + (fenceVa - ringVa));
    auto *pwrup = reinterpret_cast<volatile uint32_t *>(base + (pwrupVa - ringVa));
    auto *sqe = reinterpret_cast<volatile uint32_t *>(base + (sqeVa - ringVa));
    d.step = Step::CpPrepare;
    if (unhealthy() || gk_encode(&cp.batch)) return stop(-20);
    // The file's first word is a version, already stripped by prepare().
    const auto *code = reinterpret_cast<const volatile uint8_t *>(sqe);
    for (size_t i = 0; i < d.in.sqe.bytes - 4; ++i)
        if (code[i] != d.in.sqe.data[4 + i]) return stop(-21);
    if (cache.publish(cache.cookie, sqe, 0xb000) || io.barrier(io.cookie) || unhealthy())
        return stop(-22);
    if (int rc = p.confirmIdle(d.owner.cookie, d)) return stop(rc);
    if (int rc = configureGx(d, io)) return stop(rc);
    d.step = Step::CpRing;
    uint32_t lo = 0, hi = 0;
    if (unhealthy() || io.write32(io.cookie, sqeBase, uint32_t(sqeVa)) ||
        io.write32(io.cookie, sqeBase + 1, uint32_t(sqeVa >> 32)) || io.barrier(io.cookie) ||
        io.read32(io.cookie, sqeBase, &lo) || io.read32(io.cookie, sqeBase + 1, &hi) ||
        ((uint64_t(hi) << 32) | lo) != sqeVa) return stop(-23);
    if (unhealthy() || ring.attach(&io, &cache, base, fenceVa - ringVa, ringVa,
                                  base + (fenceVa - ringVa), 4096, fenceVa) ||
        ring.readPointer() || cache.publish(cache.cookie, fence, 4096) ||
        io.barrier(io.cookie)) return stop(-24);
    d.step = Step::CpInit;
    uint64_t pwrupIova = 0;
    if (A690GmuEnableIfpc || d.in.command.bytes == priority::bytes) {
        if (ifpc::buildA690PwrupReglist(io.read32, io.cookie, pwrup, 4096) ||
            cache.publish(cache.cookie, pwrup, 4096) || io.barrier(io.cookie) || unhealthy())
            return stop(-25);
        pwrupIova = pwrupVa;
    }
    if (unhealthy() || io.write32(io.cookie, sqeCtl, 1) || io.barrier(io.cookie)) return stop(-25);
    const NativeAdrenoCpInitConfig cfg{sqeVa, pwrupIova, 1, 6};
    if (unhealthy() || cp.init.run(&io, &ring, &cfg, &cp.initFence) || !cp.initFence)
        return stop(-26);
    d.cpSubmissions = ring.submissions();
    if (ring.wait(cp.initFence, &p.clock, timeoutUs, &cp.seen) != NativeAdrenoRingFenceComplete ||
        cp.seen != cp.initFence || unhealthy()) return stop(-27);
    d.cpCompleted = ring.completedFence();
    d.step = Step::CpZap;
    if (int rc = p.authenticateZap(d.owner.cookie, d, ring)) return stop(rc);
    if (ring.poisoned() || ring.outstanding() || unhealthy()) return stop(-28);

    d.step = Step::CpSubmit;
    gk_seed(scratch);
    if (cache.publish(cache.cookie, scratch, 4096) || io.barrier(io.cookie) || unhealthy())
        return stop(-29);
    if (ring.submit(cp.batch.words, GkWords, &cp.trialFence) || cp.trialFence <= cp.initFence)
        return stop(-30);
    d.cpSubmissions = ring.submissions();
    if (ring.wait(cp.trialFence, &p.clock, timeoutUs, &cp.seen) != NativeAdrenoRingFenceComplete ||
        cp.seen != cp.trialFence || unhealthy()) return stop(-31);
    d.cpCompleted = ring.completedFence();
    d.step = Step::CpReadback;
    if (cache.acquire(cache.cookie, scratch, 4096) || io.barrier(io.cookie) ||
        gk_verify(scratch, &cp.check) || unhealthy()) return stop(-32);
    d.step = Step::CpVerified;
    return Failure::None;
}
} // namespace gaokun
