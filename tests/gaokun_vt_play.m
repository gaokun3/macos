// SPDX-License-Identifier: BSD-2-Clause-Patent
// AVPlayerView setup adapted from UniXNU-tb710fu (4c507c15) IrisPlayer.m.
// Use a synthetic clip with distinct, time-stamped frames and no audio.
#import <AVKit/AVKit.h>
#import <Cocoa/Cocoa.h>
#import <QuartzCore/QuartzCore.h>
#import <IOSurface/IOSurface.h>
#include "gaokun_vt_frame.h"
// Per-picture A690 readback for the AVPlayer trial. Both planes are read
// before the CPU maps the pixel buffer, so a CPU lock can't hide stale data.
#import <Metal/Metal.h>
#import <CoreVideo/CVMetalTextureCache.h>
static bool readback(CVPixelBufferRef img, uint8_t *hash) {
    static id<MTLDevice> device;
    static id<MTLCommandQueue> queue;
    static CVMetalTextureCacheRef cache;
    static id<MTLBuffer> buffer;
    if (!device) {
        device=MTLCreateSystemDefaultDevice();
        queue=[device newCommandQueue];
        printf("metal=%s\n",device.name.UTF8String);
        if (CVMetalTextureCacheCreate(NULL,NULL,device,NULL,&cache)!=kCVReturnSuccess) return false;
    }
    if (!cache || !queue || CVPixelBufferGetPlaneCount(img)!=2) return false;
    const bool ten=CVPixelBufferGetPixelFormatType(img)==kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange;
    const size_t row=CVPixelBufferGetWidth(img)*(ten ? 2:1), height=CVPixelBufferGetHeight(img);
    const size_t stride=(row+255)&~255ul, size=stride*(height+height/2);
    if (!buffer || buffer.length<size)
        buffer=[device newBufferWithLength:size options:MTLResourceStorageModeShared];
    if (!buffer) return false;
    id<MTLCommandBuffer> cmd=[queue commandBuffer];
    id<MTLBlitCommandEncoder> enc=[cmd blitCommandEncoder];
    CVMetalTextureRef refs[2]={NULL,NULL};
    bool ok=cmd && enc;
    for (unsigned p=0;p<2 && ok;++p) {
        const MTLPixelFormat fmt=ten ? (p ? MTLPixelFormatRG16Unorm:MTLPixelFormatR16Unorm) :
                                           (p ? MTLPixelFormatRG8Unorm:MTLPixelFormatR8Unorm);
        const size_t w=CVPixelBufferGetWidthOfPlane(img,p), h=CVPixelBufferGetHeightOfPlane(img,p);
        int e=CVMetalTextureCacheCreateTextureFromImage(NULL,cache,img,NULL,fmt,w,h,p,&refs[p]);
        if (e || !refs[p] || !CVMetalTextureGetTexture(refs[p])) {ok=false;break;}
        [enc copyFromTexture:CVMetalTextureGetTexture(refs[p]) sourceSlice:0 sourceLevel:0
            sourceOrigin:MTLOriginMake(0,0,0) sourceSize:MTLSizeMake(w,h,1) toBuffer:buffer
            destinationOffset:p*stride*height destinationBytesPerRow:stride destinationBytesPerImage:stride*h];
    }
    [enc endEncoding];
    if (ok) {
        [cmd commit];
        [cmd waitUntilCompleted];
        ok=cmd.status==MTLCommandBufferStatusCompleted;
    }
    for (int i=0;i<2;++i) if (refs[i]) CFRelease(refs[i]);
    if (ok) {
        CC_SHA256_CTX digest;
        CC_SHA256_Init(&digest);
        for(size_t i=0;i<height+height/2;++i)
            CC_SHA256_Update(&digest,(const uint8_t *)buffer.contents+stride*i,(CC_LONG)row);
        CC_SHA256_Final(hash,&digest);
    }
    return ok;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc<2 || argc>3 || (argc==3 && strcmp(argv[2],"--p010"))) {
            fputs("Usage: gaokun-vt-play SHORT_CLIP [--p010]\n",stderr);
            return 2;
        }
        VTRegisterSupplementalVideoDecoderIfAvailable(kCMVideoCodecType_VP9);
        struct GkVtStats before={0};
        if (!idle_snapshot(&before,true)) return 1;
        requested=argc==3 ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange : kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
        [NSApp finishLaunching];
        NSRect rect=NSMakeRect(0,0,720,408);
        NSWindow *win=[[NSWindow alloc] initWithContentRect:rect styleMask:NSWindowStyleMaskTitled
                         backing:NSBackingStoreBuffered defer:NO];
        win.title=@"Gaokun3 · VideoToolbox";
        win.releasedWhenClosed=NO;
        AVPlayerView *view=[[AVPlayerView alloc] initWithFrame:rect];
        view.controlsStyle=AVPlayerViewControlsStyleNone;
        win.contentView=view;
        [win center];
        win.level=NSFloatingWindowLevel; [win makeKeyAndOrderFront:nil]; [win orderFrontRegardless];
        AVPlayerItem *item=[AVPlayerItem playerItemWithURL:[NSURL fileURLWithPath:@(argv[1])]];
        AVPlayerItemVideoOutput *tap=[[AVPlayerItemVideoOutput alloc] initWithPixelBufferAttributes:
                      @{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(requested)}];
        tap.suppressesPlayerRendering=NO;
        [item addOutput:tap];
        __block BOOL finished=NO;
        id token=[[NSNotificationCenter defaultCenter] addObserverForName:AVPlayerItemDidPlayToEndTimeNotification
           object:item queue:nil usingBlock:^(NSNotification *n){ finished=YES; }];
        view.player=[AVPlayer playerWithPlayerItem:item];
        view.player.muted=YES;
        [view.player play];
        // Poll the player clock on the main thread. Metal completion and two
        // frame digests can take longer than one display interval. Retain at
        // most four pictures and fail the trial on overflow, never skip ahead.
        dispatch_queue_t checks=dispatch_queue_create("gaokun.vt.readback",DISPATCH_QUEUE_SERIAL);
        dispatch_semaphore_t space=dispatch_semaphore_create(4);
        __block unsigned bad=0,stale=0;
        unsigned seen=0;
        bool overflow=false;
        NSMutableSet *surfaces=[NSMutableSet new];
        const double t=CACurrentMediaTime();
        BOOL visible=NO;
        while (!finished && item.status!=AVPlayerItemStatusFailed && CACurrentMediaTime()-t<24) {
            @autoreleasepool {
                NSEvent *e=[NSApp nextEventMatchingMask:NSEventMaskAny untilDate:[NSDate dateWithTimeIntervalSinceNow:0.003] inMode:NSDefaultRunLoopMode dequeue:YES];
                if (e) [NSApp sendEvent:e];
                [NSApp updateWindows];
                visible |= (view.readyForDisplay && (win.occlusionState&NSWindowOcclusionStateVisible));
                CMTime now=[tap itemTimeForHostTime:CACurrentMediaTime()];
                if (seen>=kLimit || !CMTIME_IS_NUMERIC(now) || ![tap hasNewPixelBufferForItemTime:now]) continue;
                struct Frame *f=&frames[seen];
                CVPixelBufferRef img=[tap copyPixelBufferForItemTime:now itemTimeForDisplay:&f->pts];
                if (!img) continue;
                IOSurfaceRef surf=CVPixelBufferGetIOSurface(img);
                if (surf) [surfaces addObject:@(IOSurfaceGetID(surf))];
                if (dispatch_semaphore_wait(space,DISPATCH_TIME_NOW)) {
                    CVPixelBufferRelease(img);
                    overflow=true;
                    break;
                }
                const unsigned index=seen++;
                dispatch_async(checks, ^{
                    @autoreleasepool {
                        uint8_t gpu[32]={};
                        const bool fromMetal=readback(img,gpu);
                        if (!digest_picture(img,f) || !fromMetal || memcmp(f->hash,gpu,32)) ++bad;
                        if (index && !memcmp(f->hash,frames[index-1].hash,32)) ++stale;
                        CVPixelBufferRelease(img);
                    }
                    dispatch_semaphore_signal(space);
                });
            }
        }
        [[NSNotificationCenter defaultCenter] removeObserver:token];
        dispatch_sync(checks, ^{});
        if (overflow) fputs("Metal readback queue overflow\n",stderr);
        for (unsigned n=0;n<seen;++n) {
            struct Frame *f=&frames[n];
            printf("frame=%u time=%lld/%d hash=",n,(long long)f->pts.value,f->pts.timescale);
            for(unsigned i=0;i<32;i++) printf("%02x",f->hash[i]);
            puts("");
        }
        printf("ready=%u shown=%u occ=%lu window=%ld\n",view.readyForDisplay,win.visible,win.occlusionState,(long)win.windowNumber);
        printf("finished=%u visible=%u frames=%u distinct_surfaces=%lu stale=%u bad=%u elapsed=%.2f status=%ld err=%ld\n",
            finished,visible,seen,surfaces.count,stale,bad,CACurrentMediaTime()-t,
            (long)item.status,(long)item.error.code);
        [view.player pause];
        [item removeOutput:tap];
        [view.player replaceCurrentItemWithPlayerItem:nil];
        view.player=nil;
        [win close];
        // AVPlayer may also open short preroll sessions. Verify the
        // visible frames individually. Use gaokun-vt-check for exact
        // one-session accounting and the VT hardware property.
        struct GkVtStats after={0};
        if (!idle_snapshot(&after,false) || after.runs<=before.runs || after.messages<=before.messages ||
            after.rx<=before.rx || after.closed<=before.closed || after.errors!=before.errors ||
            after.late!=before.late || after.sessionerr!=before.sessionerr || after.hosterr!=before.hosterr ||
            after.skipped!=before.skipped || after.dropped!=before.dropped) return 1;
        if (overflow || !finished || !visible || !seen || bad || stale || after.pic-before.pic<seen ||
            after.in-before.in<seen || after.out-before.out<seen) return 1;
        printf("playback=1 mask=%x frames=%u surfaces=%lu cancelled=%u maps=0 bytes=0\n",
            after.mask,seen,(unsigned long)surfaces.count,after.dbufcancel-before.dbufcancel);
        return 0;
    }
}
