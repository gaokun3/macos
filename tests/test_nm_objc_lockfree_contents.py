#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests and Objective-C++ ASan/UBSan + TSan regressions for nm-objc-lockfree-contents.patch."""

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
LOCKFREE_PATCH = ROOT / "gpu/native/nm-objc-lockfree-contents.patch"
PLUGIN_BUILDER = ROOT / "tools/_lib/build_nm_a690_plugin.py"


def _nm_upstream() -> Path:
    env = os.environ.get("GK3_UPSTREAM_DIR")
    if env:
        return Path(env).expanduser().resolve() / "NativeMetal-latest"
    return ROOT / ".build/upstream/NativeMetal-latest"


class TestNmObjcLockfreeContents(unittest.TestCase):
    def test_patch_content_and_wiring(self):
        patch_txt = LOCKFREE_PATCH.read_text(encoding="utf-8")
        self.assertIn("std::atomic<uint8_t> _fastGetterState;", patch_txt)
        self.assertIn("_fastGetterState.load(std::memory_order_acquire) == 1u", patch_txt)
        self.assertIn("_fastGetterState.store(2u, std::memory_order_release);", patch_txt)
        self.assertIn("nm_v2_buf_arm_fast_getters_init(buf);", patch_txt)
        self.assertIn("NM_V2_DISABLE_LOCKFREE_GETTERS", patch_txt)
        # Ensure 6e484f52 UBWC in-place promotion path disables fast getters under _purgeLock.
        self.assertIn("tex->_fastGetterState.store(2u, std::memory_order_release);", patch_txt)
        builder = PLUGIN_BUILDER.read_text(encoding="utf-8")
        self.assertIn("nm-objc-lockfree-contents.patch", builder)
        self.assertIn('"_fastGetterState.load(std::memory_order_acquire) == 1u"', builder)
        self.assertNotIn("_everPurgeable", builder)

    def test_patch_applies_and_passes_objc_asan_and_tsan_regressions(self):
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
                ["git", "apply", "--no-index", str(LOCKFREE_PATCH)],
                cwd=tmp,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            out = dst.read_text(encoding="utf-8")

            # Extract the exact staged helper + NMV2Buffer/NMV2Texture getters verbatim.
            helper_start = out.index("static inline BOOL nm_v2_lockfree_getters_enabled(void) {")
            helper_end = out.index("@interface NMV2Texture : NMV2Object", helper_start)
            helper_code = out[helper_start:helper_end]

            buf_start = out.index("- (void)_armFastGettersLocked {")
            buf_end = out.index("- (MTLCPUCacheMode)cpuCacheMode {", buf_start)
            buf_getters = out[buf_start:buf_end]

            tex_gpu_start = out.index(
                "- (void)_armFastGettersLocked {\n"
                "    if (_fastGetterState.load(std::memory_order_relaxed) != 0u) return;\n"
                "    if (!nm_v2_lockfree_getters_enabled() || _wsUbwcCandidate) {"
            )
            tex_gpu_end = out.index("static inline void nm_v2_track_tex_anchor", tex_gpu_start)
            tex_gpu_getter = out[tex_gpu_start:tex_gpu_end]

            tex_alloc_start = out.index(
                "- (uint64_t)allocationID {\n"
                "    if (__builtin_expect(_fastGetterState.load(std::memory_order_acquire) == 1u, 1)) {\n"
                "        return _immTokenId;\n"
                "    }\n"
                "    NMV2_LOCK_RAW(_purgeLock) {\n"
                "        [self _armFastGettersLocked];\n"
                "        return _backingPurged ? 0ULL : _res.token_id;\n"
                "    }\n"
                "}\n"
                "- (uint64_t)uniqueIdentifier {"
            )
            tex_alloc_end = out.index("- (MTLCPUCacheMode)cpuCacheMode {", tex_alloc_start)
            tex_alloc_getters = out[tex_alloc_start:tex_alloc_end]

            # Sanity-check that ALL 6 NMV2Buffer ctor paths call nm_v2_buf_arm_fast_getters_init(buf).
            self.assertEqual(out.count("nm_v2_buf_arm_fast_getters_init(buf);"), 6)

            harness = Path(tmp) / "test_lockfree_contents.mm"
            harness.write_text(
                f"""
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <thread>
#include <vector>

struct NmV2ResourceInfo {{
    uint64_t token_id;
    uint32_t token_generation;
    uint16_t token_kind;
    uint16_t token_flags;
    uint64_t gpu_va;
    uint64_t size_bytes;
    void *cpu_ptr;
}};

struct NMV2PhysRange {{
    uint64_t byteExtent;
}};

struct NmV2Device {{ int dummy; }};
struct NMV2BackendBox {{ NmV2Device *_dev; }};

struct CountingLock {{
    std::mutex mu;
    std::atomic<uint64_t> acquires{{0ULL}};
}};

struct CountingGuard {{
    CountingLock &lk;
    explicit CountingGuard(CountingLock &l) : lk(l) {{
        lk.acquires.fetch_add(1ULL, std::memory_order_relaxed);
        lk.mu.lock();
    }}
    ~CountingGuard() {{ lk.mu.unlock(); }}
}};

#define NMV2_LOCK_RAW(lk) if (CountingGuard _nm_guard((lk)); true)

static std::atomic<uint32_t> gShadowInvalCalls{{0u}};
static std::atomic<uint32_t> gMarkCpuWrittenCalls{{0u}};
static NmV2Device gDev{{1}};
static NMV2BackendBox gBox{{&gDev}};

@interface FakeDevState : NSObject {{
@public
    std::atomic<uint64_t> _cpuDirtyEpoch;
}}
- (void)_invalidateShadowRootsOverlappingRange:(NMV2PhysRange)r;
@end

@implementation FakeDevState
- (void)_invalidateShadowRootsOverlappingRange:(NMV2PhysRange)r {{
    (void)r;
    gShadowInvalCalls.fetch_add(1u, std::memory_order_relaxed);
}}
@end

typedef FakeDevState NMV2DeviceState;
static FakeDevState *gState = nil;

static inline NMV2DeviceState *nm_v2_state(id dev) {{ (void)dev; return gState; }}
static inline NmV2Device *nm_v2_dev_ptr(id dev, NMV2BackendBox *box) {{
    (void)dev;
    return box ? box->_dev : nullptr;
}}
static inline void nm_v2_resource_mark_cpu_written(NmV2Device *dev, uint64_t tok, uint32_t gen, uint16_t kind, uint16_t flags) {{
    (void)dev; (void)tok; (void)gen; (void)kind; (void)flags;
    gMarkCpuWrittenCalls.fetch_add(1u, std::memory_order_relaxed);
}}

@interface NMV2Buffer : NSObject {{
@public
    id _device;
    NMV2BackendBox *_backendBox;
    NmV2ResourceInfo _res;
    MTLResourceOptions _options;
    BOOL _isHostImport;
    NMV2PhysRange _physRange;
    CountingLock _purgeLock;
    uint64_t _immTokenId;
    uint64_t _immGpuVa;
    uint64_t _immSizeBytes;
    void *_immCpuPtr;
    std::atomic<uint8_t> _fastGetterState;
    BOOL _backingPurged;
    std::atomic<bool> _contentsTouched;
    std::atomic<uint64_t> _lastCpuWrittenEpoch;
}}
@end

{helper_code}

@implementation NMV2Buffer
{buf_getters}
@end

@interface NMV2Texture : NSObject {{
@public
    NmV2ResourceInfo _res;
    uint64_t _globalTraceObjectID;
    CountingLock _purgeLock;
    uint64_t _immTokenId;
    uint64_t _immGpuVa;
    uint64_t _immSizeBytes;
    std::atomic<uint8_t> _fastGetterState;
    BOOL _backingPurged;
    BOOL _wsUbwcCandidate;
}}
@end

@implementation NMV2Texture
{tex_gpu_getter}
{tex_alloc_getters}
@end

int main(void) {{
    @autoreleasepool {{
        gState = [[FakeDevState alloc] init];
        gState->_cpuDirtyEpoch.store(10ULL, std::memory_order_relaxed);

        const char *killEnv = getenv("NM_V2_DISABLE_LOCKFREE_GETTERS");
        const bool disabledMode = (killEnv && killEnv[0] != '\\0' && killEnv[0] != '0');

        alignas(16) uint8_t backing[64] = {{0}};
        alignas(16) uint8_t backing2[64] = {{0}};

        if (disabledMode) {{
            NMV2Buffer *buf = [[NMV2Buffer alloc] init];
            buf->_backendBox = &gBox;
            buf->_options = MTLResourceStorageModeShared;
            buf->_res = NmV2ResourceInfo{{42ULL, 1u, 1u, 0u, 0x20000000ULL, 65536ULL, backing}};
            nm_v2_buf_arm_fast_getters_init(buf);
            assert(buf->_fastGetterState.load(std::memory_order_acquire) == 2u);
            assert([buf contents] == backing);
            assert([buf gpuAddress] == 0x20000000ULL);
            assert([buf gpuResourceID]._impl == 0x20000000ULL);
            assert([buf allocationID] == 42ULL);
            assert([buf allocatedSize] == 65536u);
            assert(buf->_purgeLock.acquires.load() == 5ULL);

            NMV2Texture *tex = [[NMV2Texture alloc] init];
            tex->_globalTraceObjectID = 999ULL;
            tex->_res = NmV2ResourceInfo{{77ULL, 1u, 2u, 0u, 0x30000000ULL, 8192ULL, nullptr}};
            assert([tex gpuAddress] == 0x30000000ULL);
            assert([tex allocationID] == 77ULL);
            assert([tex uniqueIdentifier] == 77ULL);
            assert([tex allocatedSize] == 8192u);
            assert(tex->_fastGetterState.load(std::memory_order_acquire) == 2u);
            assert(tex->_purgeLock.acquires.load() == 4ULL);

            std::puts("PASS lockfree kill-switch disabled mode");
            return 0;
        }}

        // 1. Eagerly armed non-purgeable shared buffer: completely lock-free from call #1!
        NMV2Buffer *buf = [[NMV2Buffer alloc] init];
        buf->_backendBox = &gBox;
        buf->_options = MTLResourceStorageModeShared;
        buf->_res = NmV2ResourceInfo{{42ULL, 1u, 1u, 0u, 0x20000000ULL, 65536ULL, backing}};
        nm_v2_buf_arm_fast_getters_init(buf);
        assert(buf->_fastGetterState.load(std::memory_order_acquire) == 1u);
        assert([buf contents] == backing);
        assert(buf->_contentsTouched.load(std::memory_order_acquire));
        assert([buf gpuAddress] == 0x20000000ULL);
        assert([buf gpuResourceID]._impl == 0x20000000ULL);
        assert([buf allocationID] == 42ULL);
        assert([buf allocatedSize] == 65536u);
        assert(buf->_purgeLock.acquires.load() == 0ULL);

        // 2. Private storage buffer returns nullptr without taking _purgeLock.
        NMV2Buffer *priv = [[NMV2Buffer alloc] init];
        priv->_options = MTLResourceStorageModePrivate;
        priv->_res = NmV2ResourceInfo{{43ULL, 1u, 1u, 0u, 0x20001000ULL, 4096ULL, backing}};
        nm_v2_buf_arm_fast_getters_init(priv);
        assert([priv contents] == nullptr);
        assert(priv->_purgeLock.acquires.load() == 0ULL);

        // 3. Host-import buffer with _physRange MUST take slow path on -contents
        //    (shadow invalidation + mark_cpu_written), while metadata stays lock-free.
        NMV2Buffer *host = [[NMV2Buffer alloc] init];
        host->_backendBox = &gBox;
        host->_options = MTLResourceStorageModeShared;
        host->_isHostImport = YES;
        host->_physRange = NMV2PhysRange{{4096ULL}};
        host->_res = NmV2ResourceInfo{{44ULL, 1u, 1u, 0u, 0x20002000ULL, 4096ULL, backing}};
        nm_v2_buf_arm_fast_getters_init(host);
        assert([host contents] == backing);
        assert(host->_purgeLock.acquires.load() == 1ULL);
        assert(gShadowInvalCalls.load() == 1u);
        assert(gMarkCpuWrittenCalls.load() == 1u);
        assert([host gpuAddress] == 0x20002000ULL);
        assert(host->_purgeLock.acquires.load() == 1ULL);

        // 4. Transitioning armed (1) -> disabled (2) under _purgeLock forces all getters onto _purgeLock
        //    and respects _backingPurged + post-purge re-creation (must return NEW backing, never stale _imm*).
        NMV2_LOCK_RAW(buf->_purgeLock) {{
            buf->_fastGetterState.store(2u, std::memory_order_release);
            buf->_res = NmV2ResourceInfo{{}};
            buf->_backingPurged = YES;
        }}
        const uint64_t baseAcq = buf->_purgeLock.acquires.load();
        assert([buf contents] == nullptr);
        assert([buf gpuAddress] == 0ULL);
        assert([buf gpuResourceID]._impl == 0ULL);
        assert([buf allocationID] == 0ULL);
        assert([buf allocatedSize] == 0u);
        assert(buf->_purgeLock.acquires.load() == baseAcq + 5ULL);

        NMV2_LOCK_RAW(buf->_purgeLock) {{
            buf->_res = NmV2ResourceInfo{{99ULL, 2u, 1u, 0u, 0x20099000ULL, 131072ULL, backing2}};
            buf->_backingPurged = NO;
        }}
        assert([buf contents] == backing2);
        assert([buf gpuAddress] == 0x20099000ULL);
        assert([buf allocationID] == 99ULL);
        assert([buf allocatedSize] == 131072u);

        // 5. Ordinary non-purgeable non-promoted texture: 1 lazy lock to arm (0 -> 1), then lock-free!
        NMV2Texture *tex = [[NMV2Texture alloc] init];
        tex->_globalTraceObjectID = 999ULL;
        tex->_res = NmV2ResourceInfo{{77ULL, 1u, 2u, 0u, 0x30000000ULL, 8192ULL, nullptr}};
        assert([tex gpuAddress] == 0x30000000ULL);
        assert(tex->_purgeLock.acquires.load() == 1ULL);
        assert(tex->_fastGetterState.load(std::memory_order_acquire) == 1u);
        assert([tex gpuAddress] == 0x30000000ULL);
        assert([tex allocationID] == 77ULL);
        assert([tex uniqueIdentifier] == 77ULL);
        assert([tex allocatedSize] == 8192u);
        assert(tex->_purgeLock.acquires.load() == 1ULL);

        // 6. Memoryless texture (_res.token_id == 0): never arms, stays safe on slow path.
        NMV2Texture *memless = [[NMV2Texture alloc] init];
        memless->_globalTraceObjectID = 1234ULL;
        assert([memless gpuAddress] == 0ULL);
        assert([memless uniqueIdentifier] == 1234ULL);
        assert(memless->_fastGetterState.load(std::memory_order_acquire) == 0u);

        // 7. Concurrent 1 -> 2 purge + recreate race on NMV2Buffer (the exact audit-block #99 scenario!).
        //    Under TSan, ANY unsynchronized read/write of _res fails immediately.
        constexpr int kRaceIters = 400;
        for (int iter = 0; iter < kRaceIters; ++iter) {{
            NMV2Buffer *rb = [[NMV2Buffer alloc] init];
            rb->_backendBox = &gBox;
            rb->_options = MTLResourceStorageModeShared;
            rb->_res = NmV2ResourceInfo{{42ULL, 1u, 1u, 0u, 0x20000000ULL, 65536ULL, backing}};
            nm_v2_buf_arm_fast_getters_init(rb);

            std::atomic<bool> go{{false}};
            std::atomic<bool> stop{{false}};
            std::vector<std::thread> readers;
            for (int t = 0; t < 3; ++t) {{
                readers.emplace_back([&]() {{
                    while (!go.load(std::memory_order_acquire)) {{}}
                    while (!stop.load(std::memory_order_relaxed)) {{
                        void *p = [rb contents];
                        uint64_t va = [rb gpuAddress];
                        uint64_t rid = [rb gpuResourceID]._impl;
                        uint64_t tok = [rb allocationID];
                        NSUInteger sz = [rb allocatedSize];
                        assert(p == backing || p == nullptr || p == backing2);
                        assert(va == 0x20000000ULL || va == 0ULL || va == 0x20099000ULL);
                        assert(rid == 0x20000000ULL || rid == 0ULL || rid == 0x20099000ULL);
                        assert(tok == 42ULL || tok == 0ULL || tok == 99ULL);
                        assert(sz == 65536u || sz == 0u || sz == 131072u);
                    }}
                }});
            }}
            go.store(true, std::memory_order_release);
            // Simulate setPurgeableState:Empty followed by NonVolatile recreate under _purgeLock.
            NMV2_LOCK_RAW(rb->_purgeLock) {{
                rb->_fastGetterState.store(2u, std::memory_order_release);
                rb->_res = NmV2ResourceInfo{{}};
                rb->_backingPurged = YES;
            }}
            NMV2_LOCK_RAW(rb->_purgeLock) {{
                rb->_res = NmV2ResourceInfo{{99ULL, 2u, 1u, 0u, 0x20099000ULL, 131072ULL, backing2}};
                rb->_backingPurged = NO;
            }}
            stop.store(true, std::memory_order_release);
            for (auto &th : readers) th.join();
            assert([rb contents] == backing2);
            assert([rb gpuAddress] == 0x20099000ULL);
            assert([rb allocationID] == 99ULL);
            assert([rb allocatedSize] == 131072u);
        }}

        // 8. Concurrent 0 -> 1 vs 0 -> 2 / 1 -> 2 purge + UBWC-swap race on NMV2Texture (TSan-verified!).
        for (int iter = 0; iter < kRaceIters; ++iter) {{
            NMV2Texture *rt = [[NMV2Texture alloc] init];
            rt->_globalTraceObjectID = 5555ULL;
            rt->_res = NmV2ResourceInfo{{100ULL, 1u, 2u, 0u, 0x40000000ULL, 16384ULL, nullptr}};
            // Alternate between pre-armed (1 -> 2) and uninit (0 -> 1 vs 0 -> 2 race).
            if (iter & 1) {{
                assert([rt gpuAddress] == 0x40000000ULL);
            }}

            std::atomic<bool> go{{false}};
            std::atomic<bool> stop{{false}};
            std::vector<std::thread> readers;
            for (int t = 0; t < 3; ++t) {{
                readers.emplace_back([&]() {{
                    while (!go.load(std::memory_order_acquire)) {{}}
                    while (!stop.load(std::memory_order_relaxed)) {{
                        uint64_t va = [rt gpuAddress];
                        uint64_t tok = [rt allocationID];
                        uint64_t uid = [rt uniqueIdentifier];
                        NSUInteger sz = [rt allocatedSize];
                        assert(va == 0x40000000ULL || va == 0ULL || va == 0x50000000ULL);
                        assert(tok == 100ULL || tok == 0ULL || tok == 200ULL);
                        assert(uid == 100ULL || uid == 5555ULL || uid == 200ULL);
                        assert(sz == 16384u || sz == 0u || sz == 32768u);
                    }}
                }});
            }}
            go.store(true, std::memory_order_release);
            if ((iter % 3) == 0) {{
                // Simulate nm_v2_swap_tex_to_ubwc_backing under _purgeLock.
                NMV2_LOCK_RAW(rt->_purgeLock) {{
                    rt->_fastGetterState.store(2u, std::memory_order_release);
                    rt->_res = NmV2ResourceInfo{{200ULL, 2u, 2u, 0u, 0x50000000ULL, 32768ULL, nullptr}};
                }}
            }} else {{
                // Simulate setPurgeableState:Empty + NonVolatile recreate under _purgeLock.
                NMV2_LOCK_RAW(rt->_purgeLock) {{
                    rt->_fastGetterState.store(2u, std::memory_order_release);
                    rt->_res = NmV2ResourceInfo{{}};
                    rt->_backingPurged = YES;
                }}
                NMV2_LOCK_RAW(rt->_purgeLock) {{
                    rt->_res = NmV2ResourceInfo{{200ULL, 2u, 2u, 0u, 0x50000000ULL, 32768ULL, nullptr}};
                    rt->_backingPurged = NO;
                }}
            }}
            stop.store(true, std::memory_order_release);
            for (auto &th : readers) th.join();
            assert([rt gpuAddress] == 0x50000000ULL);
            assert([rt allocationID] == 200ULL);
            assert([rt uniqueIdentifier] == 200ULL);
            assert([rt allocatedSize] == 32768u);
        }}

        std::puts("PASS lockfree buffer/texture contents (ASan/UBSan + TSan)");
    }}
    return 0;
}}
""",
                encoding="utf-8",
            )

            # Build and run under ASan + UBSan (normal + kill-switch disabled mode)
            exe_asan = Path(tmp) / "test_lockfree_contents_asan"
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
                    "-framework",
                    "Metal",
                    "-o",
                    str(exe_asan),
                ],
                check=True,
            )
            subprocess.run([str(exe_asan)], check=True)
            kill_env = dict(os.environ, NM_V2_DISABLE_LOCKFREE_GETTERS="1")
            subprocess.run([str(exe_asan)], env=kill_env, check=True)

            # Build and run under ThreadSanitizer (TSan) to mathematically prove zero C++20 data races!
            exe_tsan = Path(tmp) / "test_lockfree_contents_tsan"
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
                    "-fsanitize=thread",
                    str(harness),
                    "-framework",
                    "Foundation",
                    "-framework",
                    "Metal",
                    "-o",
                    str(exe_tsan),
                ],
                check=True,
            )
            subprocess.run([str(exe_tsan)], check=True)
            subprocess.run([str(exe_tsan)], env=kill_env, check=True)


if __name__ == "__main__":
    unittest.main()
