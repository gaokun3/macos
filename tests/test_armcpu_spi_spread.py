#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests and mock-GICD ASan/UBSan replays for ArmCpu SPI E-cluster spreading."""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ARMCPU_DIR = ROOT / "board/gaokun3/patches/armcpu"
UPSTREAM_ARMCPU = ROOT / ".build/src/UniXNU/drivers/ArmCpu/ArmCpu.cpp"


class TestArmCpuSpiSpread(unittest.TestCase):
    def test_policy_header_under_asan_and_general_regs_only(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            harness = work / "spi_spread_host.cpp"
            harness.write_text(r"""
#include "GaokunSpiSpread.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

using namespace gaokun_spi;

int main() {
    const uint64_t aff8[8] = {0x000, 0x100, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700};
    const uint64_t boot = aff8[0];

    // 1. Protected lines (PPIs < 32, RSC DRV2 37, software SPI-IPI 1008..1015) ALWAYS stay on cpu0.
    for (uint32_t id : {0u, 27u, 31u, 37u, 1008u, 1009u, 1015u, 1019u}) {
        assert(isProtected(id));
        assert(!isSpreadEligible(id));
        assert(targetAffinity(id, true, 0xffu, aff8, boot) == boot);
    }

    // 2. Opt-out (enabled=false) keeps EVERY SPI on cpu0.
    for (uint32_t id : {165u, 173u, 206u, 240u, 261u, 332u, 336u, 337u, 704u, 705u, 712u, 713u, 835u, 842u}) {
        assert(isSpreadEligible(id));
        assert(targetAffinity(id, false, 0xffu, aff8, boot) == boot);
    }

    // 3. Early boot (only cpu0 online) keeps EVERY SPI on cpu0.
    for (uint32_t id : {165u, 173u, 206u, 240u, 261u, 332u, 704u, 835u}) {
        assert(targetAffinity(id, true, 0x01u, aff8, boot) == boot);
    }

    // 4. Full 8-core E-cluster online: GPU -> 0x100, Interactive -> 0x200, DMA -> 0x300, misc -> 0x000.
    for (uint32_t id : {332u, 336u, 337u, 704u, 705u, 712u, 713u}) {
        assert(targetAffinity(id, true, 0xffu, aff8, boot) == 0x100ULL);
    }
    for (uint32_t id : {165u, 240u, 261u, 835u, 842u}) {
        assert(targetAffinity(id, true, 0xffu, aff8, boot) == 0x200ULL);
    }
    for (uint32_t id : {173u, 206u}) {
        assert(targetAffinity(id, true, 0xffu, aff8, boot) == 0x300ULL);
    }
    assert(!isSpreadEligible(99u));
    assert(targetAffinity(99u, true, 0xffu, aff8, boot) == boot);

    // 5. 7-core COMPACTED fallback (cpu8.patch skips MPIDR 0x100 -> sequential logical IDs
    //    [0x000, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700] with mask 0x7f):
    //    DMA SPIs 173 & 206 MUST route to E-core 0x300, NEVER P-core 0x400!
    //    GPU & Interactive SPIs (incl. TLMM summary 240) MUST route to E-core 0x200!
    const uint64_t aff7Compact[8] = {0x000, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700, 0x000};
    for (uint32_t id : {332u, 336u, 337u, 704u, 705u, 712u, 713u}) {
        assert(targetAffinity(id, true, 0x7fu, aff7Compact, boot) == 0x200ULL);
    }
    for (uint32_t id : {165u, 240u, 261u, 835u, 842u}) {
        assert(targetAffinity(id, true, 0x7fu, aff7Compact, boot) == 0x200ULL);
    }
    for (uint32_t id : {173u, 206u}) {
        assert(targetAffinity(id, true, 0x7fu, aff7Compact, boot) == 0x300ULL);
    }

    // 6. 7-core sparse hole (cpu1 offline -> mask 0xfd): GPU falls back to 0x200, DMA stays 0x300.
    for (uint32_t id : {332u, 336u, 704u}) {
        assert(targetAffinity(id, true, 0xfdu, aff8, boot) == 0x200ULL);
    }
    for (uint32_t id : {173u, 206u}) {
        assert(targetAffinity(id, true, 0xfdu, aff8, boot) == 0x300ULL);
    }

    // 7. P-cluster only online (mask 0xf1 on 8-core, or 0x79 on compacted 7-core):
    //    peripheral SPIs NEVER route to P-cores (0x400..0x700)!
    for (uint32_t id : {165u, 173u, 206u, 240u, 332u, 704u, 835u}) {
        assert(targetAffinity(id, true, 0xf1u, aff8, boot) == boot);
        assert(targetAffinity(id, true, 0x79u, aff7Compact, boot) == boot);
    }

    puts("PASS gaokun_spi_spread_host");
    return 0;
}
""")
            exe = work / "spi_spread_host"
            subprocess.run([
                "clang++", "-std=c++17", "-O2", "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", ARMCPU_DIR, harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)
            # Kernel build uses -mgeneral-regs-only.
            subprocess.run([
                "clang++", "-std=c++17", "-O2", "-mgeneral-regs-only",
                "-Wall", "-Wextra", "-Werror", "-fsyntax-only",
                "-I", ARMCPU_DIR, "-x", "c++", "-",
            ], input='#include "GaokunSpiSpread.h"\nint main(){return gaokun_spi::isProtected(1008u);}\n',
               text=True, check=True)

    def test_armcpu_patch_stack_and_mock_gicd_replay_under_asan(self):
        patch = ARMCPU_DIR / "spi-spread.patch"
        self.assertTrue(patch.is_file())
        text = patch.read_text()
        self.assertIn("armcpu-spi-spread", text)
        self.assertIn("rebalanceSpisLocked", text)
        self.assertIn("savedRouters", text)
        self.assertIn("isSpreadEligible", text)
        self.assertIn("IOSimpleLockLockDisableInterrupt", text)
        self.assertIn("gSpiSpreadTimeouts", text)
        # Never bypass single-instruction read64/write64 MMIO helpers on GICD_IROUTER.
        self.assertIn("write64 (gDist, 0x6000 + 8 *", text)
        self.assertIn("read64 (gDist, 0x6000 + 8 *", text)

        if not UPSTREAM_ARMCPU.is_file():
            self.skipTest("pinned upstream ArmCpu.cpp not fetched in this offline tree")
        with tempfile.TemporaryDirectory() as tmp:
            stage = Path(tmp)
            shutil.copyfile(UPSTREAM_ARMCPU, stage / "ArmCpu.cpp")
            shutil.copyfile(ARMCPU_DIR / "GaokunSpiSpread.h", stage / "GaokunSpiSpread.h")
            for name in ("register-order", "gpu-exclusive", "gaokun-startup", "ordered-online", "cover-masked", "cpu8", "spi-spread", "wake-lines", "nap"):
                subprocess.run(
                    ["git", "apply", "--no-index", str(ARMCPU_DIR / f"{name}.patch")],
                    cwd=stage, check=True,
                )
            patched = (stage / "ArmCpu.cpp").read_text()
            self.assertIn('#include "GaokunSpiSpread.h"', patched)
            self.assertIn("intid != 165 && intid != 513", patched)
            self.assertIn("rebalanceSpisLocked ();", patched)

            # Extract the real patched functions directly from ArmCpu.cpp and compile a
            # mock-GICD replay under ASan/UBSan covering:
            # 1) 8-core and 7-core compacted ([0,0x200,0x300,0x400,...]) topology routing
            # 2) Concurrent IRQ-context armcpu_spi_mask(173, true) during rebalance RWP wait
            # 3) Concurrent armcpu_spi_mask(165, false) unmask during rebalance RWP wait
            # 4) Distributor RWP timeout recovery (with & without concurrent mask) + accounting
            # 5) Sleep-time router convergence gated on armcpu-spi-spread=1 and eligible SPIs
            s_lock = patched.index("static IOSimpleLock *gSpiMaskLock;")
            e_lock = patched.index("static IOLock *gSpiRegistrationLock;", s_lock)
            lock_code = patched[s_lock:e_lock]

            s_funcs = patched.index("static uint32_t spiSpreadOnlineState (uint64_t cpuAff[8])")
            e_funcs = patched.index("extern \"C\" IOReturn armcpu_spi_attach", s_funcs)
            funcs_code = patched[s_funcs:e_funcs]

            s_mask = patched.index("extern \"C\" IOReturn armcpu_spi_mask")
            e_mask = patched.index("extern \"C\" uint64_t armcpu_spi_count", s_mask)
            mask_code = patched[s_mask:e_mask]

            s_sleep_save = patched.index("  // Secondary cores are PSCI CPU_OFF during sleep;")
            e_sleep_save = patched.index("  for (unsigned w = 1; w < words; w++) { if (keep[w] != 0)", s_sleep_save)
            sleep_save_code = patched[s_sleep_save:e_sleep_save]

            s_sleep_rest = patched.index("  for (unsigned i = 0; i < savedRouterCount; i++) {")
            e_sleep_rest = patched.index("  for (unsigned w = 1; w < words; w++) { if (saved[w] != 0)", s_sleep_rest)
            sleep_rest_code = patched[s_sleep_rest:e_sleep_rest]

            # Replace inline dsb sy with host atomic fence so replay runs on any host architecture.
            def portable(code: str) -> str:
                return code.replace('__asm__ volatile ("dsb sy" ::: "memory");',
                                    '__atomic_thread_fence(__ATOMIC_SEQ_CST);')

            replay = stage / "gicd_replay.cpp"
            replay.write_text(
                r"""
#include "GaokunSpiSpread.h"
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <functional>
#include <string>

#define ARMCPU_SMP_SLOTS 8
#define ARMCPU_SPI_SLOTS 24
#define ARMCPU_SLEEP_SPI_WORDS 32
static constexpr uint32_t kIpiSpiBase = 1008U;

typedef int IOReturn;
typedef int IOInterruptState;
static constexpr IOReturn kIOReturnSuccess = 0;
static constexpr IOReturn kIOReturnNotReady = -1;
static constexpr IOReturn kIOReturnBadArgument = -2;
static constexpr IOReturn kIOReturnExclusiveAccess = -3;
static constexpr IOReturn kIOReturnNoResources = -4;
static constexpr IOReturn kIOReturnTimeout = -5;
static constexpr IOReturn kIOReturnNotFound = -6;

enum cluster_type_t { CLUSTER_TYPE_E = 0, CLUSTER_TYPE_P = 1 };
struct ml_topology_cpu { uint32_t phys_id; cluster_type_t cluster_type; };
struct ml_topology_info_t { unsigned num_cpus; ml_topology_cpu cpus[8]; };
static ml_topology_info_t gTopo{};
static const ml_topology_info_t *ml_get_topology_info(void) { return &gTopo; }
static cluster_type_t clusterType(uint32_t physical) {
    for (unsigned i = 0; i < gTopo.num_cpus; ++i) {
        if (gTopo.cpus[i].phys_id == physical) return gTopo.cpus[i].cluster_type;
    }
    return CLUSTER_TYPE_E;
}

struct IOLock { int locked = 0; };
struct IOSimpleLock { int locked = 0; };
static IOLock gRegLockObj{};
static IOLock *spiRegistrationLock(void) { return &gRegLockObj; }
static void IOLockLock(IOLock *l) { assert(!l->locked); l->locked = 1; }
static void IOLockUnlock(IOLock *l) { assert(l->locked); l->locked = 0; }
static IOSimpleLock *IOSimpleLockAlloc(void) { return new IOSimpleLock(); }
static void IOSimpleLockFree(IOSimpleLock *l) { delete l; }
static IOInterruptState IOSimpleLockLockDisableInterrupt(IOSimpleLock *l) {
    assert(!l->locked); l->locked = 1; return 1;
}
static void IOSimpleLockUnlockEnableInterrupt(IOSimpleLock *l, IOInterruptState s) {
    assert(l->locked && s == 1); l->locked = 0;
}

struct OSString {
    std::string s;
    static OSString *withCString(const char *p) { return new OSString{p ? p : ""}; }
    void release() { delete this; }
};
struct MockController {
    std::string lastProp;
    void setProperty(const char *k, OSString *v) {
        if (k && !strcmp(k, "GaokunSpiSpread") && v) lastProp = v->s;
    }
};
static MockController gCtrlObj{};
static MockController *gController = &gCtrlObj;
static void IOLog(const char *, ...) {}

struct ArmCpuSpi { uint32_t id; void (*handler)(void *); void *context; volatile uint64_t count; };
struct ArmCpuCoreStats { uint32_t deviceInterrupts; };
static ArmCpuSpi gSpi[ARMCPU_SPI_SLOTS];
static uint32_t gSpiRoutes[1024];
static volatile uint32_t gSpiUsed = 0;
static uint64_t gBootAffinity = 0;
static bool gSpiSpread = true;
static volatile uint32_t gSpiSpreadReady = 0;
static volatile uint32_t gSpiSpreadTimeouts = 0;
static uint8_t gSpiDesiredEn[1024];
static uint8_t gSpiRebalancing[1024];
static ArmCpuCoreStats gCore[8];
static volatile uint32_t armcpu_gic_ready = 1;
static volatile uint32_t armcpu_smp_step[8];
static volatile uint32_t armcpu_smp_fail[8];
static volatile uint32_t armcpu_smp_mpidr[8];

// Mock GICD distributor memory (0x0000..0x8000): ISENABLER/ICENABLER semantics + IROUTER tracking.
struct MockGicd {
    uint32_t typer = 31; // (31+1)*32 = 1024 lines
    uint32_t group[32] = {};
    uint32_t enable[32] = {};
    uint8_t  prio[1024] = {};
    uint32_t cfg[64] = {};
    uint64_t router[1024] = {};
    unsigned routerWrites = 0;
    unsigned enableWritesWhileRebal = 0;
    uint32_t activeRebalWatchId = 0;
} gMockDist;
static uintptr_t gDist = 1;

static uint32_t read32(uintptr_t, unsigned off) {
    if (off == 4) return gMockDist.typer;
    if (off >= 0x80 && off < 0x100) return gMockDist.group[(off - 0x80) / 4];
    if (off >= 0x100 && off < 0x180) return gMockDist.enable[(off - 0x100) / 4];
    if (off >= 0xc00 && off < 0xd00) return gMockDist.cfg[(off - 0xc00) / 4];
    return 0;
}
static uint8_t read8(uintptr_t, unsigned off) {
    if (off >= 0x400 && off < 0x800) return gMockDist.prio[off - 0x400];
    return 0;
}
static uint64_t read64(uintptr_t, unsigned off) {
    assert(off >= 0x6000 && off < 0x8000 && ((off - 0x6000) % 8 == 0));
    return gMockDist.router[(off - 0x6000) / 8];
}
static void write8(uintptr_t, unsigned off, uint8_t v) {
    if (off >= 0x400 && off < 0x800) gMockDist.prio[off - 0x400] = v;
}
static void write32(uintptr_t, unsigned off, uint32_t v) {
    if (off >= 0x80 && off < 0x100) { gMockDist.group[(off - 0x80) / 4] = v; return; }
    if (off >= 0x100 && off < 0x180) {
        const unsigned w = (off - 0x100) / 4;
        if (gMockDist.activeRebalWatchId != 0) {
            const uint32_t id = gMockDist.activeRebalWatchId;
            if (w == id / 32 && (v & (1U << (id % 32))) && gSpiRebalancing[id]) {
                ++gMockDist.enableWritesWhileRebal;
            }
        }
        gMockDist.enable[w] |= v;
        return;
    }
    if (off >= 0x180 && off < 0x200) { gMockDist.enable[(off - 0x180) / 4] &= ~v; return; }
    if (off >= 0xc00 && off < 0xd00) { gMockDist.cfg[(off - 0xc00) / 4] = v; return; }
}
static void write64(uintptr_t, unsigned off, uint64_t v) {
    assert(off >= 0x6000 && off < 0x8000 && ((off - 0x6000) % 8 == 0));
    gMockDist.router[(off - 0x6000) / 8] = v;
    ++gMockDist.routerWrites;
}

static std::function<bool()> gWaitClearHook;
static bool waitClear(uintptr_t, unsigned, uint32_t) {
    return gWaitClearHook ? gWaitClearHook() : true;
}

"""
                + portable(lock_code) + "\n"
                + portable(funcs_code) + "\n"
                + portable(mask_code) + "\n"
                + r"""
static void dummyHandler(void *) {}

static void resetMockState() {
    gMockDist = MockGicd{};
    memset(gSpi, 0, sizeof(gSpi));
    memset(gSpiRoutes, 0, sizeof(gSpiRoutes));
    gSpiUsed = 0;
    gBootAffinity = 0;
    gSpiSpread = true;
    gSpiSpreadReady = 0;
    gSpiSpreadTimeouts = 0;
    memset(gSpiDesiredEn, 0, sizeof(gSpiDesiredEn));
    memset(gSpiRebalancing, 0, sizeof(gSpiRebalancing));
    memset(gCore, 0, sizeof(gCore));
    memset((void *)armcpu_smp_step, 0, sizeof(armcpu_smp_step));
    memset((void *)armcpu_smp_fail, 0, sizeof(armcpu_smp_fail));
    memset((void *)armcpu_smp_mpidr, 0, sizeof(armcpu_smp_mpidr));
    gCtrlObj.lastProp.clear();
    gWaitClearHook = nullptr;
}

static bool isHwEnabled(uint32_t id) {
    return (gMockDist.enable[id / 32] & (1U << (id % 32))) != 0U;
}

static void runSleepRouterCycle(const uint32_t keep[ARMCPU_SLEEP_SPI_WORDS],
                                const uint32_t saved[ARMCPU_SLEEP_SPI_WORDS],
                                unsigned words,
                                std::function<void()> midSleepCheck) {
    (void)saved;
"""
                + portable(sleep_save_code) + "\n"
                + "    if (midSleepCheck) midSleepCheck();\n"
                + portable(sleep_rest_code) + "\n"
                + r"""
}

int main() {
    // === 1. Compacted 7-core fallback ([0, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700], mask 0x7f) ===
    resetMockState();
    gTopo.num_cpus = 7;
    const uint32_t mpidr7[7] = {0x000, 0x200, 0x300, 0x400, 0x500, 0x600, 0x700};
    for (unsigned c = 0; c < 7; ++c) {
        gTopo.cpus[c] = {mpidr7[c], mpidr7[c] < 0x400 ? CLUSTER_TYPE_E : CLUSTER_TYPE_P};
        armcpu_smp_mpidr[c] = mpidr7[c];
        armcpu_smp_step[c] = 7;
    }
    // Attach GPU 704, Interactive 165 (masked at attach) & 240 (TLMM summary), DMA 173 & 206, Boot 99 before spread ready.
    for (uint32_t id : {704u, 165u, 240u, 173u, 206u, 99u, 513u}) {
        assert(spiAttachUnlocked(id, false, dummyHandler, nullptr, nullptr, nullptr) == kIOReturnSuccess);
        assert(gMockDist.router[id] == 0x000ULL);
    }
    assert(!isHwEnabled(513u));
    assert(!isHwEnabled(165u) && isHwEnabled(240u) && isHwEnabled(173u) && isHwEnabled(206u));
    gSpiSpreadReady = 1;
    rebalanceSpisLocked();
    // E-cluster mask must be 0x7 (cpu0=0x0, cpu1=0x200, cpu2=0x300), EXCLUDING cpu3=0x400 (P)!
    uint64_t affCheck[8] = {};
    assert(spiSpreadOnlineState(affCheck) == 0x7u);
    assert(gMockDist.router[704u] == 0x200ULL);
    assert(gMockDist.router[165u] == 0x200ULL);
    assert(gMockDist.router[240u] == 0x200ULL); // TLMM summary GPIO175 -> E-core 0x200!
    assert(gMockDist.router[173u] == 0x300ULL); // E-core 0x300, NEVER P-core 0x400!
    assert(gMockDist.router[206u] == 0x300ULL); // E-core 0x300, NEVER P-core 0x400!
    assert(gMockDist.router[99u]  == 0x000ULL);
    assert(!isHwEnabled(513u));
    assert(!isHwEnabled(165u) && isHwEnabled(240u) && isHwEnabled(173u) && isHwEnabled(206u));

    // === 2. Full 8-core + concurrent IRQ-context armcpu_spi_mask(173, true) during waitClear ===
    resetMockState();
    gTopo.num_cpus = 8;
    for (unsigned c = 0; c < 8; ++c) {
        const uint32_t m = c * 0x100u;
        gTopo.cpus[c] = {m, c < 4 ? CLUSTER_TYPE_E : CLUSTER_TYPE_P};
        armcpu_smp_mpidr[c] = m;
        armcpu_smp_step[c] = 7;
    }
    assert(spiAttachUnlocked(173u, false, dummyHandler, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(spiAttachUnlocked(165u, false, dummyHandler, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(isHwEnabled(173u) && !isHwEnabled(165u));
    gSpiSpreadReady = 1;
    gMockDist.activeRebalWatchId = 165u;
    int waitCall = 0;
    gWaitClearHook = [&]() -> bool {
        ++waitCall;
        if (waitCall == 1) {
            // Rebalancing 173: concurrent IRQ handler masks 173 while waitClear runs!
            assert(gSpiRebalancing[173u] == 1u);
            assert(armcpu_spi_mask(173u, true) == kIOReturnSuccess);
            return true;
        }
        if (waitCall == 2) {
            // Rebalancing 165 (started masked): concurrent caller unmasks 165 during waitClear!
            // Hardware ISENABLER MUST NOT be written while gSpiRebalancing[165]==1; Phase 3 enables it.
            assert(gSpiRebalancing[165u] == 1u);
            assert(armcpu_spi_mask(165u, false) == kIOReturnSuccess);
            assert(!isHwEnabled(165u)); // deferred until IROUTER update completes!
            return true;
        }
        return true;
    };
    rebalanceSpisLocked();
    assert(gMockDist.router[173u] == 0x300ULL);
    assert(!isHwEnabled(173u)); // concurrent IRQ mask MUST be preserved!
    assert(gMockDist.router[165u] == 0x200ULL);
    assert(isHwEnabled(165u));  // deferred unmask applied safely after IROUTER update!
    assert(gMockDist.enableWritesWhileRebal == 0u);
    assert(gSpiSpreadTimeouts == 0u);

    // === 3. Distributor RWP timeout recovery (with & without concurrent IRQ mask) ===
    resetMockState();
    gTopo.num_cpus = 8;
    for (unsigned c = 0; c < 8; ++c) {
        const uint32_t m = c * 0x100u;
        gTopo.cpus[c] = {m, c < 4 ? CLUSTER_TYPE_E : CLUSTER_TYPE_P};
        armcpu_smp_mpidr[c] = m;
        armcpu_smp_step[c] = 7;
    }
    assert(spiAttachUnlocked(206u, false, dummyHandler, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    assert(spiAttachUnlocked(173u, false, dummyHandler, nullptr, nullptr, nullptr) == kIOReturnSuccess);
    gSpiSpreadReady = 1;
    waitCall = 0;
    gWaitClearHook = [&]() -> bool {
        ++waitCall;
        if (waitCall == 1) {
            // Timeout on 206 (no concurrent mask): line MUST be restored enabled on old router 0x000!
            assert(!isHwEnabled(206u)); // was disabled in Phase 1 before RWP wait
            return false;
        }
        if (waitCall == 2) {
            // Timeout on 173 + concurrent IRQ mask(173, true): old router 0x000, stays MASKED!
            assert(armcpu_spi_mask(173u, true) == kIOReturnSuccess);
            return false;
        }
        return true;
    };
    rebalanceSpisLocked();
    assert(gMockDist.router[206u] == 0x000ULL && isHwEnabled(206u));
    assert(gMockDist.router[173u] == 0x000ULL && !isHwEnabled(173u));
    assert(gSpiSpreadTimeouts == 2u);
    assert(gCtrlObj.lastProp.find("to=2") != std::string::npos);

    // === 4. Sleep-time router convergence: gated on feature active + eligible SPIs only ===
    uint32_t keep[ARMCPU_SLEEP_SPI_WORDS] = {};
    uint32_t saved[ARMCPU_SLEEP_SPI_WORDS] = {};
    keep[165u / 32] |= 1U << (165u % 32); // eligible Interactive
    keep[173u / 32] |= 1U << (173u % 32); // eligible DMA
    keep[99u / 32]  |= 1U << (99u % 32);  // non-eligible Boot SPI
    gMockDist.router[165u] = 0x200ULL;
    gMockDist.router[173u] = 0x300ULL;
    gMockDist.router[99u]  = 0x200ULL;

    // 4a. armcpu-spi-spread=0 -> ZERO IROUTER writes during sleep/wake!
    gSpiSpread = false;
    gSpiSpreadReady = 1;
    gMockDist.routerWrites = 0;
    runSleepRouterCycle(keep, saved, 32, [&]() {
        assert(gMockDist.routerWrites == 0u);
        assert(gMockDist.router[165u] == 0x200ULL);
        assert(gMockDist.router[173u] == 0x300ULL);
        assert(gMockDist.router[99u]  == 0x200ULL);
    });
    assert(gMockDist.routerWrites == 0u);

    // 4b. armcpu-spi-spread=1 -> ONLY eligible wake SPIs (165, 173) converge to 0x000 and restore;
    //     non-eligible SPI 99 is untouched!
    gSpiSpread = true;
    gSpiSpreadReady = 1;
    gMockDist.routerWrites = 0;
    runSleepRouterCycle(keep, saved, 32, [&]() {
        assert(gMockDist.router[165u] == 0x000ULL);
        assert(gMockDist.router[173u] == 0x000ULL);
        assert(gMockDist.router[99u]  == 0x200ULL); // untouched!
        assert(gMockDist.routerWrites == 2u);
    });
    assert(gMockDist.router[165u] == 0x200ULL);
    assert(gMockDist.router[173u] == 0x300ULL);
    assert(gMockDist.router[99u]  == 0x200ULL);
    assert(gMockDist.routerWrites == 4u);

    if (gSpiMaskLock) { IOSimpleLockFree(gSpiMaskLock); gSpiMaskLock = nullptr; }
    puts("PASS mock_gicd_spi_spread_replay (8-core, 7-core compact, IRQ mask race, RWP timeout & sleep gating)");
    return 0;
}
"""
            )
            exe = stage / "gicd_replay"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-function",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stage, replay, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)


if __name__ == "__main__":
    unittest.main()
