// SPDX-License-Identifier: MIT
// Host-only tests of the real ring with simulated register and memory responses.
// These exercise failure transitions, not hardware. See gpu/msm_scratch.c for p12.
#include "GaokunCp.h"
#include <cassert>
#include <cstdio>
#include <cstring>

namespace {
using namespace gaokun;
enum Mode { Good, BadSqe, BadBase, LostInit, Denied, LostTrial, Stale, Corrupt, Fault };
Mode mode;
alignas(16384) uint32_t pool[commandBytes / 4];
uint8_t fw[43292];
uint32_t regs[0x900], kicks;
bool authenticated;
uint64_t tick;

int ok(void *) { return 0; }
int health(void *) { return mode == Fault && kicks == 2 ? -1 : 0; }
int status(void *, int clear, uint32_t *value) {
    assert(!clear);
    *value = 0;
    return 0;
}
int readReg(void *, uint32_t reg, uint32_t *value) {
    assert(reg < 0x900);
    *value = regs[reg] ^ (reg == 0x831 && mode == BadBase);
    return 0;
}
int writeReg(void *, uint32_t reg, uint32_t value) {
    assert(reg < 0x900);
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
    for (auto variant : {Good, BadSqe, BadBase, LostInit, Denied, LostTrial, Stale, Corrupt, Fault}) {
        mode = variant;
        kicks = 0;
        tick = 0;
        authenticated = false;
        memset(regs, 0, sizeof regs);
        memset(pool, 0, sizeof pool);
        if (mode == BadSqe) pool[(sqeVa - ringVa) / 4] = 1;
        Cp cp;
        Device d{};
        const CpPlatform p{{nullptr, writeReg, readReg, ok, nullptr, status},
                           {nullptr, publish, acquire}, {nullptr, clockUs, ok}, prepareGx, auth};
        assert(startCp(d, cp, p) == Failure::State);
        d.step = Step::GxReady;
        d.gx.gx_on = d.retain = d.claimed = 1;
        d.owner.healthy = health;
        d.in.sqe = {fw, sizeof fw};
        d.in.command = {pool, 0x10000000, sizeof pool};
        CpPlatform missing = p;
        missing.authenticateZap = nullptr;
        assert(startCp(d, cp, missing) == Failure::NoOwner && !kicks && !regs[0x830]);
        auto result = startCp(d, cp, p);
        unsigned expected = mode == BadSqe || mode == BadBase ? 0 :
                            mode == LostInit || mode == Denied ? 1 : 2;
        assert(kicks == expected && d.cpSubmissions == expected && d.retain);
        if (mode == Good) {
            assert(result == Failure::None && d.step == Step::CpVerified && d.cpCompleted == 2);
        } else {
            assert(result == Failure::Runtime && d.poisoned && d.step != Step::CpVerified);
            if (mode == Stale) assert(cp.check.dst_errors == 64);
            if (mode == Corrupt) assert(cp.check.guard_errors == 1);
            if (mode == LostTrial) assert(d.cpCompleted == 1);
            if (mode == Denied) assert(d.detail == -41);
        }
        assert(startCp(d, cp, p) == Failure::State && kicks == expected);
    }
    puts("PASS host-only CP init, two fences, 8 failures, no replay");
}
