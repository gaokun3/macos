// SPDX-License-Identifier: MIT
// Host-only tests of the real ring with simulated register and memory responses.
// These exercise failure transitions, not hardware. See gpu/msm_scratch.c for p12.
#include "GaokunCp.h"
#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
using namespace gaokun;
enum Mode { Good, BadSqe, BadBase, LostInit, Denied, LostTrial, Stale, Corrupt, Fault, BusyGx, TsbInUse, Protect, BadLayout };
Mode mode;
alignas(16384) uint32_t pool[commandBytes / 4];
uint8_t fw[43292];
uint32_t regs[0x10000], kicks;
bool authenticated;
uint64_t tick;

int ok(void *) { return 0; }
int health(void *) { return mode == Fault && kicks == 2 ? -1 : 0; }
int status(void *, int clear, uint32_t *value) {
    assert(!clear);
    *value = 0;
    return 0;
}
uint32_t gmu[0x9800];
int readGmu(void *, Window w, size_t off, uint32_t *v) {
    assert(w == Window::Gmu && !(off & 3) && off < sizeof gmu);
    *v = gmu[off/4];
    return 0;
}
int writeGmu(void *, Window w, size_t off, uint32_t v) {
    assert(w == Window::Gmu && !(off & 3) && off < sizeof gmu);
    gmu[off/4] = v;
    return 0;
}
int readReg(void *, uint32_t reg, uint32_t *value) {
    assert(reg < 0x10000);
    *value = regs[reg] ^ (reg == 0x831 && mode == BadBase);
    if ((reg == 0x87f && mode == Protect) || (reg == 0x8e08 && mode == BadLayout)) *value ^= 2;
    return 0;
}
int writeReg(void *, uint32_t reg, uint32_t value) {
    assert(reg < 0x10000);
    assert(reg != 0xf400 && reg != 0xf803 && (reg < 0xf800 || reg > 0xf802));
    if (reg == 0x808) {
        assert(regs[0x87f] == 0x80011c00 && regs[0x84f] == 11);
        assert(regs[0x8e08] == 0x816 && regs[0xb604] == 6 && regs[0xae02] == 0x26);
        assert(regs[0x534] == 1 && regs[0xe01] == 0x600000 && regs[0xae] == 0x8aa8aa82);
        assert(gmu[0x9309] == 0x20200 && gmu[0x80] == 1 && regs[0x38] == 0x03d0e242);
    }
    regs[reg] = value;
    if (reg != 0x807 || !value) return 0;
    uint32_t pos = regs[0x806];
    uint32_t event = 0;
    assert(!AdrenoPM4Type7(0x46, 4, &event));
    assert(regs[0x808] == 1 && value > pos + 7 && value < 8192);
    assert(pool[value-5] == event && pool[value-4] == 0x80000004 &&
           pool[value-3] == uint32_t(fenceVa + 4) && pool[value-2] == 1);
    ++kicks;
    assert(pool[value-1] == kicks);
    if (kicks == 1) {
        uint32_t init[9] = {0, 0x2f, 3, 0x20000000};
        assert(!AdrenoPM4Type7(0x48, 8, init));
        assert(value == 16 && !memcmp(pool, init, sizeof(init)));
        if (mode == LostInit) return 0;
    } else {
        assert(kicks == 2 && authenticated && value == pos + GkWords + 7);
        GkBatch b;
        assert(!gk_encode(&b) && !memcmp(pool + pos, b.words, sizeof b));
        if (mode == LostTrial) return 0;
        auto *page = pool + (scratchVa - ringVa) / 4;
        for (unsigned i = 0; i < GkPageWords; ++i) assert(page[i] == GK_GUARD);
        if (mode != Stale) {
            for (unsigned i = 0; i < 64; ++i) {
                page[GkSrc+i] = gk_pixel(i);
                page[GkDst+i] = gk_pixel((7 - i % 8) * 8 + i / 8);
            }
        }
        if (mode == Corrupt) page[GkDst - 1] ^= 1;
    }
    pool[(fenceVa - ringVa) / 4 + 1] = kicks;
    regs[0x806] = value;
    return 0;
}
int publish(void *, const volatile uint32_t *mem, size_t n) {
    assert(mem >= pool && mem + n / 4 <= pool + commandBytes / 4);
    return 0;
}
int acquire(void *cookie, volatile uint32_t *mem, size_t n) { return publish(cookie, mem, n); }
int prepareGx(void *, const Device &) { return 0; }
int auth(void *, const Device &, NativeAdrenoRing &ring) {
    assert(kicks == 1 && ring.completedFence() == 1);
    if (mode == Denied) return -41;
    authenticated = true;
    return 0;
}
uint64_t clockUs(void *) { return tick += 100000; }
} // namespace

void cpTests() {
    for (auto variant : {Good, BadSqe, BadBase, LostInit, Denied, LostTrial, Stale, Corrupt, Fault, BusyGx, TsbInUse, Protect, BadLayout}) {
        mode = variant;
        kicks = 0;
        tick = 0;
        authenticated = false;
        memset(regs, 0, sizeof regs);
        memset(gmu, 0, sizeof gmu);
        memset(pool, 0, sizeof pool);
        if (mode == BusyGx) regs[0x806] = 1;
        if (mode == TsbInUse) regs[0xf802] = 1;
        if (mode == BadSqe) pool[(sqeVa - ringVa) / 4] = 1;
        Cp cp;
        Device d{};
        const CpPlatform p{{nullptr, writeReg, readReg, ok, nullptr, status},
                           {nullptr, publish, acquire}, {nullptr, clockUs, ok}, prepareGx, auth};
        assert(startCp(d, cp, p) == Failure::State);
        d.step = Step::GxReady;
        d.gx.gx_on = d.retain = d.claimed = 1;
        d.owner.healthy = health;
        d.owner.read32 = readGmu;
        d.owner.write32 = writeGmu;
        d.in.sqe = {fw, sizeof fw};
        d.in.command = {pool, 0x10000000, sizeof pool};
        CpPlatform missing = p;
        missing.authenticateZap = nullptr;
        assert(startCp(d, cp, missing) == Failure::NoOwner && !kicks && !regs[0x830]);
        auto result = startCp(d, cp, p);
        unsigned expected = mode == BadSqe || mode == BadBase || mode >= BusyGx ? 0 :
                            mode == LostInit || mode == Denied ? 1 : 2;
        assert(kicks == expected && d.cpSubmissions == expected && d.retain);
        if (mode == Good) {
            assert(result == Failure::None && d.step == Step::CpVerified && d.cpCompleted == 2);
        } else {
            assert(result == Failure::Runtime && d.poisoned && d.step != Step::CpVerified);
            if (mode >= BusyGx) assert(!regs[0x830] && !regs[0x808]);
            if (mode == BusyGx || mode == TsbInUse) assert(!regs[0x8e08] && d.detail == -61);
            if (mode == Protect) assert(d.detail == -75);
            if (mode == BadLayout) assert(d.detail == -76);
            if (mode == Stale) assert(cp.check.dst_errors == 64);
            if (mode == Corrupt) assert(cp.check.guard_errors == 1);
            if (mode == LostTrial) assert(d.cpCompleted == 1);
            if (mode == Denied) assert(d.detail == -41);
        }
        assert(startCp(d, cp, p) == Failure::State && kicks == expected);
    }
    puts("PASS host-only CP init, GX and two fences, 12 failures, no replay");
}
