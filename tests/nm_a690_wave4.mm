// SPDX-License-Identifier: BSD-2-Clause-Patent
// clang++ -std=c++20 -fobjc-arc -framework Foundation -framework Metal tests/nm_a690_wave4.mm -o /tmp/nmwave4
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#include <cstdio>
#include <cstdlib>
#include <cstring>

static id<MTLDevice> dev;
static id<MTLCommandQueue> queue;

static void require(bool ok, const char *what, NSError *error = nil) {
    if (ok) return;
    fprintf(stderr, "FAIL %s %s\n", what, error ? error.description.UTF8String : "");
    exit(1);
}
static void run(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    require(cb.status == MTLCommandBufferStatusCompleted && !cb.error, "command buffer", cb.error);
}
static id<MTLBuffer> buffer(NSUInteger size) {
    auto b = [dev newBufferWithLength:size options:MTLResourceStorageModeShared];
    require(b.contents != nullptr, "shared buffer");
    memset(b.contents, 0xa5, size);
    return b;
}
static id<MTLTexture> texture(bool mip, bool cpu, bool render = false) {
    auto *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm
            width:128 height:64 mipmapped:mip];
    desc.storageMode = cpu ? MTLStorageModeShared : MTLStorageModePrivate;
    desc.usage = render ? MTLTextureUsageRenderTarget : MTLTextureUsageShaderRead;
    auto t = [dev newTextureWithDescriptor:desc];
    require(t != nil, "RGBA8 texture");
    return t;
}

static void transfers() {
    constexpr NSUInteger pitch = 768, bytes = pitch * 64 + 512;
    auto in = buffer(bytes), out = buffer(bytes), mip = buffer(bytes);
    auto small = buffer(32768), patch = buffer(bytes);
    auto a = texture(true, true), b = texture(true, false), c = texture(true, true);
    for (unsigned y = 0; y < 64; ++y)
        for (unsigned x = 0; x < 128; ++x)
            ((uint32_t *)((uint8_t *)in.contents + 256 + y * pitch))[x] =
                0xff240000u | ((y / 2) << 8) | (x / 2);
    auto cb = [queue commandBuffer];
    auto blit = [cb blitCommandEncoder];
    [blit fillBuffer:small range:NSMakeRange(3, 85) value:0x15];
    [blit fillBuffer:small range:NSMakeRange(256, 256) value:0x77];
    [blit fillBuffer:small range:NSMakeRange(4096, 16384) value:0xca];
    auto zero = MTLOriginMake(0, 0, 0);
    auto full = MTLSizeMake(128, 64, 1);
    [blit copyFromBuffer:in sourceOffset:256 sourceBytesPerRow:pitch sourceBytesPerImage:pitch*64
             sourceSize:full toTexture:a destinationSlice:0 destinationLevel:0 destinationOrigin:zero];
    [blit copyFromTexture:a sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:full
                toTexture:b destinationSlice:0 destinationLevel:0 destinationOrigin:zero];
    [blit generateMipmapsForTexture:b];
    [blit copyFromTexture:b sourceSlice:0 sourceLevel:1 sourceOrigin:zero sourceSize:MTLSizeMake(64,32,1)
                toTexture:c destinationSlice:0 destinationLevel:1 destinationOrigin:zero];
    [blit copyFromTexture:c sourceSlice:0 sourceLevel:1 sourceOrigin:zero sourceSize:MTLSizeMake(64,32,1)
                 toBuffer:mip destinationOffset:256 destinationBytesPerRow:pitch destinationBytesPerImage:pitch*32];
    [blit copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:zero sourceSize:full
                 toBuffer:out destinationOffset:256 destinationBytesPerRow:pitch destinationBytesPerImage:pitch*64];
    [blit copyFromTexture:b sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(3,5,0)
               sourceSize:MTLSizeMake(45,19,1) toTexture:c destinationSlice:0 destinationLevel:0
        destinationOrigin:MTLOriginMake(7,9,0)];
    [blit copyFromTexture:c sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(7,9,0)
               sourceSize:MTLSizeMake(45,19,1) toBuffer:patch destinationOffset:256
               destinationBytesPerRow:pitch destinationBytesPerImage:pitch*19];
    [blit endEncoding];
    run(cb);
    for (unsigned i = 0; i < small.length; ++i) {
        unsigned expected = i >= 3 && i < 88 ? 0x15 : i >= 256 && i < 512 ? 0x77 :
                            i >= 4096 && i < 20480 ? 0xca : 0xa5;
        require(((uint8_t *)small.contents)[i] == expected, "fill and guards");
    }
    require(!memcmp(in.contents, out.contents, bytes), "round trip including pitch and guards");
    for (unsigned i = 0; i < bytes; ++i) {
        unsigned x = (i - 256u) % pitch, y = (i - 256u) / pitch;
        const auto *src = (uint8_t *)in.contents + 256;
        uint8_t want = x < 256 && y < 32 ? src[2*y*pitch + 8*(x/4) + x%4] : 0xa5;
        require(((uint8_t *)mip.contents)[i] == want, "mipmap and guards");
        want = x < 180 && y < 19 ? src[(y+5)*pitch + 12 + x] : 0xa5;
        require(((uint8_t *)patch.contents)[i] == want, "unaligned subregion and guards");
    }
    puts("PASS blits, mip 1, fills and padding");
}

