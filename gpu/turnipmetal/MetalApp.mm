// SPDX-License-Identifier: BSD-2-Clause-Patent
// Load the test bundle into this process only. Never fall back to MTLCreateSystemDefaultDevice.
#import <Foundation/Foundation.h>
#import <objc/runtime.h>
#import <Metal/Metal.h>
#import <IOKit/IOKitLib.h>
#import <IOSurface/IOSurface.h>
#include <algorithm>
#include <iterator>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <mach/mach.h>
#include <spawn.h>
#include <sys/wait.h>
#include <sys/mman.h>
#include <crt_externs.h>
@protocol SharedPort
- (mach_port_t)eventPort;
@end
@protocol ShellInit
- (id)initWithAcceleratorPort:(io_service_t)service;
@end
@protocol CapabilityProbe <MTLDevice>
- (BOOL)supportsMTL4PlacementSparse;
- (BOOL)supportsPlacementSparse;
- (BOOL)supportsSparseHeaps;
- (BOOL)supportsSparseTextures;
- (BOOL)supportsSparseDepthAttachments;
- (BOOL)supportsTensors;
- (BOOL)supportsMeshShaders;
@end
@protocol TestInitializer <MTLDevice>
- (void)initLimits;
- (id<MTLSharedEvent>)newSharedEventWithMachPort:(mach_port_t)port;
- (id)initWithAccelerator:(io_service_t)port;
@end
static bool finished(id<MTLCommandBuffer> cb) {
    [cb commit];[cb waitUntilCompleted];
    if (cb.status==MTLCommandBufferStatusCompleted && !cb.error)return true;
    NSLog(@"completion failed %@",cb.error);
    return false;
}
// Compare equal pixel coverage with different draw counts. Two half-opaque
// layers produce exactly representable binary16 results. Swapping the order
// every frame detects stale colors, reordering and missing tiles.
static int layers(id<MTLDevice> dev,id<MTLCommandQueue> queue) {
    constexpr unsigned w=1280,h=800,frames=24;
    NSString *src=@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 full(uint i [[vertex_id]]){"
        "float2 p=float2(float((i<<1)&2),float(i&2));return float4(p*2.0-1.0,0,1);}\n"
        "fragment float4 red(){return float4(0.5,0,0,0.5);}\n"
        "fragment float4 green(){return float4(0,0.5,0,0.5);}";
    NSError *error=nil;
    auto lib=[dev newLibraryWithSource:src options:nil error:&error];
    if(!lib){NSLog(@"layers library %@",error);return 101;}
    auto desc=[MTLRenderPipelineDescriptor new];
    desc.vertexFunction=[lib newFunctionWithName:@"full"];
    auto color=desc.colorAttachments[0];
    color.pixelFormat=MTLPixelFormatRGBA16Float;
    color.blendingEnabled=YES;
    color.sourceRGBBlendFactor=color.sourceAlphaBlendFactor=MTLBlendFactorOne;
    color.destinationRGBBlendFactor=color.destinationAlphaBlendFactor=MTLBlendFactorOneMinusSourceAlpha;
    id<MTLRenderPipelineState> pipes[2]={};
    for(unsigned i=0;i<2;i++){
        desc.fragmentFunction=[lib newFunctionWithName:i?@"green":@"red"];
        pipes[i]=[dev newRenderPipelineStateWithDescriptor:desc error:&error];
        if(!pipes[i]){NSLog(@"layers pipeline %@",error);return 102;}
    }
    NSDictionary *attrs=@{(id)kIOSurfaceWidth:@(w),(id)kIOSurfaceHeight:@(h),
        (id)kIOSurfaceBytesPerElement:@8,(id)kIOSurfaceBytesPerRow:@(w*8),
        (id)kIOSurfacePixelFormat:@(0x52476841u),(id)kIOSurfaceAllocSize:@(w*h*8)};
    auto td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:color.pixelFormat width:w height:h mipmapped:NO];
    td.storageMode=MTLStorageModeShared;
    td.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;
    IOSurfaceRef surface=IOSurfaceCreate((__bridge CFDictionaryRef)attrs);
    if(!surface)return 103;
    auto tex=[dev newTextureWithDescriptor:td iosurface:surface plane:0];
    CFRelease(surface);
    if(!tex || !tex.iosurface)return 104;
    auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture=tex;
    pass.colorAttachments[0].loadAction=MTLLoadActionClear;
    pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    pass.colorAttachments[0].clearColor=MTLClearColorMake(0,0,0,0);
    for(unsigned side:{1u,4u,8u}) {
        uint64_t elapsed[frames]={},encode[frames]={};
        for(unsigned n=0;n<frames+4;n++)@autoreleasepool {
            auto t=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            auto cb=[queue commandBuffer];
            auto enc=[cb renderCommandEncoderWithDescriptor:pass];
            if(!enc)return 105;
            for(unsigned layer=0;layer<2;layer++) {
                [enc setRenderPipelineState:pipes[(n+layer)%2]];
                for(unsigned i=0;i<side*side;i++) {
                    const unsigned x=i%side,y=i/side;
                    [enc setScissorRect:MTLScissorRect{x*(w/side),y*(h/side),w/side,h/side}];
                    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                }
            }
            [enc endEncoding];
            auto ready=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if(!finished(cb))return 106;
            auto end=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if(n>=4){elapsed[n-4]=end-t;encode[n-4]=ready-t;}
            if(n==0 || n==1 || n>=frames+2) {
                auto s=tex.iosurface;
                if(IOSurfaceLock(s,kIOSurfaceLockReadOnly,nullptr))return 107;
                auto *pixels=static_cast<const uint64_t *>(IOSurfaceGetBaseAddress(s));
                uint64_t expect=(n&1)?0x3a00000034003800ull:0x3a00000038003400ull;
                unsigned bad=0;
                for(unsigned i=0;i<w*h;i++)bad+=pixels[i]!=expect;
                auto first=pixels[0];
                IOSurfaceUnlock(s,kIOSurfaceLockReadOnly,nullptr);
                if(bad){printf("layers n=%u bad=%u first=%llx expected=%llx\n",n,bad,first,expect);return 108;}
            }
        }
        std::sort(elapsed,elapsed+frames);
        std::sort(encode,encode+frames);
        printf("layers draws=%u frames=%u medianUs=%llu p90Us=%llu encodeUs=%llu checked=%u\n",
               2*side*side,frames,(elapsed[11]+elapsed[12])/2000,elapsed[21]/1000,
               (encode[11]+encode[12])/2000,4*w*h);
    }
    puts("PASS ordered alpha, 12288000 pixels");
    return 0;
}
static int capabilities(id<CapabilityProbe> dev) {
    bool sparse=[dev supportsMTL4PlacementSparse] || [dev supportsPlacementSparse] ||
        [dev supportsSparseHeaps] || [dev supportsSparseTextures] ||
        [dev supportsSparseDepthAttachments];
    printf("sparse=%d ray=%d mesh=%d tensors=%d\n",int(sparse),int(dev.supportsRaytracing),
           int([dev supportsMeshShaders]),int([dev supportsTensors]));
    if(sparse || dev.supportsRaytracing)return 111;
    puts("PASS sparse features and hardware ray tracing not advertised");
    if(![dev newMTL4CommandQueue] || ![dev newCommandAllocator])return 112;
    puts("PASS Metal 4 queue and allocator creation");
    NSError *error=nil;
    auto desc=[MTLTensorDescriptor new];
    NSInteger dims[]={8,4},stride[]={1,8},zero[]={0,0};
    auto origin=[[MTLTensorExtents alloc] initWithRank:2 values:zero];
    auto layout=[[MTLTensorExtents alloc] initWithRank:2 values:stride];
    desc.dimensions=[[MTLTensorExtents alloc] initWithRank:2 values:dims];
    desc.dataType=MTLTensorDataTypeFloat32;
    desc.storageMode=MTLStorageModeShared;
    auto tensor=[dev newTensorWithDescriptor:desc error:&error];
    if(!tensor){NSLog(@"new tensor %@",error);return 113;}
    float a[32],b[32]={};
    for(unsigned i=0;i<32;i++)a[i]=float(i)*0.25f-2.0f;
    [tensor replaceSliceOrigin:origin sliceDimensions:desc.dimensions withBytes:a strides:layout];
    [tensor getBytes:b strides:layout fromSliceOrigin:origin sliceDimensions:desc.dimensions];
    if(std::memcmp(a,b,sizeof a))return 114;
    puts("PASS 8x4 float tensor CPU round trip");return 0;
}
// A chain of render encoders, or the same number of draws reading their
// own attachment. Keep every value binary16-exact. Change the seed on
// every submission to catch stale data even when the two targets alternate.
static int passes(id<MTLDevice> dev,id<MTLCommandQueue> queue,const char *mode) {
    const bool feedback=!strcmp(mode,"feedback"),reload=!strcmp(mode,"reload");
    constexpr unsigned w=512,h=320,frames=20;
    NSString *src=@"#include <metal_stdlib>\nusing namespace metal;\n"
        "vertex float4 full(uint i [[vertex_id]]){"
        "float2 p=float2(float((i<<1)&2),float(i&2));return float4(p*2.0-1.0,0,1);}\n"
        "fragment float4 seed(float4 p [[position]],constant uint &n [[buffer(0)]]){"
        "return float4(float(uint(p.x)&15)/32,float(uint(p.y)&7)/16,float(n)/32,1);}\n"
        "fragment float4 sample_previous(float4 p [[position]],texture2d<float,access::read> t [[texture(0)]]){"
        "return t.read(uint2(p.xy))+float4(1.0/64,0,0,0);}\n"
        "fragment float4 add_red(){return float4(1.0/64,0,0,0);}"
        "fragment float4 read_current(float4 c [[color(0)]]){return c+float4(1.0/64,0,0,0);}";
    NSError *err=nil;
    auto lib=[dev newLibraryWithSource:src options:nil error:&err];
    if(!lib){NSLog(@"passes library %@",err);return 120;}
    auto desc=[MTLRenderPipelineDescriptor new];
    desc.vertexFunction=[lib newFunctionWithName:@"full"];
    desc.colorAttachments[0].pixelFormat=MTLPixelFormatRGBA16Float;
    id<MTLRenderPipelineState> pipes[2]={};
    for(unsigned k=0;k<2;k++){
        NSString *fragment=feedback?@"read_current":(reload?@"add_red":@"sample_previous");
        desc.fragmentFunction=[lib newFunctionWithName:k?fragment:@"seed"];
        if(k && reload){
            auto blend=desc.colorAttachments[0];
            blend.blendingEnabled=YES;
            blend.sourceRGBBlendFactor=blend.sourceAlphaBlendFactor=MTLBlendFactorOne;
            blend.destinationRGBBlendFactor=blend.destinationAlphaBlendFactor=MTLBlendFactorOne;
        }
        pipes[k]=[dev newRenderPipelineStateWithDescriptor:desc error:&err];
        if(!pipes[k]){NSLog(@"passes pipeline %@",err);return 121;}
    }
    auto td=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float width:w height:h mipmapped:NO];
    td.storageMode=MTLStorageModePrivate;
    td.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;
    id<MTLTexture> tex[2]={[dev newTextureWithDescriptor:td],[dev newTextureWithDescriptor:td]};
    auto output=[dev newBufferWithLength:w*h*8 options:MTLResourceStorageModeShared];
    if(!tex[0] || !tex[1] || !output)return 122;
    auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
    auto color=pass.colorAttachments[0];
    color.storeAction=MTLStoreActionStore;
    for(unsigned steps:{1u,8u,23u}) {
        uint64_t elapsed[frames]={},encoded[frames]={};
        for(unsigned n=0;n<frames+4;n++)@autoreleasepool {
            auto start=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            auto cb=[queue commandBuffer];
            id<MTLRenderCommandEncoder> draw=nil;
            for(unsigned k=0;k<=steps;k++){
                if(!feedback || !k){
                    color.texture=tex[reload?0:(k&1)];
                    color.loadAction=(reload && k)?MTLLoadActionLoad:MTLLoadActionDontCare;
                    draw=[cb renderCommandEncoderWithDescriptor:pass];
                    if(!draw)return 123;
                }
                [draw setRenderPipelineState:pipes[k!=0]];
                if(!k)[draw setFragmentBytes:&n length:sizeof(n) atIndex:0];
                else if(!feedback && !reload)[draw setFragmentTexture:tex[(k-1)&1] atIndex:0];
                [draw drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
                if(!feedback || k==steps)[draw endEncoding];
            }
            auto ready=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if(!finished(cb))return 124;
            auto end=clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
            if(n>=4){elapsed[n-4]=end-start;encoded[n-4]=ready-start;}
            auto check=[queue commandBuffer];
            auto b=[check blitCommandEncoder];
            [b copyFromTexture:tex[(feedback || reload)?0:(steps&1)] sourceSlice:0 sourceLevel:0
                 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(w,h,1)
                 toBuffer:output destinationOffset:0 destinationBytesPerRow:w*8 destinationBytesPerImage:w*h*8];
            [b endEncoding];
            if(!finished(check))return 125;
            auto *v=static_cast<const __fp16*>(output.contents);
            for(unsigned y=0;y<h;y++)for(unsigned x=0;x<w;x++,v+=4){
                if(v[0]!=float(2*(x&15)+steps)/64 || v[1]!=float(y&7)/16 || v[2]!=float(n)/32 || v[3]!=1) {
                    printf("bad steps=%u frame=%u xy=%u/%u values=%g,%g,%g,%g\n",steps,n,x,y,
                        double(v[0]),double(v[1]),double(v[2]),double(v[3]));return 126;
                }
            }
        }
        std::sort(elapsed,elapsed+frames);
        std::sort(encoded,encoded+frames);
        printf("%s steps=%u medianUs=%llu p90Us=%llu encodeUs=%llu checked=%u\n",
            mode,steps,(elapsed[9]+elapsed[10])/2000,elapsed[17]/1000,
            (encoded[9]+encoded[10])/2000,w*h*(frames+4));
    }
    puts("PASS 11796480 pixels");return 0;
}

