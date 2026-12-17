// SPDX-License-Identifier: BSD-2-Clause-Patent
#import "GaokunRotate.h"
#include <unistd.h>
#include "NativeHalfCodes.h"
#include "GaokunRotateAir.inc"
extern "C" id native_bridge_metal_library_with_air(const void *,size_t);

namespace {
constexpr size_t width=2560,height=1600;
constexpr uint32_t rgbHalf=0x52476841u,bgra=0x42475241u;
struct Surface {
    void *base;
    size_t size,pitch;
    bool get(IOSurfaceRef s,size_t w,size_t h,size_t pixelBytes,size_t page) {
        if(!s || IOSurfaceGetWidth(s)!=w || IOSurfaceGetHeight(s)!=h ||
           IOSurfaceGetPlaneCount(s)!=0 || IOSurfaceGetBytesPerElement(s)!=pixelBytes)return false;
        base=IOSurfaceGetBaseAddress(s);
        size=IOSurfaceGetAllocSize(s);
        pitch=IOSurfaceGetBytesPerRow(s);
        return base && size && size<=256u*1024u*1024u && !(uintptr_t(base)%page) &&
            !(size%page) && pitch>=w*pixelBytes && !(pitch%pixelBytes) &&
            pitch<=size/h && uintptr_t(base)<=UINTPTR_MAX-size;
    }
    id<MTLBuffer> map(id<MTLDevice> gpu,IOSurfaceRef surface) const {
        // The no-copy import may outlive this encoder. Keep the IOSurface
        // alive until the bridge releases the last reference to its BO.
        id owner=(__bridge id)surface;
        id<MTLBuffer> b=[gpu newBufferWithBytesNoCopy:base length:size
            options:MTLResourceStorageModeShared deallocator:^(void *,NSUInteger) {
                (void)owner;
            }];
        return b && b.contents==base && b.length>=size ? b:nil;
    }
};
}

@implementation GaokunRotate {
    id<MTLDevice> _gpu;
    id<MTLComputePipelineState> _half,_bgra;
    id<MTLBuffer> _codes;
}
- (instancetype)initWithGPU:(id<MTLDevice>)gpu {
    if(!(self=[super init]) || !gpu)return nil;
    _gpu=gpu;
    id<MTLLibrary> lib=native_bridge_metal_library_with_air(gkRotateAir,sizeof(gkRotateAir));
    if(!lib)return nil;
    id<MTLFunction> a=[lib newFunctionWithName:@"gaokun_rotate_half"];
    id<MTLFunction> b=[lib newFunctionWithName:@"gaokun_rotate_bgra"];
    if(!a || !b)return nil;
    _half=[gpu newComputePipelineStateWithFunction:a error:nil];
    _bgra=[gpu newComputePipelineStateWithFunction:b error:nil];
    if(_half.maxTotalThreadsPerThreadgroup<128 || _bgra.maxTotalThreadsPerThreadgroup<128)return nil;
    _codes=[gpu newBufferWithLength:65536*sizeof(uint32_t) options:MTLResourceStorageModeShared];
    auto *lut=static_cast<uint32_t *>(_codes.contents);
    if(!lut)return nil;
    for(unsigned n=0;n<65536;++n)lut[n]=native_half::code(static_cast<uint16_t>(n),true);
    return self;
}
- (BOOL)encodeFrom:(IOSurfaceRef)source to:(IOSurfaceRef)target
          commands:(id<MTLCommandBuffer>)commands {
    if(!source || !target || !commands || commands.device!=_gpu ||
       !commands.retainedReferences || IOSurfaceGetID(source)==IOSurfaceGetID(target) ||
       IOSurfaceGetPixelFormat(target)!=bgra)return NO;
    const uint32_t fmt=IOSurfaceGetPixelFormat(source);
    if(fmt!=rgbHalf && fmt!=bgra)return NO;
    const size_t page=getpagesize();
    if(page!=16384)return NO;
    const unsigned scale=IOSurfaceGetWidth(source)==width?1u:2u;
    Surface in{},out{};
    if(!in.get(source,width*scale,height*scale,fmt==rgbHalf?8:4,page) ||
       !out.get(target,height,width,4,page))return NO;
    if(uintptr_t(in.base)<uintptr_t(out.base)+out.size &&
       uintptr_t(out.base)<uintptr_t(in.base)+in.size)return NO;
    id<MTLBuffer> read=in.map(_gpu,source),write=out.map(_gpu,target);
    if(!read || !write)return NO;
    id<MTLComputeCommandEncoder> enc=[commands computeCommandEncoder];
    if(!enc)return NO;
    // Physical 1600x2560 grid; source row pitch already steps over
    // alternate rows at 2x. Source column step is passed separately.
    const uint32_t p[4]={height,scale,uint32_t(in.pitch/4*scale),uint32_t(out.pitch/4)};
    [enc setComputePipelineState:fmt==rgbHalf?_half:_bgra];
    [enc setBuffer:read offset:0 atIndex:0];
    [enc setBuffer:write offset:0 atIndex:1];
    if(fmt==rgbHalf)[enc setBuffer:_codes offset:0 atIndex:2];
    [enc setBytes:p length:sizeof(p) atIndex:3];
    [enc dispatchThreadgroups:MTLSizeMake(height/16,width/8,1) threadsPerThreadgroup:MTLSizeMake(16,8,1)];
    [enc endEncoding];
    return YES;
}
@end
