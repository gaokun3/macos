#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline tests and Objective-C++ ASan/UBSan regressions for nm-objc-resource-completion.patch."""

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
PLUGIN_BUILDER = ROOT / "tools/_lib/build_nm_a690_plugin.py"
NM_UPSTREAM = ROOT / ".build/upstream/NativeMetal-latest"


class TestNmObjcResourceCompletion(unittest.TestCase):
    def test_patch_content_and_wiring(self):
        patch_txt = RES_COMP_PATCH.read_text(encoding="utf-8")
        self.assertIn("nm_v2_gpu_use_heap_counter(", patch_txt)
        self.assertIn("nm_v2_gpu_use_pending(self)", patch_txt)
        self.assertIn("nm_v2_gpu_use_wait(self, st)", patch_txt)
        self.assertIn("tNMV2ActiveSubmitQueue != nullptr", patch_txt)
        self.assertIn("timedOutGpuUses.swap(_gpuUsesHeld)", patch_txt)
        self.assertIn("recycleSt->_timedOutGpuUses", patch_txt)
        self.assertIn("nm_v2_gpu_uses_end(_timedOutGpuUses)", patch_txt)
        builder = PLUGIN_BUILDER.read_text(encoding="utf-8")
        self.assertIn("nm-objc-resource-completion.patch", builder)

    def test_patch_applies_and_passes_objc_asan_behavioral_regressions(self):
        src_mm = NM_UPSTREAM / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
        if not src_mm.is_file():
            self.skipTest("pinned NativeMetal-latest checkout not staged")
        with tempfile.TemporaryDirectory() as tmp:
            dst = Path(tmp) / "objc/NativeAdrenoMetalV2/NativeAdrenoMetalV2.mm"
            dst.parent.mkdir(parents=True)
            shutil.copyfile(src_mm, dst)
            subprocess.run(["patch", "-p1", "-N", "-i", str(WEATHER_PATCH)], cwd=tmp, check=True, capture_output=True)
            subprocess.run(["git", "apply", "--no-index", str(GL_DEPTH_PATCH)], cwd=tmp, check=True)
            subprocess.run(["git", "apply", "--no-index", str(BICUBIC_PATCH)], cwd=tmp, check=True)
            res = subprocess.run(
                ["git", "apply", "--no-index", str(RES_COMP_PATCH)],
                cwd=tmp,
                capture_output=True,
                text=True,
            )
            self.assertEqual(res.returncode, 0, res.stderr)
            out = dst.read_text(encoding="utf-8")
            self.assertEqual(out.count("if (nm_v2_gpu_use_pending(self)) return NO;"), 2)
            self.assertEqual(out.count("nm_v2_gpu_use_wait(self, st);"), 2)
            self.assertIn("nm_v2_gpu_uses_end(_timedOutGpuUses);", out)
            self.assertIn("[cb _beginGpuUses];", out)
            self.assertIn("[self _beginGpuUses];", out)

            # Extract the exact staged helpers, _beginGpuUses, completion quarantine/release
            # block, and device-state teardown drain from the patched NativeAdrenoMetalV2.mm
            # and run behavioral regressions under ARC + ASan/UBSan.
            h_start = out.index("static std::mutex gNMV2GpuUseMutex;")
            h_end = out.index("struct NMV2ThreadPtrScope {", h_start)
            helpers_code = out[h_start:h_end]

            b_start = out.index("- (void)_beginGpuUses {")
            b_end = out.index("- (id<MTLDevice>)device {", b_start)
            begin_code = out[b_start:b_end]

            c_start = out.index("        if (!fenceRetired) {\n            if (_retainedObjects.count > 0) {\n                toQuarantine = [_retainedObjects copy];")
            c_end = out.index("        [_retainedObjects removeAllObjects];", c_start)
            complete_lock_code = out[c_start:c_end]

            q_start = out.index("    if ((toQuarantine.count > 0 || !timedOutGpuUses.empty()) && recycleSt) {")
            q_end = out.index("    toQuarantine = nil;", q_start)
            quarantine_transfer_code = out[q_start:q_end]

            harness = Path(tmp) / "test_res_comp.mm"
            harness.write_text(
                r"""
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#include <atomic>
#include <cassert>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <mutex>
#include <thread>
#include <vector>

#define NMV2_LOCK(obj) @synchronized(obj)
enum { NM_V2_OK = 0, NM_V2_ERR_EMIT = -1, NM_V2_ERR_TIMEOUT = -2 };

static char kNMV2PresentQueueKey = 0;
static char kNMV2CompletionQueueKey = 0;
static char kNMV2SubmitQueueKey = 0;
static thread_local const void *tNMV2ActiveSubmitQueue = nullptr;
static uint64_t gWaitTimeoutNs = 50ULL * 1000ULL * 1000ULL;
static uint64_t nm_v2_fence_wait_timeout_ns(void) { return gWaitTimeoutNs; }

struct MockRtExecutor {
    bool isCurrent = false;
    bool isCurrentThread() const { return isCurrent; }
};

@class NMV2Heap;
@class NMV2Buffer;
@class NMV2Texture;

static void nm_v2_gpu_uses_end(std::vector<std::atomic<uint32_t> *> &uses);

@interface NMV2DeviceState : NSObject {
@public
    std::shared_ptr<MockRtExecutor> _rtCompletionExecutor;
    NSMutableArray *_timedOutRetained;
    std::vector<std::atomic<uint32_t> *> _timedOutGpuUses;
}
@end
@implementation NMV2DeviceState
- (instancetype)init {
    self = [super init];
    if (self) {
        _timedOutRetained = [[NSMutableArray alloc] init];
    }
    return self;
}
- (void)dealloc {
    __attribute__((objc_precise_lifetime)) NSMutableArray *droppedTimedOut = nil;
    nm_v2_gpu_uses_end(_timedOutGpuUses);
    droppedTimedOut = _timedOutRetained;
    _timedOutRetained = nil;
    droppedTimedOut = nil;
}
@end

@interface NMV2Heap : NSObject {
@public
    std::atomic<uint32_t> _gpuUses;
}
@end
@implementation NMV2Heap
@end

@interface NMV2Buffer : NSObject {
@public
    NMV2Heap *_heap;
    std::atomic<uint32_t> _gpuUses;
}
@end
@implementation NMV2Buffer
@end

@interface NMV2Texture : NSObject {
@public
    NMV2Buffer *_parentBuffer;
    NMV2Texture *_parentTexture;
    NMV2Heap *_heap;
    std::atomic<uint32_t> _gpuUses;
}
@end
@implementation NMV2Texture
@end

"""
                + helpers_code + "\n"
                + r"""
@interface NMV2CommandBuffer : NSObject {
@public
    NSMutableArray *_retainedObjects;
    std::vector<std::atomic<uint32_t> *> _gpuUsesHeld;
    BOOL _gpuUsesBegun;
    BOOL _completing;
    BOOL _finished;
}
- (void)_beginGpuUses;
- (void)_finishWithWrc:(int32_t)wrc fenceRetired:(BOOL)fenceRetired deviceState:(NMV2DeviceState *)recycleSt;
@end

@implementation NMV2CommandBuffer
- (instancetype)init {
    self = [super init];
    if (self) {
        _retainedObjects = [[NSMutableArray alloc] init];
    }
    return self;
}
"""
                + begin_code + "\n"
                + r"""
- (void)_finishWithWrc:(int32_t)wrc fenceRetired:(BOOL)fenceRetired deviceState:(NMV2DeviceState *)recycleSt {
    __attribute__((objc_precise_lifetime)) NSArray *retiredToRecycle = nil;
    __attribute__((objc_precise_lifetime)) NSArray *droppedRetained = nil;
    __attribute__((objc_precise_lifetime)) NSArray *toQuarantine = nil;
    std::vector<std::atomic<uint32_t> *> timedOutGpuUses;
    NMV2_LOCK(self) {
        _finished = YES;
"""
                + complete_lock_code + "\n"
                + r"""
        [_retainedObjects removeAllObjects];
    }
"""
                + quarantine_transfer_code + "\n"
                + r"""
    toQuarantine = nil;
    droppedRetained = nil;
    retiredToRecycle = nil;
}
- (void)dealloc {
    nm_v2_gpu_uses_end(_gpuUsesHeld);
}
@end

int main() {
    @autoreleasepool {
        NMV2DeviceState *st = [[NMV2DeviceState alloc] init];

        // 1. Direct retention + normal retirement on plain buffer, heap texture, texture view,
        //    and buffer-backed texture.
        {
            NMV2Buffer *plainBuf = [[NMV2Buffer alloc] init];
            NMV2Texture *rootTex = [[NMV2Texture alloc] init];
            NMV2Texture *viewTex = [[NMV2Texture alloc] init];
            viewTex->_parentTexture = rootTex;
            NMV2Texture *bufTex = [[NMV2Texture alloc] init];
            bufTex->_parentBuffer = plainBuf;

            NMV2CommandBuffer *cb = [[NMV2CommandBuffer alloc] init];
            [cb->_retainedObjects addObject:viewTex];
            [cb->_retainedObjects addObject:bufTex];
            [cb _beginGpuUses];

            assert(nm_v2_gpu_use_pending(plainBuf));
            assert(nm_v2_gpu_use_pending(bufTex));
            assert(nm_v2_gpu_use_pending(rootTex));
            assert(nm_v2_gpu_use_pending(viewTex));

            [cb _finishWithWrc:NM_V2_OK fenceRetired:YES deviceState:st];
            assert(!nm_v2_gpu_use_pending(plainBuf));
            assert(!nm_v2_gpu_use_pending(bufTex));
            assert(!nm_v2_gpu_use_pending(rootTex));
            assert(!nm_v2_gpu_use_pending(viewTex));
            assert(st->_timedOutRetained.count == 0);
            assert(st->_timedOutGpuUses.empty());
        }

        // 2. Heap-only retention (useHeap: for indirect reads):
        //    ONLY the heap is in _retainedObjects; child views keep _heap == nil!
        //    ALL four (heapTex, viewOfHeapTex, nestedView, heapBuf, texFromHeapBuf,
        //    viewOfBufTex) MUST report pending=true and wake cleanly on waitUntilComplete.
        {
            NMV2Heap *heap = [[NMV2Heap alloc] init];
            NMV2Texture *heapTex = [[NMV2Texture alloc] init];
            heapTex->_heap = heap;
            NMV2Texture *viewOfHeapTex = [[NMV2Texture alloc] init];
            viewOfHeapTex->_parentTexture = heapTex;
            assert(viewOfHeapTex->_heap == nil); // never copies heap ownership onto view
            NMV2Texture *nestedView = [[NMV2Texture alloc] init];
            nestedView->_parentTexture = viewOfHeapTex;
            assert(nestedView->_heap == nil);

            NMV2Buffer *heapBuf = [[NMV2Buffer alloc] init];
            heapBuf->_heap = heap;
            NMV2Texture *texFromHeapBuf = [[NMV2Texture alloc] init];
            texFromHeapBuf->_parentBuffer = heapBuf;
            assert(texFromHeapBuf->_heap == nil);
            NMV2Texture *viewOfBufTex = [[NMV2Texture alloc] init];
            viewOfBufTex->_parentTexture = texFromHeapBuf;
            assert(viewOfBufTex->_heap == nil);

            NMV2CommandBuffer *cb = [[NMV2CommandBuffer alloc] init];
            [cb->_retainedObjects addObject:heap];
            [cb _beginGpuUses];

            assert(heap->_gpuUses.load() == 1u);
            assert(heapTex->_gpuUses.load() == 0u);
            assert(heapBuf->_gpuUses.load() == 0u);
            assert(nm_v2_gpu_use_pending(heapTex));
            assert(nm_v2_gpu_use_pending(viewOfHeapTex));
            assert(nm_v2_gpu_use_pending(nestedView));
            assert(nm_v2_gpu_use_pending(heapBuf));
            assert(nm_v2_gpu_use_pending(texFromHeapBuf));
            assert(nm_v2_gpu_use_pending(viewOfBufTex));

            // Verify nm_v2_gpu_use_wait() on a heap-only view blocks until heap completes!
            std::atomic<bool> completed{false};
            std::thread finisher([&] {
                std::this_thread::sleep_for(std::chrono::milliseconds(15));
                completed.store(true, std::memory_order_release);
                [cb _finishWithWrc:NM_V2_OK fenceRetired:YES deviceState:st];
            });
            nm_v2_gpu_use_wait(viewOfHeapTex, st);
            assert(completed.load(std::memory_order_acquire));
            finisher.join();

            assert(!nm_v2_gpu_use_pending(heapTex));
            assert(!nm_v2_gpu_use_pending(viewOfHeapTex));
            assert(!nm_v2_gpu_use_pending(nestedView));
            assert(!nm_v2_gpu_use_pending(heapBuf));
            assert(!nm_v2_gpu_use_pending(texFromHeapBuf));
            assert(!nm_v2_gpu_use_pending(viewOfBufTex));
        }

        // 3. Pre-submit rejection (fenceRetired == YES, wrc != NM_V2_OK):
        //    MUST release counts immediately and NOT quarantine.
        {
            NMV2Buffer *preRejectBuf = [[NMV2Buffer alloc] init];
            NMV2CommandBuffer *cb = [[NMV2CommandBuffer alloc] init];
            [cb->_retainedObjects addObject:preRejectBuf];
            [cb _beginGpuUses];
            assert(nm_v2_gpu_use_pending(preRejectBuf));

            [cb _finishWithWrc:NM_V2_ERR_EMIT fenceRetired:YES deviceState:st];
            assert(!nm_v2_gpu_use_pending(preRejectBuf));
            assert(st->_timedOutRetained.count == 0);
            assert(st->_timedOutGpuUses.empty());
        }

        // 4. Unretired submitted GPU fence (fenceRetired == NO, timeout/fault):
        //    Plain buffer & heap-backed view MUST stay busy/incomplete even after CB finishes
        //    and CB deallocs, until NMV2DeviceState teardown drains quarantine safely!
        NMV2Buffer *timedOutPlainBuf = [[NMV2Buffer alloc] init];
        NMV2Heap *timedOutHeap = [[NMV2Heap alloc] init];
        NMV2Texture *timedOutHeapTex = [[NMV2Texture alloc] init];
        timedOutHeapTex->_heap = timedOutHeap;
        NMV2Texture *timedOutView = [[NMV2Texture alloc] init];
        timedOutView->_parentTexture = timedOutHeapTex;
        {
            NMV2DeviceState *ephemeralSt = [[NMV2DeviceState alloc] init];
            @autoreleasepool {
                NMV2CommandBuffer *cb = [[NMV2CommandBuffer alloc] init];
                [cb->_retainedObjects addObject:timedOutPlainBuf];
                [cb->_retainedObjects addObject:timedOutHeap];
                [cb _beginGpuUses];
                assert(nm_v2_gpu_use_pending(timedOutPlainBuf));
                assert(nm_v2_gpu_use_pending(timedOutView));

                [cb _finishWithWrc:NM_V2_ERR_TIMEOUT fenceRetired:NO deviceState:ephemeralSt];
                assert(cb->_gpuUsesHeld.empty());
            }
            // CB is now deallocated! Unretired resources MUST STILL report pending=true!
            assert(ephemeralSt->_timedOutRetained.count == 2);
            assert(ephemeralSt->_timedOutGpuUses.size() == 2);
            assert(nm_v2_gpu_use_pending(timedOutPlainBuf));
            assert(nm_v2_gpu_use_pending(timedOutView));
            // Bounded wait times out cleanly without hanging and resource remains pending!
            gWaitTimeoutNs = 5ULL * 1000ULL * 1000ULL;
            nm_v2_gpu_use_wait(timedOutPlainBuf, ephemeralSt);
            assert(nm_v2_gpu_use_pending(timedOutPlainBuf));
            // Device-state teardown drains _timedOutGpuUses BEFORE dropping _timedOutRetained.
            ephemeralSt = nil;
        }
        // After device teardown, counters are cleanly drained to 0 with zero UAF.
        assert(!nm_v2_gpu_use_pending(timedOutPlainBuf));
        assert(!nm_v2_gpu_use_pending(timedOutView));

        // 5. Unretired fence with nil deviceState fallback: drops counts before releasing objects (no leak/UAF).
        {
            NMV2Buffer *orphanBuf = [[NMV2Buffer alloc] init];
            NMV2CommandBuffer *cb = [[NMV2CommandBuffer alloc] init];
            [cb->_retainedObjects addObject:orphanBuf];
            [cb _beginGpuUses];
            [cb _finishWithWrc:NM_V2_ERR_TIMEOUT fenceRetired:NO deviceState:nil];
            assert(!nm_v2_gpu_use_pending(orphanBuf));
        }

        puts("PASS nm_objc_resource_completion ObjC++ ASan/UBSan (direct, heap-only views, pre-submit reject, unretired fence quarantine & teardown)");
    }
    return 0;
}
"""
            )
            exe = Path(tmp) / "test_res_comp"
            subprocess.run([
                "clang++", "-ObjC++", "-std=c++17", "-fobjc-arc", "-O1", "-g",
                "-Wall", "-Wextra", "-Werror",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-framework", "Foundation",
                str(harness), "-o", str(exe),
            ], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