// Cross the old metadata split and the native Flex access limit in one
// command buffer. Every no-copy input contributes distinct bytes.
static int wideImports(id<MTLDevice> dev,id<MTLCommandQueue> queue) {
    constexpr size_t length=16384, stride=256;
    for(unsigned count:{127u,128u,160u,161u,240u})@autoreleasepool {
        auto output=[dev newBufferWithLength:stride*count options:MTLResourceStorageModeShared];
        if(!output || !output.contents)return 130;
        std::memset(output.contents,0,stride*count);
        NSMutableArray<id<MTLBuffer>> *inputs=[NSMutableArray arrayWithCapacity:count];
        for(unsigned i=0;i<count;i++) {
            void *ptr=mmap(nullptr,length,PROT_READ|PROT_WRITE,MAP_ANON|MAP_PRIVATE,-1,0);
            if(ptr==MAP_FAILED)return 131;
            std::memset(ptr,int(i+1),stride);
            auto input=[dev newBufferWithBytesNoCopy:ptr length:length options:MTLResourceStorageModeShared
                                    deallocator:^(void *p,NSUInteger n){munmap(p,n);}];
            if(!input || input.contents!=ptr)return 132;
            [inputs addObject:input];
        }
        auto cb=[queue commandBuffer];
        auto copy=[cb blitCommandEncoder];
        for(unsigned i=0;i<count;i++)
            [copy copyFromBuffer:inputs[i] sourceOffset:0 toBuffer:output destinationOffset:i*stride size:stride];
        [copy endEncoding];
        if(!finished(cb)){printf("rejected imports=%u\n",count);return 133;}
        auto *p=static_cast<const uint8_t*>(output.contents);
        for(unsigned j=0;j<stride*count;j++)if(p[j]!=j/stride+1)return 134;
        printf("PASS imports=%u bytes=%zu\n",count,count*stride);
    }
    return 0;
}

