// SPDX-License-Identifier: BSD-2-Clause-Patent
#import <Metal/Metal.h>
#include <cassert>
#include <cstdio>
#include "pm4_a740/ubwc_a740.h"
#include "GaokunPrivateTile.h"

int main() {
    @autoreleasepool {
        constexpr uint32_t chip = 0x06090000;
        constexpr uint16_t format = NM_FMT_RGBA16_FLOAT;
        MTLTextureDescriptor *d = [MTLTextureDescriptor
            texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:2560 height:1600 mipmapped:NO];
        d.storageMode = MTLStorageModePrivate;
        d.allowGPUOptimizedContents = YES;
        d.usage = MTLTextureUsageShaderRead | MTLTextureUsageRenderTarget;
        auto allowed = [&](MTLTextureDescriptor *x) { return gk_private_target(x, format, chip, true, true); };
        assert(allowed(d));
        assert(!allowed(nil));
        assert(!gk_private_target(d, format, chip, true, false));
        assert(!gk_private_target(d, format, chip, false, true));
        assert(!gk_private_target(d, format, 0x43050a01, true, true));
        assert(!gk_private_target(d, NM_FMT_RGBA8_UNORM, chip, true, true));
        for (NSUInteger i = 0; i < 64; ++i) {
            d.usage = (MTLTextureUsage)i;
            assert(allowed(d) == (i == 4 || i == 5));
        }
        d.usage = MTLTextureUsageRenderTarget;
#define DENY(field, value) do { MTLTextureDescriptor *changed = [d copy]; \
    changed.field = value; assert(!allowed(changed)); } while (0)
        DENY(storageMode, MTLStorageModeShared);
        DENY(storageMode, MTLStorageModeMemoryless);
        DENY(pixelFormat, MTLPixelFormatBGRA8Unorm);
        DENY(textureType, MTLTextureType2DArray);
        DENY(sampleCount, 2);
        DENY(mipmapLevelCount, 2);
        DENY(arrayLength, 2);
        DENY(depth, 2);
        DENY(width, 2559);
        DENY(height, 1599);
        DENY(allowGPUOptimizedContents, NO);
#undef DENY
        // Actual staged NativeMetal layout, Mesa 85fda3b fd6_layout.c.
        NmA740Tiled63Layout result{};
        assert(nm_a740_compute_tiled63_layout(2560, 1600, format, 1, 1, &result) == NM_EMIT_OK);
        assert(result.cpp == 8 && result.pitch_align_bytes == 512);
        assert(result.pixel_pitch == 20480 && result.pixel_height_aligned == 1600);
        assert(result.layer_size == 32768000 && result.total_bo_bytes == 32768000);
        std::puts("PASS private tile: window-server RGBA16Float, isolated 1x RT, exact 4K extent");
    }
}
