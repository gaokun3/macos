#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests and Objective-C++ ASan/UBSan regressions for nm-objc-a690-device-props.patch."""

import os
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
WEATHER_PATCH = ROOT / "gpu/native/nm-objc-weather.patch"
GL_DEPTH_PATCH = ROOT / "gpu/native/nm-objc-gl-depth-range.patch"
BICUBIC_PATCH = ROOT / "gpu/native/nm-objc-bicubic-linear.patch"
RES_COMP_PATCH = ROOT / "gpu/native/nm-objc-resource-completion.patch"
A690_PROPS_PATCH = ROOT / "gpu/native/nm-objc-a690-device-props.patch"
PLUGIN_BUILDER = ROOT / "tools/_lib/build_nm_a690_plugin.py"


def _nm_upstream() -> Path:
    env = os.environ.get("GK3_UPSTREAM_DIR")
    if env:
        return Path(env).expanduser().resolve() / "NativeMetal-latest"
    return ROOT / ".build/upstream/NativeMetal-latest"


class TestNmObjcA690DeviceProps(unittest.TestCase):
    def test_patch_content_and_wiring(self):
        patch_txt = A690_PROPS_PATCH.read_text(encoding="utf-8")
        self.assertIn("nm_v2_a690_clamp_working_set_bytes", patch_txt)
        self.assertIn("3072ULL * kMiB", patch_txt)
        self.assertIn("chip_id == 0x06090000u) return 8;", patch_txt)
        self.assertIn("chip_id == 0x06090000u) return (256u * 1024u * 1024u);", patch_txt)
        builder = PLUGIN_BUILDER.read_text(encoding="utf-8")
        self.assertIn("nm-objc-a690-device-props.patch", builder)

    def test_patch_applies_and_passes_objc_asan_regressions(self):
        src_mm = _nm_upstream() / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
        if not src_mm.is_file():
            self.skipTest("pinned NativeMetal-latest checkout not staged")
        with tempfile.TemporaryDirectory() as tmp:
            dst = Path(tmp) / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
            dst.parent.mkdir(parents=True)
            shutil.copyfile(src_mm, dst)
            subprocess.run(["patch", "-p1", "-N", "-i", str(WEATHER_PATCH)], cwd=tmp, check=True, capture_output=True)
            for p in (GL_DEPTH_PATCH, BICUBIC_PATCH, RES_COMP_PATCH):
                subprocess.run(["git", "apply", "--no-index", str(p)], cwd=tmp, check=True)
            res = subprocess.run(
                ["git", "apply", "--no-index", str(A690_PROPS_PATCH)],
                cwd=tmp,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            out = dst.read_text(encoding="utf-8")

            # Extract the exact staged helper + -gpuCoreCount + -maxBufferLength methods.
            h_start = out.index("static inline uint64_t nm_v2_a690_clamp_working_set_bytes(")
            h_end = out.index("- (uint64_t)recommendedMaxWorkingSetSize {", h_start)
            helper_and_core = out[h_start:h_end]

            mb_start = out.index("- (NSUInteger)maxBufferLength {")
            mb_end = out.index("- (MTLSize)maxThreadsPerThreadgroup", mb_start)
            maxbuf_method = out[mb_start:mb_end]

            harness = Path(tmp) / "test_a690_props.mm"
            harness.write_text(
                f"""
#import <Foundation/Foundation.h>
#include <cassert>
#include <cstdint>
#include <cstdio>

struct FakeDevInfo {{
    uint32_t chip_id;
    uint32_t gpu_core_count;
    uint64_t va_size;
    uint64_t max_bo_bytes;
}};

@interface NMV2DeviceState : NSObject {{
@public
    FakeDevInfo _devInfo;
}}
@end
@implementation NMV2DeviceState
@end

@interface FakeDevice : NSObject {{
@public
    NMV2DeviceState *_st;
}}
- (NSUInteger)gpuCoreCount;
- (NSUInteger)maxBufferLength;
@end

static inline NMV2DeviceState *nm_v2_state(id dev) {{
    return dev ? ((FakeDevice *)dev)->_st : nil;
}}

@implementation FakeDevice
{helper_and_core}
{maxbuf_method}
@end

int main() {{
    @autoreleasepool {{
        constexpr uint64_t kMiB = 1024ULL * 1024ULL;
        // 1. A690 gpu-ttbr=2 per-process IOVA aperture (0xE0000000 = 3584 MiB):
        //    16 GiB generic 5.5 GiB ceiling must clamp to 3.0 GiB (strictly <= 3.25 GiB & < 3.5 GiB).
        assert(nm_v2_a690_clamp_working_set_bytes(5632ULL * kMiB, 0xE0000000ULL) == 3072ULL * kMiB);
        // 2. Unknown va_size (0) still clamps to 3.0 GiB hard ceiling.
        assert(nm_v2_a690_clamp_working_set_bytes(5632ULL * kMiB, 0ULL) == 3072ULL * kMiB);
        // 3. WindowServer / backboardd 512 MiB cap stays unchanged.
        assert(nm_v2_a690_clamp_working_set_bytes(512ULL * kMiB, 0xD0000000ULL) == 512ULL * kMiB);
        // 4. Smaller CB0 client windows scale strictly below va_size.
        assert(nm_v2_a690_clamp_working_set_bytes(5632ULL * kMiB, 2048ULL * kMiB) == 1536ULL * kMiB);
        assert(nm_v2_a690_clamp_working_set_bytes(5632ULL * kMiB, 1024ULL * kMiB) == 512ULL * kMiB);
        assert(nm_v2_a690_clamp_working_set_bytes(5632ULL * kMiB, 512ULL * kMiB) == 384ULL * kMiB);
        // 5. Large VA (>= 4 GiB) still respects 3.0 GiB A690 ceiling.
        assert(nm_v2_a690_clamp_working_set_bytes(8192ULL * kMiB, 4096ULL * kMiB) == 3072ULL * kMiB);

        // 6. gpuCoreCount & maxBufferLength per chip ID.
        FakeDevice *dev = [[FakeDevice alloc] init];
        dev->_st = [[NMV2DeviceState alloc] init];

        // Adreno 690 (0x06090000): explicit 8 cores even if devInfo.gpu_core_count==0 or stale;
        // fallback maxBufferLength = 256 MiB, kernel-reported max_bo_bytes wins when non-zero.
        dev->_st->_devInfo = FakeDevInfo{{0x06090000u, 0u, 0xE0000000ULL, 0ULL}};
        assert([dev gpuCoreCount] == 8u);
        assert([dev maxBufferLength] == 256u * 1024u * 1024u);

        dev->_st->_devInfo = FakeDevInfo{{0x06090000u, 12u, 0xE0000000ULL, 128ULL * kMiB}};
        assert([dev gpuCoreCount] == 8u);
        assert([dev maxBufferLength] == 128u * 1024u * 1024u);

        // Non-A690 chips preserve upstream behavior.
        dev->_st->_devInfo = FakeDevInfo{{0x43050C01u, 0u, 4096ULL * kMiB, 0ULL}};
        assert([dev gpuCoreCount] == 12u);
        assert([dev maxBufferLength] == 512u * 1024u * 1024u);

        dev->_st->_devInfo = FakeDevInfo{{0x43050A01u, 6u, 4096ULL * kMiB, 1024ULL * kMiB}};
        assert([dev gpuCoreCount] == 6u);
        assert([dev maxBufferLength] == 1024u * 1024u * 1024u);

        // Nil state fallback stays safe.
        dev->_st = nil;
        assert([dev gpuCoreCount] == 8u);
        assert([dev maxBufferLength] == 512u * 1024u * 1024u);

        std::puts("PASS a690 device props (ASan/UBSan)");
    }}
    return 0;
}}
""",
                encoding="utf-8",
            )
            exe = Path(tmp) / "test_a690_props"
            subprocess.run(
                [
                    "xcrun",
                    "clang++",
                    "-std=c++20",
                    "-fobjc-arc",
                    "-O1",
                    "-g",
                    "-Wall",
                    "-Wextra",
                    "-Werror",
                    "-fsanitize=address,undefined",
                    "-fno-sanitize-recover=all",
                    str(harness),
                    "-framework",
                    "Foundation",
                    "-o",
                    str(exe),
                ],
                check=True,
            )
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