// Enqueue in order, commit back to front. Releasing the first slot lets
// Metal send the accumulated primaries to the queue together.
static int queued(id<MTLDevice> dev,unsigned count) {
    auto queue=[dev newCommandQueueWithMaxCommandBufferCount:count+2];
    auto output=[dev newBufferWithLength:(count+1)*256 options:MTLResourceStorageModeShared];
    if(!queue || !output || !output.contents)return 136;
    std::memset(output.contents,0,(count+1)*256);
    auto buffers=[NSMutableArray<id<MTLCommandBuffer>> arrayWithCapacity:count];
    auto event=[dev newSharedEvent];
    if(!event)return 137;
    event.signaledValue=1;
    for(unsigned i=0;i<count;i++){
        auto cb=[queue commandBuffer];
        if(!cb)return 138;
        if(!i)[cb encodeWaitForEvent:event value:1];
        auto blit=[cb blitCommandEncoder];
        const uint8_t value=uint8_t(1+i%251);
        [blit fillBuffer:output range:NSMakeRange(256*i,256) value:value];
        [blit fillBuffer:output range:NSMakeRange(256*count,256) value:value];
        [blit endEncoding];
        if(i+1==count)[cb encodeSignalEvent:event value:2];
        [cb enqueue];
        [buffers addObject:cb];
    }
    for(unsigned i=count;i>0;i--)[buffers[i-1] commit];
    for(id<MTLCommandBuffer> cb in buffers){
        [cb waitUntilCompleted];
        if(cb.error || cb.status!=MTLCommandBufferStatusCompleted){
            NSLog(@"batch count %u refused %@",count,cb.error);return 139;
        }
    }
    if(event.signaledValue!=2)return 140;
    auto *data=static_cast<const uint8_t*>(output.contents);
    for(unsigned i=0;i<(count+1)*256;i++){
        unsigned k=std::min(i/256,count-1);
        if(data[i]!=1+k%251){printf("wrong byte %u count=%u value=%u\n",i,count,data[i]);return 141;}
    }
    printf("PASS queued=%u checked=%u event=2\n",count,(count+1)*256);
    return 0;
}

