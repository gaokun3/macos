// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private A690 boot path. No device matching, userspace entry point or automatic startup.
#include "GaokunA690.h"
#if GK3_DEVICE
#include "GaokunDesktop.h"
#endif
namespace gaokun {
namespace {
int health(Device &d) { return !d.claimed || d.poisoned || d.owner.healthy(d.owner.cookie); }
int fail(Device &d, int code) {
    d.poisoned = 1;
    if (!d.detail)
        d.detail = code;
    return -1;
}
int read(Device &d, Window block, size_t at, uint32_t &value) {
    if (health(d) || d.owner.read32(d.owner.cookie, block, at, &value))
        return fail(d, -1);
    return 0;
}
int write(Device &d, Window block, size_t at, uint32_t value) {
    if (health(d) || d.owner.write32(d.owner.cookie, block, at, value))
        return fail(d, -2);
    return 0;
}
int barrier(void *arg) {
    auto &d = *static_cast<Device *>(arg);
    return health(d) || d.owner.barrier(d.owner.cookie) ? fail(d, -3) : 0;
}
int waitUs(void *arg, unsigned us) {
    auto &d = *static_cast<Device *>(arg);
    return health(d) || d.owner.waitUs(d.owner.cookie, us) ? fail(d, -4) : 0;
}
int nowUs(void *arg, uint64_t *us) {
    auto &d = *static_cast<Device *>(arg);
    return health(d) || d.owner.nowUs(d.owner.cookie, us) ? fail(d, -5) : 0;
}
constexpr Window gmuBlock[] = {Window::Gmu, Window::Rscc, Window::Pdc};
constexpr size_t bytes[] = {A690_GMU_CORE_BYTES, A690_GMU_RSCC_BYTES, A690_GMU_PDC_BYTES};
int readGmu(void *arg, unsigned w, size_t at, uint32_t *value) {
    auto &d = *static_cast<Device *>(arg);
    if (w >= A690GmuWindows || (at & 3) || at > bytes[w] - 4 || !value)
        return fail(d, -6);
    return read(d, gmuBlock[w], at, *value);
}
int writeGmu(void *arg, unsigned w, size_t at, uint32_t value) {
    auto &d = *static_cast<Device *>(arg);
    if (w >= A690GmuWindows || (at & 3) || at > bytes[w] - 4)
        return fail(d, -7);
    return write(d, gmuBlock[w], at, value);
}

struct Clocks {
    Device &d;
    uint32_t reg(Window w, uint32_t off) {
        uint32_t value = 0;
        if ((off & 3) || off >= (w == Window::Gcc ? 0x80000 : 0x9000) || read(d, w, off, value) ||
            value == UINT32_MAX) {
            fail(d, -8);
            return 0;
        }
        return value;
    }
    void store(Window w, uint32_t off, uint32_t val) {
        if ((off & 3) || off >= (w == Window::Gcc ? 0x80000 : 0x9000)) {
            fail(d, -9);
            return;
        }
        if (!write(d, w, off, val))
            barrier(&d);
    }
    uint32_t adreno_gcc_read(uint32_t off) { return reg(Window::Gcc, off); }
    void adreno_gcc_write(uint32_t off, uint32_t v) { store(Window::Gcc, off, v); }
    uint32_t adreno_gpucc_read(uint32_t word) { return reg(Window::Gpucc, word * 4); }
    void adreno_gpucc_write(uint32_t word, uint32_t v) { store(Window::Gpucc, word * 4, v); }
    void adreno_mb() { barrier(&d); }
    void proc_nsleep_precise(unsigned ns) { waitUs(&d, (ns + 999) / 1000); }
    void slog(const char *, ...) {} // the first failing phase and code stay in Device
#include "Clock.inc"
};
bool bind(Device &d) {
    auto &l = d.lease;
    if (!l.io.read32 || !l.io.read64 || !l.io.write32 || !l.io.write64 || !l.io.barrier ||
        l.io.register_bytes != 0x20000 || (!l.resolve && !validLease(l.slots,l.asids)) || l.cmdDb.bytes != 0x20000 ||
        !verifyCmdDb(l.cmdDb.data, l.cmdDb.bytes))
        return false;
    for (unsigned n=0;n<2;++n) {
        Bank &b = d.bank[n];
        if (b.ctx.lower != &b.cfg || b.ctx.lower_tables != &b.tables || b.count != (n ? 1u : 2u))
            return false;
        b.ctx.asid = l.asids[n];
    }
    return true;
}

// The dedicated MMU-500 cannot be probed until its clock vote completes.
static int resolveSlots(Device &d) {
    auto &l=d.lease;
    if (l.resolve) {
        if (int rc=l.resolve(d)) return rc;
    }
    if (!validLease(l.slots,l.asids) || health(d)) return ArmSmmu4KBadRange;
    for (unsigned i=0;i<2;++i) d.bank[i].ctx.asid=l.asids[i];
    d.bank[0].routes[0].slot=l.slots[0];
    d.bank[0].routes[1].slot=l.slots[1];
    d.bank[1].routes[0].slot=l.slots[2];
    return 0;
}
struct Observation {
    unsigned bank=0;
    bool unhealthy=false;
};
int observe(Device &d,Observation *failure=nullptr) {
    unsigned index=0;
    for (auto &b : d.bank) {
        if (health(d)) {
            if(failure)*failure={index,true};
            return -10;
        }
        int rc = ArmSmmu4KObserveStreams(&d.lease.io, &b.state, &b.ctx, &b.report);
        if (rc) {
            if(failure)*failure={index,false};
            return rc;
        }
        ++index;
    }
    return 0;
}
// The upstream programming primitive checks just one bank at a time. A busy
// GMU bank must stop this transaction before modifying the graphics bank.
static int idleBanks(Device &d) {
    auto &io = d.lease.io;
    uint32_t id1 = 0, id2 = 0;
    if (io.read32(io.cookie, 0x24, &id1) || io.read32(io.cookie, 0x28, &id2))
        return ArmSmmu4KIoError;
    const size_t stride = size_t(1) << ((id1 >> 31) ? 16 : 12);
    const size_t pages = size_t(1) << (((id1 >> 28) & 7) + 1);
    if (2 * pages * stride > io.register_bytes || (id1 & 255) < 2 ||
        (id1 & 255) > pages || (id1 & 0xff0000))
        return ArmSmmu4KUnsupported;
    for (unsigned i = 0; i < 2; ++i) {
        auto cfg = d.bank[i].ctx;
        cfg.id0 = d.bank[i].report.id0;
        cfg.id2 = id2;
        ArmSmmu4KContextImage image{};
        if (int rc = ArmSmmu4KEncodeContext(&cfg, &image)) return rc;
        const size_t offset = (pages + i) * stride;
        uint32_t ctrl = 0, fsr = 0;
        if (health(d) || io.read32(io.cookie, offset, &ctrl) ||
            io.read32(io.cookie, offset + 0x58, &fsr)) return ArmSmmu4KIoError;
        if (ctrl & 1) return ArmSmmu4KBusy;
        if (fsr & 0xc00001feu) return ArmSmmu4KFault;
    }
    return io.barrier(io.cookie) ? ArmSmmu4KIoError : 0;
}
int activate(Device &d) {
    auto &io = d.lease.io;
    if (int rc=resolveSlots(d)) return rc;
    // Check the three masked FAULT routes before changing either bank.
    for (unsigned n = 0; n < 2; n++) {
        auto &b = d.bank[n];
        if (health(d))
            return -11;
        if (int rc = ArmSmmu4KCheckFaultedStreams(&io, b.routes, b.count, n, &b.report))
            return rc;
    }
    if (int rc = idleBanks(d)) return rc;
    const Span *spans[] = {&d.in.pt[0], &d.in.pt[1], &d.in.heap, &d.in.command};
    for (auto *s : spans)
        if (health(d) || d.owner.publish(d.owner.cookie, s))
            return -12;
    // Publication must not have changed descriptors or introduced aliases.
    if (int rc = auditTables(d, false)) return rc;
    for (unsigned n = 0; n < 2; n++) {
        auto &b = d.bank[n];
        if (health(d))
            return -13;
#if GK3_DEVICE
        if(n==0) {
            if(int rc=programDesktopBank(d))return rc;
            continue;
        }
#endif
        if (int rc = ArmSmmu4KProgramDisabledContext(&io, n, &b.ctx, 10000, &b.program))
            return rc;
        b.ctx.id0 = b.program.id0;
        b.ctx.id2 = b.program.id2;
    }
    // Both banks are programmed but no bus master is routed yet.
    if (int rc = auditTables(d, true)) return rc;
    for (unsigned n = 0; n < 2; n++) {
        auto &b = d.bank[n];
        if (health(d))
            return -14;
#if GK3_DEVICE
        if(n==0) {
            if(int rc=installDesktopRanges(d))return rc;
            continue;
        }
#endif
        if (int rc = ArmSmmu4KAttachStreams(&io, &b.state, b.routes, b.count, n, &b.ctx, &b.report))
            return rc;
    }
    return observe(d);
}
Failure halt(Device &d, Failure f, int code = 0) {
    fail(d, code);
    d.error = f;
    return f;
}
} // namespace
#if GK3_MAIN
// RPMh sleep retains the host's CX clocks, interconnect votes, stream
// ownership and firmware buffers. Never replay the cold lease acquisition.
bool restartGmu(Device &d);
extern "C" void gaokun_gpu_log(const char *,...) __attribute__((format(printf,1,2)));
// Preserve the original check order. Never read a second bank or
// query health again merely to explain a failed transition.
static bool resumePreflight(Device &d) {
    const auto reject=[&](const char *cause,int rc=0,int bank=-1) {
        gaokun_gpu_log("GPU resume preflight cause=%s rc=%d bank=%d step=%u detail=%d",
                       cause,rc,bank,unsigned(d.step),d.detail);
        return false;
    };
    if(!d.claimed)return reject("unclaimed");
    if(d.poisoned)return reject("poisoned");
    if(int rc=d.owner.healthy(d.owner.cookie))return reject("platform",rc);
    if(d.step!=Step::Gmu)return reject("step");
    if(!d.gmu.startup.completed)return reject("startup");
    if(d.gx.gx_on)return reject("gx-on");
    Observation failed{};
    if(int rc=observe(d,&failed))
        return reject(failed.unhealthy?"bank-health":"smmu",rc,int(failed.bank));
    return true;
}

bool restartGmu(Device &d) {
    // down() has verified the RSC stop with CX still held. This is a
    // firmware reload, not the initial acquisition of RSC and PDC.
    if(!resumePreflight(d))return false;
    d.gmu = {};
    d.gmu.rscc_stopped = 1;
    d.gmu.io = {&d, {bytes[0], bytes[1], bytes[2]}, readGmu, writeGmu, barrier};
    d.gmu.services = {&d, nowUs, waitUs};
    const A690GmuStartupLimits limits = {1000, 100, 100000, 400000};
    const auto rc=A690GmuColdStart(&d.gmu,&d.conf,&d.hfi,&limits,&d.start);
    constexpr unsigned expected = (1 << AdrenoHfiStagePerformance) | (1 << AdrenoHfiStageBandwidth) |
                                  (1 << AdrenoHfiStageCoreStart) | (1 << AdrenoHfiStageStart);
    const auto &r=d.start.load;
    gaokun_gpu_log("GPU resume GMU rc=%u phase=%u reset=%u ack=%x init=%x hfi=%x protocol=%u replies=%x detail=%d",
                   unsigned(rc),r.phase,r.reset_verified,r.rscc_ack,r.firmware_init_result,r.hfi_status,
                   unsigned(d.start.protocol_status),d.start.protocol.acknowledged_stages,d.detail);
    if (rc || !d.gmu.startup.completed || d.start.protocol.published_commands != 4 ||
        d.start.protocol.acknowledged_stages!=expected || observe(d))return false;
    d.step = Step::Gx;
    Clocks clocks{d};
    const auto gx=A690GmuPowerGx(&d.gmu,1,&d.gx);
    if (gx || !d.gx.gx_on || clocks.adreno_gpucc_gx_clk_enable() || health(d) || observe(d)) {
        gaokun_gpu_log("GPU resume GX rc=%u vote=%u on=%u detail=%d",
                       unsigned(gx),d.gx.vote_status,d.gx.gx_on,d.detail);
        return false;
    }
    d.step = Step::GxReady;
    return true;
}
#endif
// The caller must own the global configuration lock and supply a stable,
// quiesced device. An uncertain transaction is never restarted.
Failure start(Device &d, const Owner &owner) {
    if (d.step != Step::Prepared || d.retain || d.poisoned)
        return Failure::State;
    if (!owner.claim || !owner.healthy || !owner.power || !owner.publish || !owner.read32 ||
        !owner.write32 || !owner.barrier || !owner.nowUs || !owner.waitUs || !owner.arm)
        return Failure::NoOwner;
    d.step = Step::Claim;
    d.owner = owner;
    if (int rc = owner.claim(owner.cookie, &d.in, &d.lease))
        return halt(d, Failure::Ownership, rc);
    d.claimed = d.retain = 1;
    if (health(d) || !bind(d))
        return halt(d, Failure::Ownership);
    d.step = Step::Power;
    if (int rc = owner.power(owner.cookie, Vote::Rails, &d.request, &d.grant))
        return halt(d, Failure::Rails, rc);
    const auto &g = d.grant;
    const auto &req = d.request;
    auto rails = [&]() {
        return g.gfx >= req.gfx_index && g.cx >= req.cx_index && g.mx >= req.mx_index;
    };
    if (!rails() || health(d))
        return halt(d, Failure::Rails, -15);
    d.step = Step::Clocks;
    Clocks clocks{d};
    if (int rc = clocks.adreno_gpucc_init())
        return halt(d, Failure::Clock, rc);
    if (d.poisoned || health(d))
        return halt(d, Failure::Clock);
    // a6xx_gmu_resume: the NoC branches must exist before the bandwidth
    // request. Validate their running state only after the RSC acknowledges.
    d.step = Step::Bandwidth;
    d.grant.peakKbps = d.grant.mc0 = d.grant.sh0 = d.grant.acv = 0;
    if (int rc = owner.power(owner.cookie, Vote::Bandwidth, &d.request, &d.grant))
        return halt(d, Failure::Rails, rc);
    if (!rails() || g.peakKbps < req.peak_kbps || g.mc0 < req.bcm[0].peak ||
        g.sh0 < req.bcm[1].peak || (g.acv & req.bcm[2].peak) != req.bcm[2].peak || health(d))
        return halt(d, Failure::Rails, -15);
    if (clocks.adreno_gpucc_validate_runtime() || d.poisoned || health(d))
        return halt(d, Failure::Clock);
    d.step = Step::Translation;
    if (int rc = owner.arm(owner.cookie, d.step)) return halt(d, Failure::Ownership, rc);
    if (int rc = activate(d))
        return halt(d, Failure::Smmu, rc);
    d.step = Step::Gmu;
    d.gmu.io = {&d, {bytes[0], bytes[1], bytes[2]}, readGmu, writeGmu, barrier};
    d.gmu.services = {&d, nowUs, waitUs};
    const A690GmuStartupLimits limits = {1000, 100, 100000, 400000};
    if (int rc = A690GmuColdStart(&d.gmu, &d.conf, &d.hfi, &limits, &d.start))
        return halt(d, Failure::Hfi, rc);
    constexpr unsigned expected = (1 << AdrenoHfiStagePerformance) | (1 << AdrenoHfiStageBandwidth) |
                                  (1 << AdrenoHfiStageCoreStart) | (1 << AdrenoHfiStageStart);
    if (d.start.protocol.published_commands != 4 || d.start.protocol.acknowledged_stages != expected ||
        !d.gmu.startup.completed || observe(d))
        return halt(d, Failure::Hfi);
    // Polling observed faults throughout cold start. GMU2HOST is now
    // configured to interrupt only on CM3 faults.
    if (int rc = owner.arm(owner.cookie, d.step)) return halt(d, Failure::Ownership, rc);
    d.step = Step::Gx;
    if (int rc = A690GmuPowerGx(&d.gmu, 1, &d.gx))
        return halt(d, Failure::Graphics, rc);
    if (!d.gx.gx_on || clocks.adreno_gpucc_gx_clk_enable() || health(d) || observe(d))
        return halt(d, Failure::Graphics);
    d.step = Step::GxReady;
    return Failure::None;
}
} // namespace gaokun