static id<MTLCounterSampleBuffer> timestamps() {
    MTLCounterSampleBufferDescriptor *desc = [MTLCounterSampleBufferDescriptor new];
    for (id<MTLCounterSet> set in dev.counterSets)
        if ([set.name isEqualToString:MTLCommonCounterSetTimestamp]) desc.counterSet = set;
    require(desc.counterSet != nil && desc.counterSet.counters.count == 1, "timestamp set");
    require([dev supportsCounterSampling:MTLCounterSamplingPointAtDrawBoundary] &&
            [dev supportsCounterSampling:MTLCounterSamplingPointAtDispatchBoundary] &&
            [dev supportsCounterSampling:MTLCounterSamplingPointAtBlitBoundary], "sampling points");
    desc.storageMode = MTLStorageModeShared;
    desc.sampleCount = 15;
    NSError *err = nil;
    auto samples = [dev newCounterSampleBufferWithDescriptor:desc error:&err];
    require(samples != nil, "sample buffer", err);
    return samples;
}

static void pipelines() {
    NSError *err = nil;
    NSString *source = @"#include <metal_stdlib>\nusing namespace metal;\n"
        @"kernel void wave(device uint *out [[buffer(0)]], uint tid [[thread_position_in_grid]])"
         "{ out[tid] = 7u + tid * 3u; }\n"
        @"vertex float4 vs(uint i [[vertex_id]]) {"
         "return float4(i==1?3.0:-1.0, i==2?3.0:-1.0,0.0,1.0); }\n"
        @"fragment float4 fs() {return float4(1,0,0,1);}\n";
    auto lib = [dev newLibraryWithSource:source options:nil error:&err];
    require(lib != nil, "runtime MSL", err);
    auto *cd = [MTLComputePipelineDescriptor new];
    cd.computeFunction = [lib newFunctionWithName:@"wave"];
    auto *rd = [MTLRenderPipelineDescriptor new];
    rd.vertexFunction = [lib newFunctionWithName:@"vs"];
    rd.fragmentFunction = [lib newFunctionWithName:@"fs"];
    rd.colorAttachments[0].pixelFormat = MTLPixelFormatRGBA8Unorm;
    require(cd.computeFunction && rd.vertexFunction && rd.fragmentFunction, "functions");
    auto *ad = [MTLBinaryArchiveDescriptor new];
    auto archive = [dev newBinaryArchiveWithDescriptor:ad error:&err];
    require(archive != nil, "empty archive", err);
    BOOL ok = [archive addComputePipelineFunctionsWithDescriptor:cd error:&err];
    require(ok, "capture compute", err);
    ok = [archive addRenderPipelineFunctionsWithDescriptor:rd error:&err];
    require(ok, "capture render", err);
    NSURL *url = [[NSURL fileURLWithPath:NSTemporaryDirectory()]
                  URLByAppendingPathComponent:NSUUID.UUID.UUIDString];
    ok = [archive serializeToURL:url error:&err];
    require(ok, "serialize", err);
    auto empty = [dev newBinaryArchiveWithDescriptor:ad error:&err];
    require(empty != nil, "second archive", err);
    constexpr auto strict = MTLPipelineOptionFailOnBinaryArchiveMiss;
    cd.binaryArchives = @[empty];
    rd.binaryArchives = @[empty];
    err = nil;
    require(![dev newComputePipelineStateWithDescriptor:cd options:strict reflection:nullptr error:&err] &&
            err != nil, "strict compute miss despite warm shader");
    err = nil;
    require(![dev newRenderPipelineStateWithDescriptor:rd options:strict reflection:nullptr error:&err] &&
            err != nil, "strict render miss despite warm shader");
    ad.url = url;
    err = nil;
    auto loaded = [dev newBinaryArchiveWithDescriptor:ad error:&err];
    require(loaded != nil, "archive reload", err);
    cd.binaryArchives = @[empty, loaded];
    rd.binaryArchives = @[loaded];
    auto cp = [dev newComputePipelineStateWithDescriptor:cd options:strict reflection:nullptr error:&err];
    require(cp != nil, "strict compute hit", err);
    auto rp = [dev newRenderPipelineStateWithDescriptor:rd options:strict reflection:nullptr error:&err];
    require(rp != nil, "strict render hit", err);
    auto *bad = [NSMutableData dataWithContentsOfURL:url];
    require(bad.length > 48, "nonempty archive");
    ((uint8_t *)bad.mutableBytes)[bad.length-1] ^= 1;
    require([bad writeToURL:url atomically:YES], "write corrupted copy");
    err = nil;
    require(![dev newBinaryArchiveWithDescriptor:ad error:&err] && err != nil, "reject corruption");
    [[NSFileManager defaultManager] removeItemAtURL:url error:nullptr];
    puts("PASS strict render and compute archive hits, misses and corruption");

    auto sample = timestamps();
    auto data = buffer(256);
    auto tex = texture(false, false, true);
    auto pixels = buffer(512 * 64);
    auto cb = [queue commandBuffer];
    auto *compute = [MTLComputePassDescriptor computePassDescriptor];
    auto *ca = compute.sampleBufferAttachments[0];
    ca.sampleBuffer = sample;
    ca.startOfEncoderSampleIndex = 0;
    ca.endOfEncoderSampleIndex = 3;
    auto ce = [cb computeCommandEncoderWithDescriptor:compute];
    [ce sampleCountersInBuffer:sample atSampleIndex:1 withBarrier:NO];
    [ce setComputePipelineState:cp];
    [ce setBuffer:data offset:0 atIndex:0];
    [ce dispatchThreadgroups:MTLSizeMake(2,1,1) threadsPerThreadgroup:MTLSizeMake(32,1,1)];
    [ce sampleCountersInBuffer:sample atSampleIndex:2 withBarrier:YES];
    [ce endEncoding];

    auto *render = [MTLRenderPassDescriptor renderPassDescriptor];
    render.colorAttachments[0].texture = tex;
    render.colorAttachments[0].loadAction = MTLLoadActionClear;
    render.colorAttachments[0].storeAction = MTLStoreActionStore;
    auto *ra = render.sampleBufferAttachments[0];
    ra.sampleBuffer = sample;
    ra.startOfVertexSampleIndex = 4;
    ra.startOfFragmentSampleIndex = 5;
    ra.endOfVertexSampleIndex = 8;
    ra.endOfFragmentSampleIndex = 9;
    auto re = [cb renderCommandEncoderWithDescriptor:render];
    [re sampleCountersInBuffer:sample atSampleIndex:6 withBarrier:YES];
    [re setRenderPipelineState:rp];
    [re drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [re sampleCountersInBuffer:sample atSampleIndex:7 withBarrier:YES];
    [re endEncoding];

    auto *copy = [MTLBlitPassDescriptor blitPassDescriptor];
    auto *ba = copy.sampleBufferAttachments[0];
    ba.sampleBuffer = sample;
    ba.startOfEncoderSampleIndex = 10;
    ba.endOfEncoderSampleIndex = 13;
    auto be = [cb blitCommandEncoderWithDescriptor:copy];
    [be sampleCountersInBuffer:sample atSampleIndex:11 withBarrier:YES];
    [be copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
             sourceSize:MTLSizeMake(128,64,1) toBuffer:pixels destinationOffset:0
             destinationBytesPerRow:512 destinationBytesPerImage:512*64];
    [be sampleCountersInBuffer:sample atSampleIndex:12 withBarrier:NO];
    [be endEncoding];
    run(cb);
    for (unsigned i = 0; i < 64; ++i)
        require(((uint32_t *)data.contents)[i] == 7+3*i, "compute output");
    for (unsigned i = 0; i < 128*64; ++i)
        require(((uint32_t *)pixels.contents)[i] == 0xff0000ffu, "render output");
    NSData *ns = [sample resolveCounterRange:NSMakeRange(0,14)];
    require(ns.length == sizeof(MTLCounterResultTimestamp) * 14, "resolve length");
    const auto *results = (const MTLCounterResultTimestamp *)ns.bytes;
    for (unsigned i = 0; i < 14; ++i) {
        auto t = results[i].timestamp;
        require(t != 0 && t != MTLCounterErrorValue, "timestamp validity");
        if (i) require(t >= results[i-1].timestamp, "timestamp order");
    }
    require(results[13].timestamp > results[0].timestamp, "elapsed time");
    NSData *part = [sample resolveCounterRange:NSMakeRange(8,2)];
    require(part.length == 2 * sizeof(*results) &&
            !memcmp(part.bytes, results+8, part.length), "timestamp subrange");
    require(![sample resolveCounterRange:NSMakeRange(14,2)], "range overflow");
    printf("PASS compute, triangle, explicit and pass timestamps (%llu ns)\n",
           (unsigned long long)(results[13].timestamp-results[0].timestamp));
}

static void workload(bool reset) {
    auto b = buffer(8u << 20);
    for (unsigned i = 0; i < (reset ? 1u : 512u); ++i) @autoreleasepool {
        auto cb = [queue commandBuffer];
        auto be = [cb blitCommandEncoder];
        for (unsigned j = 0; j < 8; ++j)
            [be fillBuffer:b range:NSMakeRange(0,b.length) value:(uint8_t)(i+j)];
        [be endEncoding];
        if (reset) {
            [cb commit];
            [cb waitUntilCompleted];
            require(cb.status == MTLCommandBufferStatusError && cb.error, "reset client error");
            puts("PASS reset client received error");
            return;
        }
        run(cb);
        require(((uint8_t *)b.contents)[b.length-1] == (uint8_t)(i+7), "stress fill");
    }
    puts("PASS normal queue stress");
}

int main(int argc, const char **argv) {
    @autoreleasepool {
        dev = MTLCreateSystemDefaultDevice();
        queue = [dev newCommandQueue];
        require(queue != nil, "device and queue");
        printf("Device %s\n", dev.name.UTF8String);
        const char *arg = argc == 2 ? argv[1] : "";
        if (!strcmp(arg, "--reset")) workload(true);
        else if (!strcmp(arg, "--stress")) workload(false);
        else if (!strcmp(arg, "--blit")) transfers();
        else if (!strcmp(arg, "--pipeline")) pipelines();
        else {
            require(argc == 1, "expected --blit, --pipeline, --reset, --stress or no arguments");
            transfers();
            pipelines();
        }
    }
    return 0;
}
