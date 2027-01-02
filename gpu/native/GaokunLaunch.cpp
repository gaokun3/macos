// SPDX-License-Identifier: BSD-2-Clause-Patent
// One cold-boot path for a platform service holding the exclusive hardware
// leases. It must run on a worker thread with all backing objects pinned.
#include "GaokunKit.h"
#include "GaokunCp.h"
#include "GaokunGpuIfpc.h"

#if GK3_DEVICE
#include <IOKit/IOLocks.h>
#include <mach/mach_time.h>
#if GK3_MAIN
#include <IOKit/IOLib.h>
#include <sys/errno.h>
#include <sys/sysctl.h>
extern "C" void     gaokun_dcvs_notify_policy(void);
extern "C" uint32_t gaokun_llcc_mode(void);
extern "C" void     gaokun_llcc_gpu_cold(int (*)(void *, uint32_t, uint32_t *),
                                         int (*)(void *, uint32_t, uint32_t), void *);
extern "C" void     gaokun_llcc_gpu_ifpc(int (*)(void *, uint32_t, uint32_t *), void *, uint32_t);
#endif
extern "C" void gaokun_gpu_log(const char *,...) __attribute__((format(printf,1,2)));
#endif
namespace gaokun {
namespace {
#if GK3_DEVICE
IOLock *gIfpcLock = nullptr;
ifpc::BurstLease gIfpcLease{};
Platform *gIfpcPlatform = nullptr;
NativeAdrenoRing *gIfpcRing = nullptr;
const volatile uint32_t *gIfpcFenceWord = nullptr;
uint32_t gIfpcActive = 0u;
uint32_t gIfpcArmErrs = 0u;
#if GK3_MAIN
uint32_t gLlccIfpcNeed = 0u;
int readRegRaw(void *ctx, uint32_t reg, uint32_t *v);
int writeRegRaw(void *ctx, uint32_t reg, uint32_t value);
#endif

uint64_t ifpcNowNs() {
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns;
}

bool ifpcAcquire(Platform &p) {
    IOLock *lock = __atomic_load_n(&gIfpcLock, __ATOMIC_ACQUIRE);
    if (!lock || !p.device) return false;
    IOLockLock(lock);
    const uint64_t nowNs = ifpcNowNs();
    const bool ok = gIfpcLease.acquire(nowNs, [&]() -> ifpc::OobSetOutcome {
        uint32_t wasOff = 0, polls = 0;
        const uint64_t t0 = ifpcNowNs();
        const A690GmuStatus st = A690GmuOobGpuSet(&p.device->gmu, &wasOff, &polls);
        const uint64_t t1 = ifpcNowNs();
        const uint32_t waitUs = (t1 >= t0) ? uint32_t((t1 - t0) / 1000ULL) : 0u;
        return {st == A690GmuSuccess, wasOff != 0u, waitUs, polls};
    });
#if GK3_MAIN
    const uint32_t gxOff = ok ? gIfpcLease.snapshot().gxWasOff : 0u;
#endif
    IOLockUnlock(lock);
#if GK3_MAIN
    if (__builtin_expect(__atomic_load_n(&gLlccIfpcNeed, __ATOMIC_RELAXED) != 0u, 0) &&
        ok && gxOff > 0u) {
        uint32_t expected = 1u;
        if (__atomic_compare_exchange_n(&gLlccIfpcNeed, &expected, 0u, false,
                                        __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) {
            // Caller already holds a live BurstLease ref (OOB held, GX awake).
            // Strictly read-only sample; never re-enters ifpcAcquire.
            gaokun_llcc_gpu_ifpc(readRegRaw, &p, gxOff);
        }
    }
#endif
    return ok;
}

void ifpcReleaseRef() {
    IOLock *lock = __atomic_load_n(&gIfpcLock, __ATOMIC_ACQUIRE);
    if (!lock) return;
    IOLockLock(lock);
    gIfpcLease.releaseRef(ifpcNowNs());
    IOLockUnlock(lock);
}
#endif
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
#if GK3_DEVICE
    if (__atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE)) {
        if (!ifpcAcquire(p)) return -1;
        int rc = io.write32(io.cookie, size_t(reg)*4, value);
        if (!rc) rc = io.barrier(io.cookie);
        ifpcReleaseRef();
        return rc;
    }
#endif
    return io.write32(io.cookie, size_t(reg)*4, value);
}
#if GK3_DEVICE && GK3_MAIN
int readRegRaw(void *ctx, uint32_t reg, uint32_t *v) {
    auto &p = board(ctx);
    auto &io = p.io[7];
    if (!p.gpuAllowed || reg >= 0x10000 || !healthy(p)) return -1;
    if (io.read32(io.cookie, size_t(reg)*4, v)) return -1;
    return synchronize(ctx);
}
int writeRegRaw(void *ctx, uint32_t reg, uint32_t value) {
    auto &p = board(ctx);
    auto &io = p.io[7];
    // Defense-in-depth: raw GPU write hook permits GBIF_SCACHE_CNTL0/1 ONLY.
    if (!p.gpuAllowed || (reg != 0x3c01u && reg != 0x3c02u) || !healthy(p)) return -1;
    if (io.write32(io.cookie, size_t(reg)*4, value)) return -1;
    return synchronize(ctx);
}
#endif
int readReg(void *ctx, uint32_t reg, uint32_t *v) {
    auto &p = board(ctx);
    auto &io = p.io[7];
    if (!p.gpuAllowed || reg >= 0x10000 || !healthy(p)) return -1;
#if GK3_DEVICE
    if (__atomic_load_n(&gIfpcActive, __ATOMIC_ACQUIRE)) {
        if (!ifpcAcquire(p)) return -1;
        int rc = io.read32(io.cookie, size_t(reg)*4, v);
        if (!rc) rc = synchronize(ctx);
        ifpcReleaseRef();
        return rc;
    }
#endif
    if (io.read32(io.cookie, size_t(reg)*4, v)) return -1;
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
    if (!((cmd.bytes==priority::bytes && ((offset==priority::fence && n==4096) ||
          (!cpu && offset==priority::ring && n==32768))) ||
          (offset == fenceVa - ringVa && n == 4096) ||
          (offset == scratchVa - ringVa && n == 4096) ||
          (!cpu && offset == pwrupVa - ringVa && n == 4096) ||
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
extern "C" void gaokun_flush_set_fence_word(const volatile uint32_t *);
int startDesktop(Platform &,Cp &,NativeAdrenoRingClock,int (*)(void *,uint32_t,uint32_t *));
// Must run single-threaded inside startDesktop() after boot bring-up / initPerProc
// quiesce the ring and strictly before native_adreno_publish(), publishPerfStats(),
// acc->registerService(), or publishing `desktop` to telemetry/DCVS threads.
void armIfpc(Platform &p, NativeAdrenoRing &ring) {
#if GK3_MAIN
    if (!A690GmuEnableIfpc || !p.device || !p.device->in.command.cpu) return;
    if (!healthy(p) || ring.poisonedAtomic()) {
        __atomic_fetch_add(&gIfpcArmErrs, 1u, __ATOMIC_RELAXED);
        gaokun_gpu_log("GMU IFPC arm failed (unhealthy/poisoned, boot OOB retained)");
        return;
    }
    const auto *fencePage = reinterpret_cast<const volatile uint32_t *>(
        static_cast<const uint8_t *>(p.device->in.command.cpu) + (fenceVa - ringVa));
    bool shadowOk = false;
    const IOReturn sr = ring.verifyShadowRptr(&shadowOk);
    IOLock *lock = IOLockAlloc();
    if (sr == kIOReturnSuccess && lock) {
        gIfpcPlatform = &p;
        gIfpcRing = &ring;
        gIfpcFenceWord = &fencePage[1];
        ring.enableIfpc(shadowOk);
        IOLockLock(lock);
        gIfpcLease.arm(ifpcNowNs());
        const uint32_t holdMs = gIfpcLease.idleHoldoffMs();
        IOLockUnlock(lock);
        __atomic_store_n(&gIfpcLock, lock, __ATOMIC_RELEASE);
        __atomic_store_n(&gIfpcActive, 1u, __ATOMIC_RELEASE);
        gaokun_gpu_log("GMU IFPC active (hyst=0x%x pwrup=%u shadowRptr=%u holdMs=%u)",
                       ifpc::kGmuInterFrameHyst, ifpc::kPwrupTotalCount, unsigned(shadowOk), holdMs);
    } else {
        if (lock) IOLockFree(lock);
        __atomic_fetch_add(&gIfpcArmErrs, 1u, __ATOMIC_RELAXED);
        gaokun_gpu_log("GMU IFPC arm failed (boot OOB retained)");
    }
#else
    (void)p;
    (void)ring;
#endif
}
CpPlatform runtimeCp(Platform &p);
CpPlatform runtimeCp(Platform &p) {
    return {{&p,writeReg,readReg,synchronize,&p,fenceStatus},
            {&p,publish,acquire},timer(p),confirm,zap};
}
int publishDesktop(Platform &p,Cp &cp) {
    if(observe(p)) return -218;
    if(p.device && p.device->in.command.cpu) {
        const auto *fencePage = reinterpret_cast<const volatile uint32_t *>(
            static_cast<const uint8_t *>(p.device->in.command.cpu) + (fenceVa - ringVa));
        gaokun_flush_set_fence_word(&fencePage[1]);
    }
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
#if GK3_DEVICE && GK3_MAIN
    if (gaokun_llcc_mode() >= 1u) {
        // Cold GX/CX are awake, gIfpcActive == 0, single-threaded bring-up.
        // Serializes after LLCC slice activation; writes 0x3c01/0x3c02 only for
        // gk-llcc>=2 when LLCC_GPU (SCID 12) is verified ACTIVE.
        gaokun_llcc_gpu_cold(readRegRaw, writeRegRaw, &p);
        __atomic_store_n(&gLlccIfpcNeed, 1u, __ATOMIC_RELEASE);
    }
#endif
    return Failure::None;
}
} // namespace gaokun

#if GK3_DEVICE
extern "C" bool gaokun_ifpc_active(void) {
    return __atomic_load_n(&gaokun::gIfpcActive, __ATOMIC_ACQUIRE) != 0u;
}

extern "C" void gaokun_ifpc_stats(gaokun::ifpc::BurstLeaseStats *out) {
    if (!out) return;
    IOLock *lock = __atomic_load_n(&gaokun::gIfpcLock, __ATOMIC_ACQUIRE);
    if (!lock) {
        *out = {};
        out->errs = __atomic_load_n(&gaokun::gIfpcArmErrs, __ATOMIC_RELAXED);
        return;
    }
    IOLockLock(lock);
    *out = gaokun::gIfpcLease.snapshot();
    IOLockUnlock(lock);
}

extern "C" void gaokun_ifpc_idle_tick(bool panelOff) {
    if (!__atomic_load_n(&gaokun::gIfpcActive, __ATOMIC_ACQUIRE))
        return;
    IOLock *lock = __atomic_load_n(&gaokun::gIfpcLock, __ATOMIC_ACQUIRE);
    if (!lock || !gaokun::gIfpcPlatform || !gaokun::gIfpcPlatform->device ||
        !gaokun::gIfpcRing || !gaokun::gIfpcFenceWord)
        return;
    IOLockLock(lock);
    auto &p = *gaokun::gIfpcPlatform;
    const bool okHealth = gaokun::healthy(p) && !gaokun::faulted(p.events) &&
                          !gaokun::gIfpcRing->poisonedAtomic();
    bool ringIdle = false;
    if (okHealth) {
        const uint32_t s1 = gaokun::gIfpcRing->lastSubmittedAtomic();
        __asm__ volatile("dsb ld" ::: "memory");
        const uint32_t done = *gaokun::gIfpcFenceWord;
        __asm__ volatile("dsb ld" ::: "memory");
        const uint32_t s2 = gaokun::gIfpcRing->lastSubmittedAtomic();
        ringIdle = (s1 == s2 && done == s1);
    }
    (void)gaokun::gIfpcLease.tryIdleRelease(
        gaokun::ifpcNowNs(), panelOff, ringIdle,
        [&]() { return A690GmuOobGpuClear(&p.device->gmu) == A690GmuSuccess; });
    IOLockUnlock(lock);
}

extern "C" uint32_t gaokun_ifpc_sleep_cap_ms(bool panelOff) {
    if (!__atomic_load_n(&gaokun::gIfpcActive, __ATOMIC_ACQUIRE))
        return 0u;
    IOLock *lock = __atomic_load_n(&gaokun::gIfpcLock, __ATOMIC_ACQUIRE);
    if (!lock) return 0u;
    IOLockLock(lock);
    const uint32_t cap = gaokun::gIfpcLease.sleepCapMs(gaokun::ifpcNowNs(), panelOff);
    IOLockUnlock(lock);
    return cap;
}

#if GK3_MAIN
extern "C" uint32_t gaokun_ifpc_get_hold_ms(void) {
    if (!__atomic_load_n(&gaokun::gIfpcActive, __ATOMIC_ACQUIRE))
        return 0u;
    IOLock *lock = __atomic_load_n(&gaokun::gIfpcLock, __ATOMIC_ACQUIRE);
    if (!lock) return 0u;
    IOLockLock(lock);
    const uint32_t ms = gaokun::gIfpcLease.idleHoldoffMs();
    IOLockUnlock(lock);
    return ms;
}

extern "C" int gaokun_ifpc_set_hold_ms(uint32_t ms) {
    if (ms < gaokun::ifpc::kMinIdleHoldoffMs || ms > gaokun::ifpc::kMaxIdleHoldoffMs)
        return EINVAL;
    if (!__atomic_load_n(&gaokun::gIfpcActive, __ATOMIC_ACQUIRE))
        return ENODEV;
    IOLock *lock = __atomic_load_n(&gaokun::gIfpcLock, __ATOMIC_ACQUIRE);
    if (!lock) return ENODEV;
    IOLockLock(lock);
    const bool ok = gaokun::gIfpcLease.setIdleHoldoffMs(ms);
    IOLockUnlock(lock);
    if (!ok) return EINVAL;
    gaokun_dcvs_notify_policy();
    return 0;
}

namespace {
int gaokun_ifpc_hold_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    int value = int(gaokun_ifpc_get_hold_ms()), changed = 0;
    const int error = sysctl_io_number(req, value, sizeof(value), &value, &changed);
    if (error || !changed) return error;
    if (value < int(gaokun::ifpc::kMinIdleHoldoffMs) ||
        value > int(gaokun::ifpc::kMaxIdleHoldoffMs))
        return EINVAL;
    return gaokun_ifpc_set_hold_ms(uint32_t(value));
}

int gaokun_ifpc_info_sysctl SYSCTL_HANDLER_ARGS {
#pragma unused(oidp, arg1, arg2)
    if (req->newptr) return EPERM;
    gaokun::ifpc::BurstLeaseStats st{};
    gaokun_ifpc_stats(&st);
    char text[224];
    const int n = snprintf(
        text, sizeof(text),
        "active=%u oob=%u holdMs=%u sets=%u clears=%u gxOff=%u errs=%u "
        "waitMaxUs=%u waitTotUs=%u pollsMax=%u skipBusy=%u",
        st.active, st.oobHeld, st.idleHoldoffMs, st.sets, st.clears, st.gxWasOff,
        st.errs, st.setWaitUsMax, st.setWaitUsTotal, st.setPollsMax, st.clearSkipsBusy);
    if (n <= 0) return EBUSY;
    if (size_t(n) >= sizeof(text)) return EOVERFLOW;
    return SYSCTL_OUT(req, text, size_t(n) + 1u);
}

SYSCTL_PROC(_kern, OID_AUTO, gaokun_ifpc_hold_ms, CTLTYPE_INT | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, gaokun_ifpc_hold_sysctl, "I",
            "A690 GMU IFPC BurstLease idle holdoff in ms (40..100, default 80; 0 if inactive)");
SYSCTL_PROC(_kern, OID_AUTO, gaokun_ifpc, CTLTYPE_STRING | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, gaokun_ifpc_info_sysctl, "A",
            "A690 GMU IFPC BurstLease state, holdoff, OOB transitions and wait telemetry");
} // namespace
#endif // GK3_MAIN
#endif