static int evaluate(id<MTLDevice> dev, const char *test) {
    id<MTLCommandQueue> q=[dev newCommandQueue];
    if (!q)return 5;
    if(!strcmp(test,"queue-burst")) {
        for(unsigned n:{33u,128u,129u,272u}) @autoreleasepool {
            if(int rc=queued(dev,n))return rc;
        }
        return 0;
    }
    if(!strcmp(test,"wide"))return wideImports(dev,q);
    if(!strcmp(test,"passes") || !strcmp(test,"feedback") || !strcmp(test,"reload"))
        return passes(dev,q,test);
    if(!strcmp(test,"caps"))return capabilities((id<CapabilityProbe>)dev);
    if(!strcmp(test,"layers"))return layers(dev,q);
    constexpr unsigned count=4096;
    auto data=[dev newBufferWithLength:count*4 options:MTLResourceStorageModeShared];
    if(!data || !data.contents)return 6;
    auto *bytes=static_cast<uint32_t*>(data.contents);
    for(unsigned i=0;i<count;i++)bytes[i]=i*17u+31u;
    if(!strcmp(test,"ipc") || !strcmp(test,"ipc-child")){
        // Pass a send right only to another copy of this private test.
        // Neither task publishes a service or looks up another process.
        const bool child=!strcmp(test,"ipc-child");
        mach_port_array_t registered=nullptr;
        mach_msg_type_number_t n=0;
        if(mach_ports_lookup(mach_task_self(),&registered,&n) || !n)return 85;
        id<MTLSharedEvent> ev=nil;
        pid_t pid=0;
        if(child) {
            mach_port_t port=registered[n-1];
            if(!MACH_PORT_VALID(port))return 86;
            ev=[(id<TestInitializer>)dev newSharedEventWithMachPort:port];
        } else {
            if(registered[n-1]!=MACH_PORT_NULL)return 87;
            ev=[dev newSharedEvent];
            mach_port_t port=[(id<SharedPort>)ev eventPort];
            if(!MACH_PORT_VALID(port))return 88;
            registered[n-1]=port;
            if(mach_ports_register(mach_task_self(),registered,n))return 89;
            char name[]="./metal-app",arg[]="ipc-child";
            char *args[]={name,arg,nullptr};
            int rc=posix_spawn(&pid,name,nullptr,nullptr,args,*_NSGetEnviron());
            registered[n-1]=MACH_PORT_NULL;
            if(mach_ports_register(mach_task_self(),registered,n) || rc)return 90;
        }
        if(!ev)return 91;
        if(!child && ![ev waitUntilSignaledValue:1 timeoutMS:6000])return 92;
        auto cb=[q commandBuffer];
        if(child)[cb encodeWaitForEvent:ev value:2];
        auto fill=[cb blitCommandEncoder];
        [fill fillBuffer:data range:NSMakeRange(0,count*4) value:0x5f];
        [fill endEncoding];
        [cb encodeSignalEvent:ev value:child?3:2];
        [cb commit];
        if(child)ev.signaledValue=1;
        [cb waitUntilCompleted];
        if(cb.status!=MTLCommandBufferStatusCompleted || cb.error)return 93;
        for(unsigned i=0;i<count;i++)if(bytes[i]!=0x5f5f5f5fu)return 94;
        if(!child){
            int status=0;
            if(waitpid(pid,&status,0)!=pid || !WIFEXITED(status) || WEXITSTATUS(status) || ev.signaledValue!=3)return 95;
            puts("PASS two processes, event 1 -> parent GPU 2 -> child GPU 3");
        }
        return 0;
    }
    if(!strcmp(test,"pipeline")) {
        // Delay an earlier queue on an event that does not yet have a producer.
        id<MTLCommandQueue> producer=[dev newCommandQueue];
        id<MTLSharedEvent> gate=[dev newSharedEvent];
        auto alias=[dev newSharedEventWithHandle:[gate newSharedEventHandle]];
        auto sink=[dev newBufferWithLength:count*4 options:MTLResourceStorageModeShared];
        if(!producer || !gate || !alias || !sink)return 70;
        auto read=[q commandBuffer];
        [read encodeWaitForEvent:alias value:7];
        auto copy=[read blitCommandEncoder];
        [copy copyFromBuffer:data sourceOffset:0 toBuffer:sink destinationOffset:0 size:count*4];
        [copy endEncoding];
        [read commit];
        if(read.status==MTLCommandBufferStatusCompleted || read.error || gate.signaledValue)return 71;
        auto write=[producer commandBuffer];
        auto fill=[write blitCommandEncoder];
        [fill fillBuffer:data range:NSMakeRange(0,count*4) value:0x46];
        [fill endEncoding];
        [write encodeSignalEvent:gate value:7];
        if(!finished(write))return 72;
        [read waitUntilCompleted];
        if(read.error || read.status!=MTLCommandBufferStatusCompleted || gate.signaledValue!=7)return 73;
        for(unsigned i=0;i<count;i++)if(static_cast<uint32_t*>(sink.contents)[i]!=0x46464646u)return 74;
        puts("PASS future shared event and two queues, 4096 words");
        // Distinct buffers. Keep 8 commits outstanding at a time
        // and require correct bytes after releasing the caller's references.
        constexpr unsigned batch=8, rounds=32;
        for(unsigned r=0;r<rounds;r++)@autoreleasepool {
            id<MTLCommandBuffer> cmds[batch]={};
            id<MTLBuffer> results[batch]={};
            for(unsigned j=0;j<batch;j++){
                auto b=[dev newBufferWithLength:count*4 options:MTLResourceStorageModeShared];
                auto dest=[dev newBufferWithLength:count*4 options:MTLResourceStorageModeShared];
                if(!b || !dest)return 75;
                cmds[j]=[q commandBuffer];
                auto enc=[cmds[j] blitCommandEncoder];
                [enc fillBuffer:b range:NSMakeRange(0,count*4) value:(r*batch+j)];
                [enc copyFromBuffer:b sourceOffset:0 toBuffer:dest destinationOffset:0 size:count*4];
                [enc endEncoding];
                results[j]=dest;
                [cmds[j] commit];
            }
            for(unsigned j=0;j<batch;j++){
                [cmds[j] waitUntilCompleted];
                if(cmds[j].status!=MTLCommandBufferStatusCompleted || cmds[j].error)return 76;
                auto *words=static_cast<const uint32_t*>(results[j].contents);
                for(unsigned k=0;k<count;k++)if(words[k]!=(r*batch+j)*0x01010101u)return 77;
            }
        }
        puts("PASS 256 ordered blits, 1048576 words");
        return 0;
    }
    if(!strcmp(test,"pages")) {
        void *pages=nullptr;
        if(posix_memalign(&pages,16384,16384))return 80;
        memset(pages,0x84,16384);
        auto raw=[dev newBufferWithBytesNoCopy:pages length:16384 options:MTLResourceStorageModeShared
                                  deallocator:^(void *p,NSUInteger){free(p);}];
        if(!raw)return 81;
        auto cb=[q commandBuffer];
        auto enc=[cb blitCommandEncoder];
        [enc copyFromBuffer:raw sourceOffset:0 toBuffer:data destinationOffset:0 size:16384];
        [enc fillBuffer:raw range:NSMakeRange(64,16256) value:0x37];
        [enc endEncoding];
        if(!finished(cb))return 82;
        auto *mapped=static_cast<const uint32_t*>(raw.contents);
        for(unsigned i=0;i<count;i++)
            if(bytes[i]!=0x84848484u || mapped[i]!=(i<16||i>=count-16?0x84848484u:0x37373737u))return 83;
        puts("PASS no-copy pages, read/write and guards");return 0;
    }
    if(!strcmp(test,"events")) {
        id<MTLSharedEvent> event=[dev newSharedEvent];
        if(!event)return 51;
        id<MTLSharedEvent> second=[dev newSharedEventWithHandle:[event newSharedEventHandle]];
        if(!second)return 52;
        [event setSignaledValue:2];
        auto cb=[q commandBuffer];
        [cb encodeWaitForEvent:second value:2];
        auto b=[cb blitCommandEncoder];
        [b fillBuffer:data range:NSMakeRange(0,count*4) value:0x27];
        [b endEncoding];
        [cb encodeSignalEvent:second value:3];
        if(!finished(cb))return 53;
        if(![event waitUntilSignaledValue:3 timeoutMS:500] || event.signaledValue!=3)return 54;
        for(unsigned i=0;i<count;i++)if(bytes[i]!=0x27272727u)return 55;
        puts("PASS shared event handle wait -> GPU write -> signal");return 0;
    }
    const bool readOnly=!strcmp(test,"readonly");
    if(readOnly || !strcmp(test,"surface")) {
        NSDictionary *properties=@{(id)kIOSurfaceWidth:@64,(id)kIOSurfaceHeight:@64,
            (id)kIOSurfaceBytesPerElement:@4,(id)kIOSurfaceBytesPerRow:@256,
            (id)kIOSurfacePixelFormat:@(0x42475241u),(id)kIOSurfaceAllocSize:@16384};
        IOSurfaceRef surface=IOSurfaceCreate((__bridge CFDictionaryRef)properties);
        if(!surface || IOSurfaceLock(surface,0,nullptr)!=KERN_SUCCESS)return 30;
        auto *pixels=static_cast<uint32_t*>(IOSurfaceGetBaseAddress(surface));
        for(unsigned i=0;i<count;i++)pixels[i]=0xff000000u|i;
        if(IOSurfaceUnlock(surface,0,nullptr)!=KERN_SUCCESS)return 31;
        auto desc=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm width:64 height:64 mipmapped:NO];
        desc.storageMode=MTLStorageModeShared;
        desc.usage=MTLTextureUsageShaderRead|MTLTextureUsageRenderTarget;
        auto tex=[dev newTextureWithDescriptor:desc iosurface:surface plane:0];
        if(!tex)return 32;
        auto cb=[q commandBuffer];
        auto blit=[cb blitCommandEncoder];
        [blit copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1)
                toBuffer:data destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
        [blit endEncoding];
        if(!finished(cb))return 33;
        for(unsigned i=0;i<count;i++)if(bytes[i]!=(0xff000000u|i))return 34;
        puts("PASS IOSurface CPU to GPU");
        for(unsigned i=0;i<count;i++)bytes[i]=0xff123000u|i;
        id<MTLBuffer> input=data;
        if(readOnly) {
            // Same transfer as surface, but its input is a read-only
            // no-copy mapping and its destination is a writable IOSurface.
            const size_t length=count*sizeof(*bytes);
            void *src=mmap(nullptr,length,PROT_READ|PROT_WRITE,MAP_ANON|MAP_PRIVATE,-1,0);
            if(src==MAP_FAILED)return 96;
            memcpy(src,bytes,length);
            if(mprotect(src,length,PROT_READ)){munmap(src,length);return 97;}
            input=[dev newBufferWithBytesNoCopy:src length:length options:MTLResourceStorageModeShared
                        deallocator:^(void *p,NSUInteger n){munmap(p,n);}];
            if(!input || input.contents!=src)return 98;
        }
        cb=[q commandBuffer];
        blit=[cb blitCommandEncoder];
        [blit copyFromBuffer:input sourceOffset:0 sourceBytesPerRow:256 sourceBytesPerImage:16384
                  sourceSize:MTLSizeMake(64,64,1) toTexture:tex destinationSlice:0 destinationLevel:0 destinationOrigin:MTLOriginMake(0,0,0)];
        [blit endEncoding];
        if(!finished(cb))return 35;
        if(IOSurfaceLock(surface,kIOSurfaceLockReadOnly,nullptr)!=KERN_SUCCESS)return 36;
        pixels=static_cast<uint32_t*>(IOSurfaceGetBaseAddress(surface));
        unsigned bad=0;
        for(unsigned i=0;i<count;i++)if(pixels[i]!=(0xff123000u|i))++bad;
        IOSurfaceUnlock(surface,kIOSurfaceLockReadOnly,nullptr);
        CFRelease(surface);
        if(bad){printf("IOSurface wrong pixels: %u\n",bad);return 37;}
        puts(readOnly?"PASS read-only pages -> GPU -> writable IOSurface, 4096 pixels":"PASS IOSurface GPU to CPU");
        return 0;
    }
    if(!strcmp(test,"blit")){
        auto cb=[q commandBuffer];
        auto b=[cb blitCommandEncoder];
        [b fillBuffer:data range:NSMakeRange(64,count*4-128) value:0x72];
        [b endEncoding];
        if(!finished(cb))return 7;
        for(unsigned i=0;i<count;i++)if(bytes[i]!=(i<16||i>=count-16?i*17u+31u:0x72727272u))return 8;
        puts("PASS MTLBlitCommandEncoder guarded 16 KiB");
        return 0;
    }
    NSString *source=@"#include <metal_stdlib>\nusing namespace metal;\n"
        "kernel void transform(device uint *v [[buffer(0)]],uint x [[thread_position_in_grid]])"
        "{ v[x]=(v[x]^0x5a5au)+x*3u; }\n"
        "vertex float4 vertex_main(uint n [[vertex_id]]){"
        "float2 p=float2(float((n<<1)&2),float(n&2));return float4(p*2.0-1.0,0.0,1.0);}\n"
        "fragment float4 fragment_main(float4 p [[position]]) {"
        "return p.x<32.0?float4(1,0,0,1):float4(0,1,0,1);}";
    NSError *err=nil;
    auto lib=[dev newLibraryWithSource:source options:nil error:&err];
    if(!lib){NSLog(@"library failed %@",err);return 9;}
    puts("PASS Metal source library");
    if(!strcmp(test,"compute") || !strcmp(test,"compile")){
        auto fn=[lib newFunctionWithName:@"transform"];
        if(!fn)return 10;
        auto pipe=[dev newComputePipelineStateWithFunction:fn error:&err];
        if(!pipe){NSLog(@"compute pipeline failed %@",err);return 11;}
        puts("PASS compute pipeline");
        if(!strcmp(test,"compile"))return 0;
        auto cb=[q commandBuffer];
        auto e=[cb computeCommandEncoder];
        [e setComputePipelineState:pipe];[e setBuffer:data offset:0 atIndex:0];
        [e dispatchThreadgroups:MTLSizeMake(count/64,1,1) threadsPerThreadgroup:MTLSizeMake(64,1,1)];
        [e endEncoding];
        if(!finished(cb))return 12;
        for(unsigned i=0;i<count;i++)if(bytes[i]!=(((i*17u+31u)^0x5a5au)+i*3u)){
            printf("Mismatch %u got %08x\n",i,bytes[i]);return 13;
        }
        puts("PASS MTLComputeCommandEncoder 4096/4096");return 0;
    }
    auto desc=[MTLRenderPipelineDescriptor new];
    desc.vertexFunction=[lib newFunctionWithName:@"vertex_main"];
    desc.fragmentFunction=[lib newFunctionWithName:@"fragment_main"];
    const bool desktop=!strcmp(test,"desktop");
    desc.colorAttachments[0].pixelFormat=desktop?MTLPixelFormatRGBA16Float:MTLPixelFormatRGBA8Unorm;
    if(!desc.vertexFunction || !desc.fragmentFunction)return 14;
    auto pipe=[dev newRenderPipelineStateWithDescriptor:desc error:&err];
    if(!pipe){NSLog(@"render pipeline failed %@",err);return 15;}
    puts("PASS vertex and fragment pipeline");
    if(!strcmp(test,"graphics"))return 0;
    if(desktop){
        constexpr int w=2560,h=1600;
        NSDictionary *attributes=@{(id)kIOSurfaceWidth:@(w),(id)kIOSurfaceHeight:@(h),
            (id)kIOSurfaceBytesPerElement:@8,(id)kIOSurfaceBytesPerRow:@(w*8),
            (id)kIOSurfacePixelFormat:@(0x52476841u),(id)kIOSurfaceAllocSize:@(w*h*8)};
        auto desc16=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA16Float
                width:w height:h mipmapped:NO];
        desc16.storageMode=MTLStorageModeShared;
        desc16.usage=MTLTextureUsageRenderTarget|MTLTextureUsageShaderRead;
        for(unsigned frame=0;frame<6;frame++) @autoreleasepool {
            IOSurfaceRef s=IOSurfaceCreate((__bridge CFDictionaryRef)attributes);
            if(!s)return 40;
            auto tex=[dev newTextureWithDescriptor:desc16 iosurface:s plane:0];
            if(!tex)return 41;
            auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
            pass.colorAttachments[0].texture=tex;
            pass.colorAttachments[0].loadAction=MTLLoadActionClear;
            pass.colorAttachments[0].clearColor=MTLClearColorMake(0,0,1,1);
            pass.colorAttachments[0].storeAction=MTLStoreActionStore;
            auto cb=[q commandBuffer];
            auto enc=[cb renderCommandEncoderWithDescriptor:pass];
            if(!enc)return 42;
            [enc setRenderPipelineState:pipe];
            [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
            [enc endEncoding];
            if(!finished(cb))return 43;
            if(IOSurfaceLock(s,kIOSurfaceLockReadOnly,nullptr)!=KERN_SUCCESS)return 44;
            auto *pixels=static_cast<const uint64_t*>(IOSurfaceGetBaseAddress(s));
            unsigned bad=0;
            for(unsigned i=0;i<w*h;++i){
                const uint64_t want=(i%w<32?0x3c00000000003c00ULL:0x3c0000003c000000ULL);
                if(pixels[i]!=want)++bad;
            }
            IOSurfaceUnlock(s,kIOSurfaceLockReadOnly,nullptr);
            CFRelease(s);
            if(bad){printf("frame %u mismatch %u\n",frame,bad);return 45;}
        }
        puts("PASS 6 full 2560x1600 RGhA IOSurface frames");return 0;
    }
    auto img=[MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatRGBA8Unorm width:64 height:64 mipmapped:NO];
    img.storageMode=MTLStorageModePrivate;
    img.usage=MTLTextureUsageRenderTarget;
    auto tex=[dev newTextureWithDescriptor:img];
    if(!tex)return 16;
    auto pass=[MTLRenderPassDescriptor renderPassDescriptor];
    pass.colorAttachments[0].texture=tex;
    pass.colorAttachments[0].loadAction=MTLLoadActionClear;
    pass.colorAttachments[0].clearColor=MTLClearColorMake(0,0,1,1);
    pass.colorAttachments[0].storeAction=MTLStoreActionStore;
    auto cb=[q commandBuffer];
    auto enc=[cb renderCommandEncoderWithDescriptor:pass];
    [enc setRenderPipelineState:pipe];
    [enc drawPrimitives:MTLPrimitiveTypeTriangle vertexStart:0 vertexCount:3];
    [enc endEncoding];
    auto b=[cb blitCommandEncoder];
    [b copyFromTexture:tex sourceSlice:0 sourceLevel:0 sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(64,64,1)
       toBuffer:data destinationOffset:0 destinationBytesPerRow:256 destinationBytesPerImage:16384];
    [b endEncoding];
    if(!finished(cb))return 17;
    unsigned bad=0;
    for(unsigned i=0;i<count;i++)if(bytes[i]!=(i%64<32?0xff0000ffu:0xff00ff00u)){
        if(!bad)printf("Pixel mismatch at %u got %08x\n",i,bytes[i]);
        ++bad;
    }
    if(bad){printf("Incorrect pixels %u\n",bad);return 18;}
    puts("PASS Metal triangle 4096/4096 pixels");return 0;
}
int main(int argc,char **argv) {
    setbuf(stdout,nullptr);
    constexpr const char *modes[]={
        "queue-burst","wide","passes","feedback","reload","caps","layers","readonly","ipc","ipc-child","pipeline","pages",
        "desktop","blit","route","events","surface","compile","compute","graphics","triangle"
    };
    if(argc!=2 || std::none_of(std::begin(modes),std::end(modes),
                               [&](const char *mode){return !strcmp(argv[1],mode);}))return 1;
    alarm(35);
    @autoreleasepool {
        @try {
            NSBundle *b=[NSBundle bundleWithPath:[NSFileManager.defaultManager.currentDirectoryPath stringByAppendingPathComponent:@"TurnipMetal.bundle"]];
            NSError *error=nil;
            if(![b loadAndReturnError:&error]){NSLog(@"load failed %@",error);return 2;}
            Class cls=[b classNamed:@"AdrenoDevice"];
            if(!cls || [NSBundle bundleForClass:cls]!=b)return 3;
            auto accel=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("AGXAccelerator"));
            if(!accel)return 4;
            if(!strcmp(argv[1],"route")){
                id<MTLDevice> other=(id<MTLDevice>)[(id<ShellInit>)[b.principalClass alloc] initWithAcceleratorPort:accel];
                IOObjectRelease(accel);
                if(!other || [other isKindOfClass:cls])return 60;
                printf("Non-compositor class=%s name=%s\n",class_getName([other class]),other.name.UTF8String);
                if(![NSStringFromClass([other class]) containsString:@"NMV2"])return 61;
                int rc=evaluate(other,"blit");
                printf("M9 route result=%d\n",rc);
                return rc;
            }
            id<MTLDevice> dev=[(id<TestInitializer>)[cls alloc] initWithAccelerator:accel];
            IOObjectRelease(accel);
            if(!dev || [dev class]!=cls)return 4;
            [(id<TestInitializer>)dev initLimits];
            printf("Metal bundle=%s class=%s name=%s\n",b.bundleIdentifier.UTF8String,class_getName(cls),dev.name.UTF8String);
            int rc=evaluate(dev,argv[1]);
            printf("Metal result %s=%d\n",argv[1],rc);
            return rc;
        } @catch(NSException *exc) {NSLog(@"exception %@",exc);return 19;}
    }
}
