#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan/UBSan regression for PR #99 (NativeAdrenoStatus + cross-layer fault propagation)."""

from __future__ import annotations

import shutil
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT))
sys.path.insert(0, str(ROOT / "tools/_lib"))
import desktop_gpu  # noqa: E402
from tests.test_gpu_appusage_stage import SUBMIT_STUB_HEADERS as APPUSAGE_STUBS  # noqa: E402

HARNESS = r"""
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>

#include "NativeAdrenoStatus.h"
#include "NativeAdrenoRing.h"
#include "NativeAdrenoSubmit.h"

static NativeAdrenoStatus gStatus;

extern "C" void gaokun_gpu_note_fault(void) { gStatus.noteFault(); }
extern "C" void gaokun_frame_trace_fence(uint32_t) {}
extern "C" void gaokun_frame_trace_submit(uint32_t) {}
extern "C" void gaokun_dcvs_notify_submit(void) {}
extern "C" uint64_t mach_absolute_time(void) { return 0ULL; }
extern "C" unsigned gaokun_ttbr_mode(void) { return 0u; }
extern "C" IOReturn gaokun_write_ttbr0(uint64_t) { return kIOReturnSuccess; }
extern "C" void gaokun_perproc_note_submit(void) {}
extern "C" bool gaokun_defer_surface_flush(void) { return false; }
extern "C" void gaokun_revoke_coherence(void) {}
extern "C" void gaokun_publish_window(bool) {}
extern "C" bool gaokun_pt_take(uint64_t *) { return false; }
extern "C" unsigned gk_display_submit = 0u;
extern "C" void gaokun_appusage_note_complete(uint64_t, uint64_t) {}

namespace gkcache {
Counters stats{};
bool singleClient(const NativeAdrenoVm *) { return true; }
bool knownOwners(Counters &, const void *) { return true; }
} // namespace gkcache

namespace {
struct FakeRingIo {
    bool failMmio = false;
    uint32_t rptr = 0;
    uint32_t wptr = 0;
};
int ringWrite(void *c, uint32_t reg, uint32_t v) {
    auto *io = static_cast<FakeRingIo *>(c);
    if (io->failMmio) return -1;
    if (reg == 0x0807u) io->wptr = v;
    return 0;
}
int ringRead(void *c, uint32_t reg, uint32_t *v) {
    auto *io = static_cast<FakeRingIo *>(c);
    if (io->failMmio) return -1;
    *v = (reg == 0x0806u) ? io->rptr : 0u;
    return 0;
}
int ringBarrier(void *) { return 0; }
int ringPublish(void *, const volatile uint32_t *, size_t) { return 0; }
int ringAcquire(void *, volatile uint32_t *, size_t) { return 0; }
} // namespace

int main() {
    // 0 -> initial state
    assert(gStatus.faults() == 0 && gStatus.suspends() == 0);

    alignas(64) uint32_t ringBuf[2048]{};
    alignas(64) uint32_t scratchBuf[64]{};
    FakeRingIo rio{};
    NativeAdrenoRingIo io{&rio, ringWrite, ringRead, ringBarrier, nullptr, nullptr};
    NativeAdrenoRingCache cache{nullptr, ringPublish, ringAcquire};

    NativeAdrenoRing ring;
    assert(ring.setGeneration(6) == kIOReturnSuccess);
    assert(ring.attach(&io, &cache, ringBuf, sizeof(ringBuf), 0x100000ULL,
                       scratchBuf, sizeof(scratchBuf), 0x200000ULL) == kIOReturnSuccess);

    NativeAdrenoVm vm;
    NativeAdrenoSubmit sub;
    assert(sub.attach(&vm, &ring) == kIOReturnSuccess);

    // Ordinary completion: faults must remain 0
    uint32_t fence = 0;
    const uint32_t nopWord = 0x70100000u;
    assert(ring.submit(&nopWord, 1, &fence) == kIOReturnSuccess);
    assert(fence == 1u);
    scratchBuf[1] = 1u;
    assert(ring.observeFence(1u, nullptr, 0, nullptr) == NativeAdrenoRingFenceComplete);
    assert(gStatus.faults() == 0 && gStatus.suspends() == 0);

    // Cross-layer propagation test: 0 -> 1 -> 1 -> 1
    // 1) Ring fails first (MMIO failure -> ring.poison()): faults 0 -> 1
    rio.failMmio = true;
    assert(ring.kick() == kIOReturnIOError);
    assert(ring.poisoned());
    assert(gStatus.faults() == 1 && gStatus.suspends() == 0);

    // 2) Submit observes already-poisoned Ring -> sub.poison() propagates without double-counting: faults stays 1
    assert(sub.observeFence(1u, nullptr, 0) == kIOReturnIOError);
    assert(sub.poisoned());
    assert(gStatus.faults() == 1 && gStatus.suspends() == 0);

    // 3) Repeated reads stay stable (never clear, never re-increment): faults stays 1
    auto c1 = gStatus.counts();
    auto c2 = gStatus.counts();
    assert(c1.faults == 1 && c2.faults == 1 && c1.suspends == 0 && c2.suspends == 0);

    printf("[pr99-cross-layer] PASS: 0 -> 1 -> 1 -> 1 (normal=0, ring poison=+1, submit propagation=+0, reread stable) (ASan/UBSan)\n");
    return 0;
}
"""


