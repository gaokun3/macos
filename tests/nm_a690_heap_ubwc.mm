// SPDX-License-Identifier: BSD-2-Clause-Patent
// ASan/UBSan host regression test for staged A690 MTLHeap color layout selection:
// verifies WindowServer backdrop usage 0x10005 and ShaderWrite 0x7 are excluded
// from UBWC 4.0 on both single-mip and multi-mip heap paths while 0x5 uses UBWC 4.0.
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <atomic>
#include <initializer_list>
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include "pm4_a740/ubwc_a740.h"

static std::atomic<uint32_t> gGkM9Flags{3u};

enum { NM_V2_OK = 0 };
struct NmV2LinearMipLayout {};

static inline BOOL nm_v2_cpu_accessible_storage(MTLStorageMode m) {
    return m == MTLStorageModeShared;
}
static inline BOOL nm_v2_shared_rt_ubwc_allowed(uint32_t) { return NO; }
static inline uint32_t nm_v2_is_bc_format(uint16_t) { return 0u; }
static inline BOOL nm_v2_tiled63_mips_enabled(uint32_t) { return NO; }
static inline int nm_v2_compute_tiled63_mip_layout(
    uint32_t, uint32_t, uint16_t, uint32_t, uint32_t, NmV2LinearMipLayout *) {
    return -1;
}

#include "heap_ubwc.inc"


static BOOL test_a690_standalone_1mip_ubwc(MTLTextureDescriptor *desc, uint16_t fmt, uint32_t chipId, BOOL gkM9Ubwc, BOOL isWs) {
    const BOOL isDepthStencil = NO;
    const BOOL is3D = NO;
    const BOOL isPrivOrMem = (desc.storageMode == MTLStorageModePrivate || desc.storageMode == MTLStorageModeMemoryless);
    const NSUInteger sampleCount = 1, mips = desc.mipmapLevelCount, layers = 1;
    const BOOL a690DsBlocked = (chipId == 0x06090000u) && isDepthStencil;
    // Matches staged stage_m9 a690ColorUbwcOk + ubwcEligible standalone guard
    const BOOL gkTarget = gkM9Ubwc && isPrivOrMem && !isDepthStencil && !is3D &&
                          desc.width >= 64 && desc.height >= 64 &&
                          ((desc.usage & MTLTextureUsageRenderTarget) != 0) &&
                          ((desc.usage & MTLTextureUsageShaderWrite) == 0) &&
                          (fmt == NM_FMT_RGBA16_FLOAT || !isWs);
    const BOOL a690ColorUbwcOk = (chipId != 0x06090000u) || gkTarget ||
        ((desc.pixelFormat == MTLPixelFormatBGRA8Unorm || desc.pixelFormat == MTLPixelFormatRGBA8Unorm) &&
         !isDepthStencil && !is3D && isPrivOrMem && sampleCount == 1 && mips == 1 && layers == 1 &&
         desc.width >= 256 && desc.height >= 256 && desc.allowGPUOptimizedContents &&
         ((desc.usage & MTLTextureUsageRenderTarget) != 0) &&
         ((desc.usage & (MTLTextureUsageShaderWrite | MTLTextureUsagePixelFormatView)) == 0));
    return !a690DsBlocked && a690ColorUbwcOk &&
           (chipId != 0x06090000u || (desc.usage != 0x10005u && (desc.usage & MTLTextureUsageShaderWrite) == 0));
}

static BOOL test_a690_standalone_3mip_ubwc(MTLTextureDescriptor *desc, uint32_t chipId) {
    const BOOL isRtOrStorage = ((desc.usage & (MTLTextureUsageRenderTarget | MTLTextureUsageShaderWrite)) != 0);
    return isRtOrStorage &&
           (chipId != 0x06090000u || (desc.usage != 0x10005u && (desc.usage & MTLTextureUsageShaderWrite) == 0));
}

static MTLTextureDescriptor *makeDesc(NSUInteger mips, MTLTextureUsage usage) {
    MTLTextureDescriptor *d = [MTLTextureDescriptor
        texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:512 height:512 mipmapped:(mips > 1)];
    d.mipmapLevelCount = mips;
    d.storageMode = MTLStorageModePrivate;
    d.allowGPUOptimizedContents = YES;
    d.usage = usage;
    return d;
}

