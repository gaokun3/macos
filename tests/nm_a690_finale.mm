// SPDX-License-Identifier: BSD-2-Clause-Patent
// Tablet test. Build nm_a690_color.metal as nm_a690_color.metallib first.
#import <Metal/Metal.h>
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

static void check(bool ok, NSString *what, NSError *error = nil) {
    if (ok) return;
    NSLog(@"FAIL %@ %@", what, error);
    std::exit(1);
}

static void finish(id<MTLCommandBuffer> cb) {
    [cb commit];
    [cb waitUntilCompleted];
    check(cb.status == MTLCommandBufferStatusCompleted, @"command buffer", cb.error);
}

static void checkCopies(id<MTLDevice> dev, id<MTLCommandQueue> queue) {
    constexpr NSUInteger capacity = (8u << 20) + 256;
    auto src = [dev newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    auto dst = [dev newBufferWithLength:capacity options:MTLResourceStorageModeShared];
    check(src && dst, @"copy buffers");
    auto *s = static_cast<uint8_t *>(src.contents);
    auto *d = static_cast<uint8_t *>(dst.contents);
    check(s && d, @"copy mappings");
    for (NSUInteger i = 0; i < capacity; ++i) s[i] = uint8_t((i * 17) ^ (i >> 9) ^ (i >> 16));
    for (NSUInteger bytes : {65532u, 65536u, 65548u, 81924u, 8u << 20}) {
        for (NSUInteger offset : {4u, 60u}) {
            const NSUInteger start = 64 - offset;
            std::memset(d, 0xa5, capacity);
            auto cb = [queue commandBuffer];
            auto enc = [cb blitCommandEncoder];
            check(enc != nil, @"blit");
            [enc copyFromBuffer:src sourceOffset:offset toBuffer:dst destinationOffset:start size:bytes];
            [enc endEncoding];
            finish(cb);
            check(!std::memcmp(d + start, s + offset, bytes), @"copy contents");
            auto untouched = [](uint8_t x) { return x == 0xa5; };
            check(std::all_of(d, d + start, untouched) &&
                  std::all_of(d + start + bytes, d + capacity, untouched), @"copy guards");
        }
    }
    std::puts("PASS copy contents and guards");
    constexpr NSUInteger bytes = 8u << 20;
    auto transfer = [&] {
        auto cb = [queue commandBuffer];
        auto enc = [cb blitCommandEncoder];
        check(enc != nil, @"timed blit");
        [enc copyFromBuffer:src sourceOffset:4 toBuffer:dst destinationOffset:60 size:bytes];
        [enc endEncoding];
        finish(cb);
    };
    for (int i = 0; i < 10; ++i) @autoreleasepool { transfer(); }
    std::memset(d, 0xa5, capacity);
    auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 100; ++i) @autoreleasepool { transfer(); }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    check(!std::memcmp(d + 60, s + 4, bytes) && d[59] == 0xa5 && d[60 + bytes] == 0xa5,
          @"timed blit contents");
    std::printf("8 MiB copy with submission and wait, %.3f GB/s\n", 100.0 * bytes / seconds / 1e9);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        auto dev = MTLCreateSystemDefaultDevice();
        auto queue = [dev newCommandQueue];
        check(queue != nil, @"queue");
        NSLog(@"Testing %@", dev.name);
        checkCopies(dev, queue);
        const bool memoryless = argc > 1 && !std::strcmp(argv[1], "--memoryless");
        constexpr NSUInteger w = 1536, h = 1024, row = w * 4;
        constexpr auto fmt = MTLPixelFormatRGBA8Unorm;
        NSError *err = nil;
        auto lib = [dev newLibraryWithURL:[NSURL fileURLWithPath:@"nm_a690_color.metallib"] error:&err];
        check(lib != nil, @"library", err);
        auto *p = [MTLRenderPipelineDescriptor new];
        p.vertexFunction = [lib newFunctionWithName:@"fullscreen"];
        p.fragmentFunction = [lib newFunctionWithName:@"face"];
        p.colorAttachments[0].pixelFormat = fmt;
        p.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
        auto pipe = [dev newRenderPipelineStateWithDescriptor:p error:&err];
        check(pipe != nil, @"pipeline", err);
        auto *dd = [MTLDepthStencilDescriptor new];
        dd.depthCompareFunction = MTLCompareFunctionLess;
        dd.depthWriteEnabled = YES;
        auto ds = [dev newDepthStencilStateWithDescriptor:dd];
        auto *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:fmt width:w height:h mipmapped:NO];
        td.storageMode = MTLStorageModePrivate;
        td.usage = MTLTextureUsageRenderTarget;
        auto color = [dev newTextureWithDescriptor:td];
        td.pixelFormat = MTLPixelFormatDepth32Float;
        if (memoryless) td.storageMode = MTLStorageModeMemoryless;
        auto depth = [dev newTextureWithDescriptor:td];
        auto readback = [dev newBufferWithLength:h * row options:MTLResourceStorageModeShared];
        auto results = [dev newBufferWithLength:32 options:MTLResourceStorageModeShared];
        check(ds && color && depth && readback && results, @"attachments and readback");
        check(!memoryless || depth.storageMode == MTLStorageModeMemoryless, @"memoryless depth");

        // Keep the plain workload query-free so VSC can qualify. Verify both
        // paths with the same pixel oracle. Timings include submission and wait.
        auto run = [&](bool query, bool read) {
            auto cb = [queue commandBuffer];
            auto *pass = [MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture = color;
            pass.colorAttachments[0].loadAction = MTLLoadActionClear;
            pass.colorAttachments[0].storeAction = MTLStoreActionStore;
            pass.depthAttachment.texture = depth;
            pass.depthAttachment.loadAction = MTLLoadActionClear;
            pass.depthAttachment.clearDepth = 1;
            pass.depthAttachment.storeAction = memoryless ? MTLStoreActionDontCare : MTLStoreActionStore;
            if (query) {
                std::memset(results.contents, 0, 32);
                pass.visibilityResultBuffer = results;
            }
            auto enc = [cb renderCommandEncoderWithDescriptor:pass];
            check(enc != nil, @"render pass");
            [enc setRenderPipelineState:pipe];
            [enc setDepthStencilState:ds];
            if (query) [enc setVisibilityResultMode:MTLVisibilityResultModeCounting offset:0];
            for (NSUInteger i = 0; i < 8; ++i) {
                if (query && i == 4) [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:8];
                [enc setFrontFacingWinding:(i & 1) ? MTLWindingClockwise : MTLWindingCounterClockwise];
                [enc setScissorRect:MTLScissorRect{i * w / 8, 0, w / 8, h}];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            }
            if (query) {
                // Every sample already holds 0.5. Equal depth fails LESS.
                [enc setVisibilityResultMode:MTLVisibilityResultModeBoolean offset:16];
                [enc setScissorRect:MTLScissorRect{0, 0, w, h}];
                [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                [enc setVisibilityResultMode:MTLVisibilityResultModeDisabled offset:0];
            }
            [enc endEncoding];
            if (read) {
                auto b = [cb blitCommandEncoder];
                check(b != nil, @"readback");
                [b copyFromTexture:color sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0)
                       sourceSize:MTLSizeMake(w,h,1) toBuffer:readback destinationOffset:0
              destinationBytesPerRow:row destinationBytesPerImage:row*h];
                [b endEncoding];
            }
            finish(cb);
            if (query) {
                const auto *v = static_cast<const uint64_t *>(results.contents);
                check(v[0] == w*h/2 && v[1] == 1 && v[2] == 0 && v[3] == 0, @"visibility slots");
            }
            if (!read) return;
            const auto *rgba = static_cast<const uint8_t *>(readback.contents);
            for (NSUInteger i = 0; i < w*h; ++i) {
                const bool red = !(((i % w) / (w / 8)) & 1);
                const auto *c = rgba + 4*i;
                check(c[0] == (red ? 255 : 0) && !c[1] && c[2] == (red ? 0 : 255) && c[3] == 255,
                      @"stripe color");
            }
        };
        run(false, true);
        run(true, true);
        using Clock = std::chrono::steady_clock;
        std::vector<double> ms;
        for (int i = -10; i < 100; ++i) @autoreleasepool {
            auto start = Clock::now();
            run(false, false);
            if (i >= 0) ms.push_back(std::chrono::duration<double, std::milli>(Clock::now() - start).count());
        }
        run(false, true);
        std::sort(ms.begin(), ms.end());
        std::printf("PASS RGBA and visibility, depth=%s, CPU wall ms median=%.3f p95=%.3f\n",
                    memoryless ? "memoryless" : "private", (ms[49]+ms[50])/2, ms[94]);
    }
}
