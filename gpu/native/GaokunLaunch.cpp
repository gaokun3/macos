// SPDX-License-Identifier: BSD-2-Clause-Patent
// One cold-boot path for a platform service holding the exclusive hardware
// leases. It must run on a worker thread with all backing objects pinned.
#include "GaokunKit.h"
#include "GaokunCp.h"

#if GK3_DEVICE
extern "C" void gaokun_gpu_log(const char *,...) __attribute__((format(printf,1,2)));
#endif
namespace gaokun {
namespace {
Platform &board(void *ctx) { return *static_cast<Platform *>(ctx); }
bool healthy(Platform &p) {
    return p.device && p.held && p.clocksAllowed && p.rsc.stage == Rsc::Ready &&
           p.device->retain && p.device->gx.gx_on && !p.device->poisoned &&
           !p.device->owner.healthy(&p);
}
int synchronize(void *ctx) {
    auto &p = board(ctx);
    return healthy(p) ? p.io[7].barrier(p.io[7].cookie) : -1;
}
int writeReg(void *ctx, uint32_t reg, uint32_t value) {
    auto &p = board(ctx);
    auto &io = p.io[7];
    if (!p.gpuAllowed || reg >= 0x10000 || !healthy(p)) return -1;
    return io.write32(io.cookie, size_t(reg)*4, value);
}
int readReg(void *ctx, uint32_t reg, uint32_t *v) {
    auto &p = board(ctx);
    auto &io = p.io[7];
    if (!p.gpuAllowed || reg >= 0x10000 || !healthy(p) ||
        io.read32(io.cookie, size_t(reg)*4, v)) return -1;
    return synchronize(ctx);
}
int fenceStatus(void *ctx, int clear, uint32_t *value) {
    auto &p = board(ctx);
    const auto &o = p.device->owner;
    if (clear || !healthy(p)) return -1;
    return o.read32(o.cookie, Window::Gmu, 0x9313 * 4, value);
}
int syncMemory(Platform &p, const volatile uint32_t *mem, size_t n, bool cpu) {
    if (!healthy(p) || !mem) return -1;
    auto &cmd = p.device->in.command;
    uintptr_t ptr = uintptr_t(mem), start = uintptr_t(cmd.cpu);
    if (ptr < start || ptr - start >= cmd.bytes || n > cmd.bytes - (ptr - start)) return -1;
    const size_t offset = ptr - start;
    if (!((offset == fenceVa - ringVa && n == 4096) ||
          (offset == scratchVa - ringVa && n == 4096) ||
          (!cpu && offset == 0 && n == 32768) ||
          (!cpu && offset == sqeVa - ringVa && n == 0xb000))) return -1;
    Span s{static_cast<uint8_t *>(cmd.cpu) + offset, cmd.pa + offset, n};
    return cpu ? p.acquireCpu(p.cookie, &s) : p.publish(p.cookie, &s);
}
int publish(void *ctx, const volatile uint32_t *m, size_t n) {
    return syncMemory(board(ctx), m, n, false);
}
int acquire(void *ctx, volatile uint32_t *m, size_t n) {
    return syncMemory(board(ctx), m, n, true);
}
uint64_t now(void *ctx) {
    auto &p = board(ctx);
    const auto &o = p.device->owner;
    uint64_t us = 0;
    if (o.nowUs(o.cookie, &us)) p.device->poisoned = 1;
    return us;
}
int idle(void *ctx) {
    auto &p = board(ctx);
    const auto &o = p.device->owner;
    return healthy(p) ? o.waitUs(o.cookie, 10) : -1;
}
const NativeAdrenoRingClock timer(Platform &p) { return {&p, now, idle}; }
int observe(Platform &p) {
    if (!healthy(p)) return -1;
    Device &d = *p.device;
    for (auto &b : d.bank) {
        if (ArmSmmu4KObserveOwnedStreams(&d.lease.io, &b.state, &b.ctx, &b.report))
            return -1;
    }
    return 0;
}
int confirm(void *ctx, const Device &d) {
    auto &p = board(ctx);
    if (p.device != &d || observe(p) || p.confirmIdle(p.cookie)) return -90;
    if (d.owner.arm(&p, Step::CpPrepare)) return -94;
    p.gpuAllowed = 1;
    return 0;
}
int zap(void *ctx, const Device &d, NativeAdrenoRing &ring) {
    auto &p = board(ctx);
    if (p.device != &d || observe(p)) return -91;
#if GK3_DEVICE
    // Gaokun3's live device tree sets zap-shader status="disabled";
    // Linux a6xx_hw_init uses RBBM_SECVID_TRUST_CNTL (0xf400) = 0 instead of PAS.
    (void)ring;
    constexpr uint32_t secvidTrustCntl = 0xf400u;
    uint32_t before = UINT32_MAX, after = UINT32_MAX;
    if (readReg(ctx, secvidTrustCntl, &before)) return -95;
    if (before != 0 && writeReg(ctx, secvidTrustCntl, 0)) return -96;
    if (readReg(ctx, secvidTrustCntl, &after)) return -97;
    gaokun_gpu_log("CP init submitted=%u completed=%u, SECVID_TRUST_CNTL %x->%x",
                   d.cpSubmissions, d.cpCompleted, before, after);
    if (after != 0 || observe(p)) return -98;
    p.zap.stage = Zap::TrustCleared;
    return 0;
#else
    if (int rc = authenticate(d, p.zap)) return rc;
    // Linux a6xx_hw_init, only following successful signed GPU PAS auth.
    uint32_t cmd[2] = {}, fence = 0, seen = 0;
    const auto clock = timer(p);
    if (p.zap.stage != Zap::Verified || observe(p) ||
        AdrenoPM4Type7(0x66, 1, cmd) || ring.submit(cmd, 2, &fence) ||
        ring.wait(fence, &clock, 200000, &seen) != NativeAdrenoRingFenceComplete ||
        !fence || seen != fence || observe(p)) return -92;
    return 0;
#endif
}
} // namespace
#if GK3_DEVICE
int startDesktop(Platform &,Cp &,NativeAdrenoRingClock,int (*)(void *,uint32_t,uint32_t *));
int publishDesktop(Platform &p,Cp &cp) {
    if(observe(p)) return -218;
    return startDesktop(p,cp,timer(p),readReg);
}
#endif
Failure startHardware(Device &d, Platform &p, Cp &cp) {
    if (d.step != Step::Prepared || p.held || p.device || p.gpuAllowed ||
        p.zap.stage != Zap::Empty || p.rsc.stage != Rsc::Idle) return Failure::State;
    if (!p.reserve || !p.healthy || !p.publish || !p.acquireCpu ||
        !p.confirmIdle || !p.zap.pas || !p.zap.stageAndUnmap) return Failure::NoOwner;
    p.device = &d;
    if (auto rc = startKit(d, p); rc != Failure::None) return rc;
#if GK3_DEVICE
    gaokun_gpu_log("GMU HFI ack=%x GX=%u",unsigned(d.start.protocol.acknowledged_stages),unsigned(d.gx.gx_on));
#endif
    const CpPlatform ops{{&p, writeReg, readReg, synchronize, &p, fenceStatus},
                         {&p, publish, acquire}, timer(p), confirm, zap};
    if (auto rc = startCp(d, cp, ops); rc != Failure::None) {
        stopEvents(p.events);
        p.gpuAllowed = 0;
        d.poisoned = 1;
        return d.error = rc;
    }
    if (observe(p)) {
        stopEvents(p.events);
        p.gpuAllowed = 0;
        d.poisoned = 1;
        d.detail = -93;
        return d.error = Failure::Smmu;
    }
    return Failure::None;
}
} // namespace gaokun