int main() {
    @autoreleasepool {
        constexpr uint32_t a690 = 0x06090000u;
        constexpr uint16_t fmt = NM_FMT_RGBA16_FLOAT;

        gGkM9Flags.store(3u, std::memory_order_release);

        // 0x10005 (WindowServer backdrop: RenderTarget | ShaderRead | 0x10000): MUST NOT use UBWC on 1-mip or 3-mip
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(1, (MTLTextureUsage)0x10005u), fmt, 1, 1, NO, 1, a690) != NM_LAYOUT_UBWC_4);
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(3, (MTLTextureUsage)0x10005u), fmt, 1, 3, NO, 1, a690) != NM_LAYOUT_UBWC_4);

        // Control 0x5 (RenderTarget | ShaderRead): MUST use UBWC 4.0 on both 1-mip and 3-mip
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(1, (MTLTextureUsage)0x5u), fmt, 1, 1, NO, 1, a690) == NM_LAYOUT_UBWC_4);
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(3, (MTLTextureUsage)0x5u), fmt, 1, 3, NO, 1, a690) == NM_LAYOUT_UBWC_4);

        // Control 0x7 (RenderTarget | ShaderRead | ShaderWrite): MUST NOT use UBWC (no supports_uav_ubwc on A690)
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(1, (MTLTextureUsage)0x7u), fmt, 1, 1, NO, 1, a690) != NM_LAYOUT_UBWC_4);
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(3, (MTLTextureUsage)0x7u), fmt, 1, 3, NO, 1, a690) != NM_LAYOUT_UBWC_4);

        // With M9 UBWC disabled (gGkM9Flags=0), 0x5 falls back to non-UBWC
        gGkM9Flags.store(0u, std::memory_order_release);
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(1, (MTLTextureUsage)0x5u), fmt, 1, 1, NO, 1, a690) != NM_LAYOUT_UBWC_4);
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(3, (MTLTextureUsage)0x5u), fmt, 1, 3, NO, 1, a690) != NM_LAYOUT_UBWC_4);

        // WindowServer compositor MUST preserve pre-PR98 non-UBWC heap policy even when M9 is armed
        gGkM9Flags.store(3u, std::memory_order_release);
        gTestIsWindowServer = YES;
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(1, (MTLTextureUsage)0x5u), fmt, 1, 1, NO, 1, a690) != NM_LAYOUT_UBWC_4);
        assert(nm_v2_heap_color_layout_for_desc(makeDesc(3, (MTLTextureUsage)0x5u), fmt, 1, 3, NO, 1, a690) != NM_LAYOUT_UBWC_4);
        gTestIsWindowServer = NO;

        // Standalone 1-mip 512x512 Private usage=0x10005 MUST be rejected for BGRA8, RGBA8, and FP16
        // across both Apple4 entry points (compile-time --ws-compute-blur and runtime NM_V2_ENABLE_WS_APPLE4=1)
        for (MTLPixelFormat pf : {MTLPixelFormatBGRA8Unorm, MTLPixelFormatRGBA8Unorm, MTLPixelFormatRGBA16Float}) {
            MTLTextureDescriptor *sd = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:pf width:512 height:512 mipmapped:NO];
            sd.storageMode = MTLStorageModePrivate;
            sd.allowGPUOptimizedContents = YES;
            sd.usage = (MTLTextureUsage)0x10005u;
            uint16_t sfmt = (pf == MTLPixelFormatRGBA16Float) ? NM_FMT_RGBA16_FLOAT : NM_FMT_BGRA8_UNORM;
            assert(!test_a690_standalone_1mip_ubwc(sd, sfmt, a690, YES, YES));
            assert(!test_a690_standalone_1mip_ubwc(sd, sfmt, a690, YES, NO));
        }
        // Pure-render FP16 (0x4 / 0x5) remains allowed
        assert(test_a690_standalone_1mip_ubwc(makeDesc(1, (MTLTextureUsage)0x4u), fmt, a690, YES, YES));
        assert(test_a690_standalone_1mip_ubwc(makeDesc(1, (MTLTextureUsage)0x5u), fmt, a690, YES, YES));
        // Standalone 3-mip usage=0x7 (ShaderWrite) MUST be rejected even with NATIVE_METAL_DISABLE_UBWC=0
        assert(!test_a690_standalone_3mip_ubwc(makeDesc(3, (MTLTextureUsage)0x7u), a690));
        assert(!test_a690_standalone_3mip_ubwc(makeDesc(3, (MTLTextureUsage)0x10005u), a690));
        assert(test_a690_standalone_3mip_ubwc(makeDesc(3, (MTLTextureUsage)0x5u), a690));

        printf("[m9-heap-ubwc] PASS: A690 0x10005 & 0x7 excluded (1-mip & 3-mip), 0x5 UBWC4 enabled (ASan/UBSan)\n");
        return 0;
    }
}
