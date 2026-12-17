// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private A690 boot path. No device matching, userspace entry point or automatic startup.
#include "GaokunA690.h"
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
        l.io.register_bytes != 0x20000 || l.asids[0] == l.asids[1] || l.cmdDb.bytes != 0x20000 ||
        !verifyCmdDb(l.cmdDb.data, l.cmdDb.bytes))
        return false;
    for (unsigned i = 0; i < 12; i++) {
        if (l.slots[i] >= 128)
            return false;
        for (unsigned j = 0; j < i; j++)
            if (l.slots[j] == l.slots[i])
                return false;
    }
    for (unsigned n = 0; n < 2; n++) {
        Bank &b = d.bank[n];
        if (!l.asids[n] || l.asids[n] > 255 || b.ctx.lower != &b.cfg || b.ctx.lower_tables != &b.tables)
            return false;
        b.ctx.asid = l.asids[n];
        for (unsigned k = 0; k < b.count; k++)
            b.routes[k].slot = l.slots[(n ? 8 : 0) + k];
    }
    return true;
}
int observe(Device &d) {
    for (auto &b : d.bank) {
        if (health(d))
            return -10;
        int rc = ArmSmmu4KObserveStreams(&d.lease.io, &b.state, &b.ctx, &b.report);
        if (rc)
            return rc;
    }
    return 0;
}
int activate(Device &d) {
    auto &io = d.lease.io;
    // Check all 12 faulting slots before changing either bank.
    for (unsigned n = 0; n < 2; n++) {
        auto &b = d.bank[n];
        if (health(d))
            return -11;
        if (int rc = ArmSmmu4KCheckFaultedStreams(&io, b.routes, b.count, n, &b.report))
            return rc;
    }
    const Span *spans[] = {&d.in.pt[0], &d.in.pt[1], &d.in.heap, &d.in.command};
    for (auto *s : spans)
        if (health(d) || d.owner.publish(d.owner.cookie, s))
            return -12;
    for (unsigned n = 0; n < 2; n++) {
        auto &b = d.bank[n];
        if (health(d))
            return -13;
        if (int rc = ArmSmmu4KProgramDisabledContext(&io, n, &b.ctx, 10000, &b.program))
            return rc;
        b.ctx.id0 = b.program.id0;
        b.ctx.id2 = b.program.id2;
    }
    for (unsigned n = 0; n < 2; n++) {
        auto &b = d.bank[n];
        if (health(d))
            return -14;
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
// The caller must own the global configuration lock and supply a stable,
// quiesced device. An uncertain transaction is never restarted.
Failure start(Device &d, const Owner &owner) {
    if (d.step != Step::Prepared || d.retain || d.poisoned)
        return Failure::State;
    if (!owner.claim || !owner.healthy || !owner.power || !owner.publish || !owner.read32 ||
        !owner.write32 || !owner.barrier || !owner.nowUs || !owner.waitUs)
        return Failure::NoOwner;
    d.step = Step::Claim;
    d.owner = owner;
    if (int rc = owner.claim(owner.cookie, &d.in, &d.lease))
        return halt(d, Failure::Ownership, rc);
    d.claimed = d.retain = 1;
    if (health(d) || !bind(d))
        return halt(d, Failure::Ownership);
    d.step = Step::Power;
    if (int rc = owner.power(owner.cookie, &d.request, &d.grant))
        return halt(d, Failure::Rails, rc);
    // Only proceed after the owner confirms the aggregate floor, not merely
    // that a vote was enqueued. Inadequate grants stop before the first clock write.
    const auto &g = d.grant;
    const auto &req = d.request;
    if (g.gfx < req.gfx_index || g.cx < req.cx_index || g.mx < req.mx_index || g.peakKbps < req.peak_kbps ||
        g.mc0 < req.bcm[0].peak || g.sh0 < req.bcm[1].peak ||
        (g.acv & req.bcm[2].peak) != req.bcm[2].peak || health(d))
        return halt(d, Failure::Rails, -15);
    d.step = Step::Clocks;
    Clocks clocks{d};
    if (int rc = clocks.adreno_gpucc_init())
        return halt(d, Failure::Clock, rc);
    if (d.poisoned || clocks.adreno_gpucc_validate_runtime() || health(d))
        return halt(d, Failure::Clock);
    d.step = Step::Translation;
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
    d.step = Step::Gx;
    if (int rc = A690GmuPowerGx(&d.gmu, 1, &d.gx))
        return halt(d, Failure::Graphics, rc);
    if (!d.gx.gx_on || clocks.adreno_gpucc_gx_clk_enable() || health(d) || observe(d))
        return halt(d, Failure::Graphics);
    d.step = Step::GxReady;
    return Failure::None;
}
} // namespace gaokun