class TestGpuStatusStage(unittest.TestCase):
    def test_cross_layer_ring_submit_no_double_count(self) -> None:
        with tempfile.TemporaryDirectory(prefix="pr99-status-") as td:
            tmp = Path(td)
            ring = tmp / "ring"
            stub = tmp / "stub"
            ring.mkdir()
            stub.mkdir()

            adreno650 = ROOT / ".build/upstream/Adreno650"
            if not adreno650.is_dir():
                self.skipTest("Adreno650 upstream source not present")

            for f in ("NativeAdrenoRing.h", "NativeAdrenoRing.cpp", "NativeAdrenoCpInit.h"):
                shutil.copyfile(adreno650 / f, ring / f)
            desktop_gpu.core(ring)

            for rel, content in APPUSAGE_STUBS.items():
                if rel in ("NativeAdrenoRing.h", "AdrenoPM4.h"):
                    continue
                p = stub / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(content)
            (stub / "IOKit/IOReturn.h").write_text('#pragma once\n#include <IOKit/IOLib.h>\n')
            (stub / "IOKit/IOTypes.h").write_text('#pragma once\n#include <IOKit/IOLib.h>\n')
            (ring / "NativeAdrenoVm.h").unlink()
            shutil.copyfile(stub / "NativeAdrenoVm.h", ring / "NativeAdrenoVm.h")

            pm4_dir = ROOT / ".build/src/UniXNU/kits/AdrenoPM4"
            pm4_o = tmp / "AdrenoPM4.o"
            subprocess.run(
                ["xcrun", "clang", "-c", "-fsanitize=address,undefined",
                 "-I", str(pm4_dir), str(pm4_dir / "AdrenoPM4.c"), "-o", str(pm4_o)],
                check=True,
            )

            harness = tmp / "harness.cpp"
            harness.write_text(HARNESS)
            exe = tmp / "status_test"
            subprocess.run(
                [
                    "xcrun", "clang++", "-std=c++20",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", str(stub), "-I", str(ring), "-I", str(pm4_dir),
                    "-I", str(ROOT / "gpu/native"),
                    str(harness),
                    str(ring / "NativeAdrenoRing.cpp"),
                    str(ring / "NativeAdrenoSubmit.cpp"),
                    str(pm4_o),
                    "-o", str(exe),
                ],
                check=True,
            )
            res = subprocess.run([str(exe)], capture_output=True, text=True, check=True)
            self.assertIn("PASS: 0 -> 1 -> 1 -> 1", res.stdout)


if __name__ == "__main__":
    unittest.main()
