#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests and Objective-C++ ASan/UBSan regressions for nm-objc-ws-async-ro-shadow.patch."""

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
WS_SHADOW_PATCH = ROOT / "gpu/native/nm-objc-ws-async-ro-shadow.patch"
POST_SUBMIT_PATCH = ROOT / "gpu/native/nm-post-submit.patch"
PLUGIN_BUILDER = ROOT / "tools/_lib/build_nm_a690_plugin.py"


def _nm_upstream() -> Path:
    env = os.environ.get("GK3_UPSTREAM_DIR")
    if env:
        return Path(env).expanduser().resolve() / "NativeMetal-latest"
    return ROOT / ".build/upstream/NativeMetal-latest"


class TestNmObjcWsAsyncRoShadow(unittest.TestCase):
    def test_patch_content_and_wiring(self):
        patch_txt = WS_SHADOW_PATCH.read_text(encoding="utf-8")
        self.assertIn("_sharedReadCount", patch_txt)
        self.assertIn("_shadowUploadHadDirectAlias", patch_txt)
        self.assertIn("_isSharedRead", patch_txt)
        self.assertIn("NM_V2_SYNC_SHADOW_READ", patch_txt)
        self.assertIn("tailHasSyncShadow", patch_txt)
        self.assertIn("sDirectWaitEnabled && !tailReservationsHeld", patch_txt)
        builder = PLUGIN_BUILDER.read_text(encoding="utf-8")
        self.assertIn("nm-objc-ws-async-ro-shadow.patch", builder)

    def test_patch_applies_with_post_submit_and_passes_objc_asan_regressions(self):
        src_mm = _nm_upstream() / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
        if not src_mm.is_file():
            self.skipTest("pinned NativeMetal-latest checkout not staged")
        with tempfile.TemporaryDirectory() as tmp:
            dst = Path(tmp) / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
            dst.parent.mkdir(parents=True)
            shutil.copyfile(src_mm, dst)
            # Also copy headers/rust stubs referenced by nm-post-submit.patch for full apply verification.
            for rel in (
                "objc/NativeAdrenoMetalV2/NativeMetalV2FFI.h",
                "rust/native-metal-v2-ffi/src/lib.rs",
            ):
                src_f = _nm_upstream() / rel
                dst_f = Path(tmp) / rel
                dst_f.parent.mkdir(parents=True, exist_ok=True)
                shutil.copyfile(src_f, dst_f)

            subprocess.run(["patch", "-p1", "-N", "-i", str(WEATHER_PATCH)], cwd=tmp, check=True, capture_output=True)
            for p in (GL_DEPTH_PATCH, BICUBIC_PATCH, RES_COMP_PATCH):
                subprocess.run(["git", "apply", "--no-index", str(p)], cwd=tmp, check=True)
            res = subprocess.run(
                ["git", "apply", "--no-index", str(WS_SHADOW_PATCH)],
                cwd=tmp,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            # Verify nm-post-submit.patch still applies cleanly on top!
            res_ps = subprocess.run(
                ["git", "apply", "--no-index", str(POST_SUBMIT_PATCH)],
                cwd=tmp,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res_ps.returncode, 0, res_ps.stderr)

            out = dst.read_text(encoding="utf-8")
            # Check all stage_ws_post_submit marker invariants stay unique.
            for marker in (
                "canAsync = (!_hasDirectCaptureWrite",
                "if (anySyncDirect) _hasDirectCaptureWrite = YES;",
                "nm_v2_gk_present(st->_dev, capFence, gkPanelVa) == gkproof::granted",
                "if (hasDirectCaptureWrite && capFence != 0ULL)",
            ):
                self.assertEqual(out.count(marker), 1, f"marker count mismatch: {marker}")

            # Extract exact staged logic blocks for Objective-C++ ARC + ASan/UBSan behavioral testing:
            # 1) Reservation claim loop in _acquireShadowReservationsForEntries
            acq_start = out.index("        const BOOL allowSharedRead = !nm_v2_sync_shadow_read_enabled();")
            acq_end = out.index("        uint64_t leaseId = 0ULL;", acq_start)
            acq_block = out[acq_start:acq_end]

            # 2) Release method _releaseShadowReservationsForEntries
            rel_start = out.index("- (void)_releaseShadowReservationsForEntries:(NSArray<NMV2ShadowSyncEntry *> *)entries {")
            rel_end = out.index("- (BOOL)_prepareShadowEntriesForSubmit:", rel_start)
            rel_method = out[rel_start:rel_end]

            # 3) Downgrade block at end of _prepareShadowEntriesForSubmit
            dg_start = out.index("    if (!nm_v2_sync_shadow_read_enabled() && _shadowCond) {")
            dg_end = out.index("    return YES;\n}", dg_start)
            downgrade_block = out[dg_start:dg_end]

            # 4) tailHasSyncShadow + needSyncRetire calculation
            ret_start = out.index("    BOOL tailHasSyncShadow = NO;")
            ret_end = out.index("    const BOOL needSyncRetire = tailHasSyncShadow || hasShadowedPresent;", ret_start) + len(
                "    const BOOL needSyncRetire = tailHasSyncShadow || hasShadowedPresent;"
            )
            retire_block = out[ret_start:ret_end]

            # 5) commitAndWaitUntilSubmitted canAsync calculation
            caw_start = out.index("                BOOL hasSyncShadow = NO;")
            caw_end = out.index("                            _error == nil);", caw_start) + len(
                "                            _error == nil);"
            )
            caw_block = out[caw_start:caw_end]

            harness = Path(tmp) / "test_ws_async_ro_shadow.mm"
            harness.write_text(
                f"""
#import <Foundation/Foundation.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <os/lock.h>
#include <thread>
#include <vector>

enum NMV2ShadowAccessFlags : uint32_t {{
    kNMV2ShadowAccessShadowRead = 1u << 0,
    kNMV2ShadowAccessShadowWrite = 1u << 1,
    kNMV2ShadowAccessDirectRead = 1u << 2,
    kNMV2ShadowAccessDirectWrite = 1u << 3,
}};

enum NMV2IoSurfaceShadowRootState : uint32_t {{
    NMV2IoSurfaceShadowRootStateActive = 1,
    NMV2IoSurfaceShadowRootStateDestroying = 2,
    NMV2IoSurfaceShadowRootStateFaulted = 3,
}};

struct NMV2PhysRange {{ uint64_t byteExtent; }};
struct FakeSurface {{ std::atomic<uint32_t> seed{{1u}}; }};

static inline uint32_t IOSurfaceGetSeed(IOSurfaceRef s) {{
    return s ? reinterpret_cast<FakeSurface *>(s)->seed.load(std::memory_order_acquire) : 0u;
}}

static bool gSyncShadowRead = false;
static inline BOOL nm_v2_sync_shadow_read_enabled(void) {{ return gSyncShadowRead ? YES : NO; }}

@interface NMV2BackendBox : NSObject {{
@public
    os_unfair_lock _didModifyFastLock;
    std::atomic<uint32_t> _liveShadowRootCount;
}}
@end
@implementation NMV2BackendBox
- (instancetype)init {{
    self = [super init];
    if (self) _didModifyFastLock = OS_UNFAIR_LOCK_INIT;
    return self;
}}
@end

@interface NMV2IoSurfaceShadowRoot : NSObject {{
@public
    IOSurfaceRef _iosurface;
    NMV2PhysRange _physRange;
    uint32_t _refCount;
    NMV2IoSurfaceShadowRootState _state;
    BOOL _reserved;
    uint32_t _sharedReadCount;
    BOOL _pendingWriteback;
    uint32_t _pendingCommittedWriteCount;
    BOOL _shadowHasValidData;
    BOOL _shadowUploadHadDirectAlias;
    BOOL _directNeedsCpuClean;
    uint32_t _lastSyncedSeed;
    BOOL _faulted;
}}
@end
@implementation NMV2IoSurfaceShadowRoot
@end

@interface NMV2ShadowSyncEntry : NSObject {{
@public
    NMV2IoSurfaceShadowRoot *_root;
    uint32_t _accessFlags;
    BOOL _isSharedRead;
}}
@end
@implementation NMV2ShadowSyncEntry
@end

@interface FakeDeviceState : NSObject {{
@public
    NSCondition *_shadowCond;
    NSMutableArray<NMV2IoSurfaceShadowRoot *> *_liveShadowRoots;
    std::atomic<uint32_t> _liveShadowRootCount;
    NMV2BackendBox *_backendBox;
    BOOL _hasCommittedDirectWrite;
    BOOL _hasInFlightDirectAccess;
}}
- (BOOL)_hasCommittedDirectWriteOverlappingLocked:(NMV2PhysRange)r;
- (BOOL)_hasInFlightDirectAccessOverlappingLocked:(NMV2PhysRange)r
                                       writesOnly:(BOOL)w
                                 gpuSubmittedOnly:(BOOL)g
                                      skipLeaseId:(uint64_t)lid;
- (void)_acquireMerged:(NSArray<NMV2ShadowSyncEntry *> *)merged;
- (void)_downgradeAfterUpload:(NSArray<NMV2ShadowSyncEntry *> *)entries;
- (void)_releaseShadowReservationsForEntries:(NSArray<NMV2ShadowSyncEntry *> *)entries;
@end

@implementation FakeDeviceState
- (instancetype)init {{
    self = [super init];
    if (self) {{
        _shadowCond = [[NSCondition alloc] init];
        _liveShadowRoots = [[NSMutableArray alloc] init];
        _backendBox = [[NMV2BackendBox alloc] init];
    }}
    return self;
}}
- (BOOL)_hasCommittedDirectWriteOverlappingLocked:(NMV2PhysRange)r {{ (void)r; return _hasCommittedDirectWrite; }}
- (BOOL)_hasInFlightDirectAccessOverlappingLocked:(NMV2PhysRange)r
                                       writesOnly:(BOOL)w
                                 gpuSubmittedOnly:(BOOL)g
                                      skipLeaseId:(uint64_t)lid {{
    (void)r; (void)w; (void)g; (void)lid;
    return _hasInFlightDirectAccess;
}}
- (void)_acquireMerged:(NSArray<NMV2ShadowSyncEntry *> *)merged {{
    [_shadowCond lock];
    for (;;) {{
{acq_block}
        [_shadowCond unlock];
        return;
    }}
}}
- (void)_downgradeAfterUpload:(NSArray<NMV2ShadowSyncEntry *> *)entries {{
{downgrade_block}
}}
{rel_method}
@end

static BOOL evalNeedSyncRetire(BOOL tailReservationsHeld,
                               NSArray<NMV2ShadowSyncEntry *> *mergedTailShadowSyncs,
                               BOOL hasShadowedPresent) {{
{retire_block}
    return needSyncRetire;
}}

static BOOL evalCanAsync(BOOL _hasDirectCaptureWrite,
                         NSArray *_presentedDrawables,
                         BOOL _hasEventWaits,
                         NSArray<NMV2ShadowSyncEntry *> *_curBatchShadowSyncs,
                         NSArray *_committedShadowWriteRoots,
                         NSError *_error) {{
    BOOL canAsync = NO;
{caw_block}
    return canAsync;
}}

int main() {{
    @autoreleasepool {{
        FakeDeviceState *st = [[FakeDeviceState alloc] init];
        FakeSurface surf;
        NMV2IoSurfaceShadowRoot *root = [[NMV2IoSurfaceShadowRoot alloc] init];
        root->_iosurface = reinterpret_cast<IOSurfaceRef>(&surf);
        root->_physRange = NMV2PhysRange{{4096ULL}};
        root->_refCount = 1u;
        root->_state = NMV2IoSurfaceShadowRootStateActive;
        root->_shadowHasValidData = NO;
        root->_lastSyncedSeed = 0u;
        [st->_liveShadowRoots addObject:root];

        // 1. First read on cold shadow root takes exclusive _reserved, then downgrades after upload.
        NMV2ShadowSyncEntry *e1 = [[NMV2ShadowSyncEntry alloc] init];
        e1->_root = root;
        e1->_accessFlags = kNMV2ShadowAccessShadowRead;
        [st _acquireMerged:@[e1]];
        assert(root->_reserved == YES && root->_sharedReadCount == 0u && e1->_isSharedRead == NO);
        assert(evalNeedSyncRetire(YES, @[e1], NO) == YES);

        // Simulate upload completion (no direct alias) -> downgrade to shared read.
        [st->_shadowCond lock];
        root->_shadowHasValidData = YES;
        root->_lastSyncedSeed = 1u;
        root->_shadowUploadHadDirectAlias = NO;
        [st->_shadowCond unlock];
        [st _downgradeAfterUpload:@[e1]];
        assert(root->_reserved == NO && root->_sharedReadCount == 1u && e1->_isSharedRead == YES);
        assert(evalNeedSyncRetire(YES, @[e1], NO) == NO);
        assert(evalNeedSyncRetire(YES, @[e1], YES) == YES); // shadowed present still sync!

        // 2. Second concurrent pure reader acquires _sharedReadCount == 2 without blocking!
        NMV2ShadowSyncEntry *e2 = [[NMV2ShadowSyncEntry alloc] init];
        e2->_root = root;
        e2->_accessFlags = kNMV2ShadowAccessShadowRead;
        [st _acquireMerged:@[e2]];
        assert(root->_reserved == NO && root->_sharedReadCount == 2u && e2->_isSharedRead == YES);
        assert(evalNeedSyncRetire(YES, @[e2], NO) == NO);

        // 3. Concurrent exclusive writer MUST wait until BOTH shared readers release!
        std::atomic<bool> writerAcquired{{false}};
        NMV2ShadowSyncEntry *ew = [[NMV2ShadowSyncEntry alloc] init];
        ew->_root = root;
        ew->_accessFlags = kNMV2ShadowAccessShadowWrite;
        std::thread writer([&]() {{
            [st _acquireMerged:@[ew]];
            assert(root->_reserved == YES && root->_sharedReadCount == 0u && ew->_isSharedRead == NO);
            assert(root->_pendingWriteback == YES);
            writerAcquired.store(true, std::memory_order_release);
        }});
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        assert(!writerAcquired.load(std::memory_order_acquire));
        [st _releaseShadowReservationsForEntries:@[e1]];
        std::this_thread::sleep_for(std::chrono::milliseconds(15));
        assert(!writerAcquired.load(std::memory_order_acquire));
        [st _releaseShadowReservationsForEntries:@[e2]];
        writer.join();
        assert(writerAcquired.load(std::memory_order_acquire));
        assert(evalNeedSyncRetire(YES, @[ew], NO) == YES);
        [st _releaseShadowReservationsForEntries:@[ew]];
        assert(root->_reserved == NO && root->_sharedReadCount == 0u && root->_pendingWriteback == NO);

        // 4. Seed change forces exclusive path (cannot share stale shadow BO).
        surf.seed.store(2u, std::memory_order_release);
        NMV2ShadowSyncEntry *e3 = [[NMV2ShadowSyncEntry alloc] init];
        e3->_root = root;
        e3->_accessFlags = kNMV2ShadowAccessShadowRead;
        [st _acquireMerged:@[e3]];
        assert(root->_reserved == YES && root->_sharedReadCount == 0u && e3->_isSharedRead == NO);
        [st _releaseShadowReservationsForEntries:@[e3]];
        surf.seed.store(1u, std::memory_order_release);

        // 5. Direct alias prevents downgrade and keeps synchronous retire.
        NMV2ShadowSyncEntry *e4 = [[NMV2ShadowSyncEntry alloc] init];
        e4->_root = root;
        e4->_accessFlags = kNMV2ShadowAccessShadowRead;
        [st->_shadowCond lock];
        root->_shadowUploadHadDirectAlias = YES;
        [st->_shadowCond unlock];
        [st _acquireMerged:@[e4]];
        assert(root->_reserved == YES && e4->_isSharedRead == NO);
        [st _downgradeAfterUpload:@[e4]];
        assert(root->_reserved == YES && root->_sharedReadCount == 0u && e4->_isSharedRead == NO);
        [st _releaseShadowReservationsForEntries:@[e4]];
        [st->_shadowCond lock];
        root->_shadowUploadHadDirectAlias = NO;
        [st->_shadowCond unlock];

        // 6. Fault quarantine clears _sharedReadCount without underflow on subsequent release.
        NMV2ShadowSyncEntry *e5 = [[NMV2ShadowSyncEntry alloc] init];
        e5->_root = root;
        e5->_accessFlags = kNMV2ShadowAccessShadowRead;
        [st _acquireMerged:@[e5]];
        assert(root->_sharedReadCount == 1u);
        [st->_shadowCond lock];
        root->_faulted = YES;
        root->_state = NMV2IoSurfaceShadowRootStateFaulted;
        root->_sharedReadCount = 0u;
        [st->_liveShadowRoots removeObjectIdenticalTo:root];
        [st->_shadowCond unlock];
        [st _releaseShadowReservationsForEntries:@[e5]];
        assert(root->_sharedReadCount == 0u && e5->_isSharedRead == NO);

        // 7. commitAndWaitUntilSubmitted canAsync checks.
        NMV2ShadowSyncEntry *roEntry = [[NMV2ShadowSyncEntry alloc] init];
        roEntry->_root = root;
        roEntry->_accessFlags = kNMV2ShadowAccessShadowRead;
        NMV2ShadowSyncEntry *rwEntry = [[NMV2ShadowSyncEntry alloc] init];
        rwEntry->_root = root;
        rwEntry->_accessFlags = kNMV2ShadowAccessShadowRead | kNMV2ShadowAccessShadowWrite;
        assert(evalCanAsync(NO, @[], NO, @[roEntry], @[], nil) == YES);
        assert(evalCanAsync(NO, @[], NO, @[roEntry, rwEntry], @[], nil) == NO);
        gSyncShadowRead = true;
        assert(evalCanAsync(NO, @[], NO, @[roEntry], @[], nil) == NO);
        gSyncShadowRead = false;

        std::puts("PASS ws async ro shadow (ASan/UBSan)");
    }}
    return 0;
}}
""",
                encoding="utf-8",
            )
            exe = Path(tmp) / "test_ws_async_ro_shadow"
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
