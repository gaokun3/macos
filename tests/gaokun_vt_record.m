// SPDX-License-Identifier: GPL-2.0-only
// Record this process's test window only. No desktop, audio or cursor.
#import <AppKit/AppKit.h>
#import <ScreenCaptureKit/ScreenCaptureKit.h>
#import <AVFoundation/AVFoundation.h>
#include <stdio.h>
#include <sys/sysctl.h>

static FILE *report;
static void counts(void) {
    char buf[512]={0};size_t len=sizeof buf;
    if(!sysctlbyname("kern.gaokun_avc_info",buf,&len,NULL,0))fprintf(report,"%s\n",buf);
    fflush(report);
}
static void finish(int status,NSError *error) {
    if(error)fprintf(report,"domain=%s code=%ld\n",error.domain.UTF8String,(long)error.code);
    fprintf(report,"exit=%d\n",status);
    counts();exit(status);
}

@interface GKMovingBars : NSView
@property NSUInteger frameNo;
@end
@implementation GKMovingBars
- (void)drawRect:(NSRect)rect {
    (void)rect;
    CGFloat w=NSWidth(self.bounds),h=NSHeight(self.bounds);
    [[NSColor colorWithSRGBRed:0.045 green:0.08 blue:0.12 alpha:1] setFill];
    NSRectFill(self.bounds);
    for(unsigned j=0;j<8;j++){
        unsigned phase=(j+self.frameNo/8)%8;
        [[NSColor colorWithWhite:(25+phase*28)/255.0 alpha:1] setFill];
        NSRectFill(NSMakeRect(j*w/8,h*.27,w/8,h*.45));
    }
    [[NSColor colorWithSRGBRed:0.2 green:0.9 blue:0.75 alpha:1] setFill];
    NSRectFill(NSMakeRect(0,h*.20,(1+self.frameNo%90)*w/90,h*.035));
    NSDictionary *attr=@{NSFontAttributeName:[NSFont monospacedDigitSystemFontOfSize:28 weight:NSFontWeightMedium],
                         NSForegroundColorAttributeName:NSColor.whiteColor};
    [[NSString stringWithFormat:@"GAOKUN3     %06lu",(unsigned long)self.frameNo]
        drawAtPoint:NSMakePoint(30,h*.79) withAttributes:attr];
}
@end

@interface RecordTest : NSObject <SCRecordingOutputDelegate,SCStreamDelegate>
@property(strong) NSWindow *window;
@property(strong) GKMovingBars *pattern;
@property(strong) SCStream *stream;
@property(strong) SCRecordingOutput *file;
@property(strong) NSURL *url;
@property(copy) NSString *codec;
@end
@implementation RecordTest
- (void)start {
    NSRect r=NSMakeRect(0,0,768,432);
    self.window=[[NSWindow alloc] initWithContentRect:r styleMask:NSWindowStyleMaskBorderless backing:NSBackingStoreBuffered defer:NO];
    self.window.releasedWhenClosed=NO;
    self.pattern=[[GKMovingBars alloc] initWithFrame:r];
    self.window.contentView=self.pattern;
    self.window.hasShadow=NO;
    self.window.title=@"Gaokun3 Video Test";
    [self.window center];
    [self.window orderFrontRegardless];
    [NSTimer scheduledTimerWithTimeInterval:1./30 repeats:YES block:^(NSTimer *timer){
        (void)timer;
        self.pattern.frameNo+=1;
        self.pattern.needsDisplay=YES;
    }];
    if(!self.url)return;
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,NSEC_PER_SEC),dispatch_get_main_queue(),^{
        CGWindowID wid=(CGWindowID)self.window.windowNumber;
        [SCShareableContent getCurrentProcessShareableContentWithCompletionHandler:^(SCShareableContent *list,NSError *error){
            if(error || !list)finish(3,error);
            for(SCWindow *w in list.windows)if(w.windowID==wid && w.owningApplication.processID==NSProcessInfo.processInfo.processIdentifier){
                dispatch_async(dispatch_get_main_queue(),^{[self capture:w];});
                return;
            }
            finish(4,nil);
        }];
    });
}
- (void)capture:(SCWindow *)window {
    SCContentFilter *filter=[[SCContentFilter alloc] initWithDesktopIndependentWindow:window];
    SCStreamConfiguration *config=[SCStreamConfiguration new];
    config.width=1280;config.height=720;
    config.showsCursor=NO;config.capturesAudio=NO;
    config.captureMicrophone=NO;config.minimumFrameInterval=CMTimeMake(1,30);
    config.ignoreShadowsSingleWindow=YES;
    self.stream=[[SCStream alloc] initWithFilter:filter configuration:config delegate:self];
    SCRecordingOutputConfiguration *output=[SCRecordingOutputConfiguration new];
    output.outputURL=self.url;
    if(![output.availableVideoCodecTypes containsObject:self.codec])finish(5,nil);
    output.videoCodecType=self.codec;output.outputFileType=AVFileTypeQuickTimeMovie;
    self.file=[[SCRecordingOutput alloc] initWithConfiguration:output delegate:self];
    NSError *error=nil;
    if(![self.stream addRecordingOutput:self.file error:&error])finish(6,error);
    [self.stream startCaptureWithCompletionHandler:^(NSError *e){if(e)finish(7,e);}];
}
- (void)stream:(SCStream *)stream didStopWithError:(NSError *)e {finish(8,e);}
- (void)recordingOutputDidStartRecording:(SCRecordingOutput *)recording {
    fprintf(report,"started codec=%s\n",self.codec.UTF8String);
    counts();
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,5*NSEC_PER_SEC),dispatch_get_main_queue(),^{
        [self.stream stopCaptureWithCompletionHandler:^(NSError *e){if(e)finish(9,e);}];
    });
}
- (void)recordingOutput:(SCRecordingOutput *)recording didFailWithError:(NSError *)error {finish(10,error);}
- (void)recordingOutputDidFinishRecording:(SCRecordingOutput *)recording {
    fprintf(report,"seconds=%.3f bytes=%ld\n",CMTimeGetSeconds(recording.recordedDuration),(long)recording.recordedFileSize);
    finish(0,nil);
}
@end

int main(int argc,char **argv){@autoreleasepool{
    if(argc!=3 || (strcmp(argv[1],"show") && strcmp(argv[1],"avc") && strcmp(argv[1],"hevc")))return 1;
    NSString *stem=[NSString stringWithUTF8String:argv[2]];
    if(!stem.isAbsolutePath)return 1;
    report=fopen([stem stringByAppendingString:@".log"].fileSystemRepresentation,"wx");
    if(!report)return 2;
    counts();
    [NSApplication sharedApplication];
    [NSApp setActivationPolicy:NSApplicationActivationPolicyAccessory];
    [NSApp finishLaunching];
    RecordTest *demo=[RecordTest new];
    const bool show=!strcmp(argv[1],"show");
    if(!show){
        demo.url=[NSURL fileURLWithPath:[stem stringByAppendingString:@".mov"]];
        if([NSFileManager.defaultManager fileExistsAtPath:demo.url.path])finish(12,nil);
        demo.codec=!strcmp(argv[1],"hevc")?AVVideoCodecTypeHEVC:AVVideoCodecTypeH264;
    }
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW,(show?60:24)*NSEC_PER_SEC),dispatch_get_main_queue(),^{finish(show?0:11,nil);});
    [demo start];
    [NSApp run];
    return 0;
}}
