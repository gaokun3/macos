// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <Metal/Metal.h>
#import <IOSurface/IOSurface.h>

// For the NativeAdrenoMetal frontend. The caller owns the display pool and
// the source/target leases. Supply a signalled input and a FREE target.
// Only a successful command-buffer completion permits a flip. A target can
// return to the free list only after DPU retirement of the preceding flip.
@interface GaokunRotate : NSObject
- (instancetype)initWithGPU:(id<MTLDevice>)gpu;
- (instancetype)init NS_UNAVAILABLE;
- (BOOL)encodeFrom:(IOSurfaceRef)source to:(IOSurfaceRef)target
          commands:(id<MTLCommandBuffer>)commands;
@end
