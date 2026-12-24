// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// Used only by newTextureWithDescriptor: in the A690 WindowServer plugin.
// Never reinterpret a linear IOSurface, buffer view or heap allocation.
static inline bool gk_private_target(MTLTextureDescriptor *desc, uint16_t format,
                                    uint32_t chip, bool enabled, bool compositor) {
    if (!enabled || !compositor || chip != 0x06090000u || !desc ||
        format != NM_FMT_RGBA16_FLOAT || desc.pixelFormat != MTLPixelFormatRGBA16Float ||
        desc.textureType != MTLTextureType2D || desc.storageMode != MTLStorageModePrivate ||
        desc.sampleCount != 1 || desc.mipmapLevelCount != 1 || desc.arrayLength != 1 ||
        desc.depth != 1 || desc.width != 2560 || desc.height != 1600 ||
        !desc.allowGPUOptimizedContents) return false;
    const auto usage = desc.usage;
    return usage == MTLTextureUsageRenderTarget ||
           usage == (MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead);
}
