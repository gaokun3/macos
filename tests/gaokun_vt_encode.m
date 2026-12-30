// SPDX-License-Identifier: GPL-2.0-only
// Independent VT client. No screen / camera / microphone access.
// Only the generated Annex B bytes go to stdout. All counters go to stderr.
#import <Foundation/Foundation.h>
#import <VideoToolbox/VideoToolbox.h>
#import <CoreMedia/CoreMedia.h>
#include <sys/sysctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

typedef struct {
    pthread_mutex_t lock;
    unsigned count,frames,bad,keys,firstKey,forceKey,force;
    size_t total;
    BOOL described,hevc;
} Stats;

typedef struct { unsigned avc,hevc,attachments; bool valid; } Board;
static Board counters(void) {
    char b[512]={0};size_t n=sizeof b;
    Board result={0};
    if(!sysctlbyname("kern.gaokun_avc_info",b,&n,NULL,0)){
        fprintf(stderr,"%s\n",b);
        const char *codec=strstr(b," avc="),*dpb=strstr(b," dpb=");
        result.valid=codec && dpb && sscanf(codec," avc=%u hevc=%u",&result.avc,&result.hevc)==2 &&
            sscanf(dpb," dpb=%*u/%*u/%*u/%u",&result.attachments)==1;
    }
    return result;
}
static int hardware(VTCompressionSessionRef vt) {
    CFTypeRef flag=NULL;
    OSStatus rc=VTSessionCopyProperty(vt,kVTCompressionPropertyKey_UsingHardwareAcceleratedVideoEncoder,NULL,&flag);
    const int ok=(rc==kVTPropertyNotSupportedErr && !flag)?-1:
        (rc==noErr && flag && CFEqual(flag,kCFBooleanTrue)?1:0);
    fprintf(stderr,"hw_query=%d present=%u\n",(int)rc,flag!=NULL);
    if(flag) CFRelease(flag);
    return ok;
}
static bool nal(Stats *s,const uint8_t *bytes,size_t n) {
    const uint8_t start[]={0,0,0,1};
    if(!n || !bytes || n>(32u<<20) || fwrite(start,1,4,stdout)!=4 || fwrite(bytes,1,n,stdout)!=n)return false;
    s->total+=4+n;
    return true;
}
static bool sample(Stats *s,CMSampleBufferRef sb,unsigned index) {
    if(index!=s->frames || index>=s->count || !CMSampleBufferDataIsReady(sb) ||
        CMSampleBufferGetNumSamples(sb)!=1 || CMTimeCompare(CMSampleBufferGetPresentationTimeStamp(sb),CMTimeMake(index,30)))return false;
    CMFormatDescriptionRef d=CMSampleBufferGetFormatDescription(sb);
    if(!d || CMFormatDescriptionGetMediaSubType(d)!=(s->hevc?kCMVideoCodecType_HEVC:kCMVideoCodecType_H264))return false;
    bool key=false;
    CFArrayRef at=CMSampleBufferGetSampleAttachmentsArray(sb,false);
    if(at && CFArrayGetCount(at))key=!CFDictionaryContainsKey(CFArrayGetValueAtIndex(at,0),kCMSampleAttachmentKey_NotSync);
    size_t sets=0,len=0;
    const uint8_t *bytes=NULL;
    int nlen=0;
    const unsigned minimum=s->hevc?3:2;
    OSStatus (*parameter)(CMVideoFormatDescriptionRef,size_t,const uint8_t **,size_t *,size_t *,int *) =
        s->hevc ? CMVideoFormatDescriptionGetHEVCParameterSetAtIndex : CMVideoFormatDescriptionGetH264ParameterSetAtIndex;
    if(parameter(d,0,&bytes,&len,&sets,&nlen) ||
       nlen<1||nlen>4||sets<minimum||sets>32)return false;
    if(!s->described || key) {
        for(size_t j=0;j<sets;j++){
            if(parameter(d,j,&bytes,&len,NULL,NULL) ||
               !nal(s,bytes,len))return false;
        }
        s->described=YES;
    }
    CMBlockBufferRef block=CMSampleBufferGetDataBuffer(sb);
    if(!block)return false;
    size_t n=CMBlockBufferGetDataLength(block);
    if(!n || n>(32u<<20))return false;
    uint8_t *p=malloc(n);
    if(!p)return false;
    bool ok=!CMBlockBufferCopyDataBytes(block,0,n,p), picture=false,idr=false;
    for(size_t pos=0;ok && pos<n;) {
        if(n-pos<(size_t)nlen){ok=false;break;}
        unsigned k=0;
        for(int j=0;j<nlen;j++)k=(k<<8)|p[pos++];
        if(k>n-pos || !nal(s,p+pos,k)){ok=false;break;}
        if(s->hevc){
            if(k<2){ok=false;break;}
            unsigned type=(p[pos]>>1)&63;
            if(type<32) picture=true;
            if(type==19 || type==20) idr=true;
        }else{
            unsigned type=p[pos]&31;
            if(type==1 || type==5) picture=true;
            if(type==5)idr=true;
        }
        pos+=k;
    }
    free(p);
    if(idr){s->keys++;if(!index)s->firstKey++;if(index==s->force)s->forceKey++;}
    return ok && picture;
}
static void output(void *ctx,void *source,OSStatus rc,VTEncodeInfoFlags flags,CMSampleBufferRef sb){
    Stats *s=ctx;
    pthread_mutex_lock(&s->lock);
    unsigned index=(unsigned)(uintptr_t)source-1;
    if(rc || !sb || flags&kVTEncodeInfo_FrameDropped || !sample(s,sb,index)){
        if(s->bad++<4)fprintf(stderr,"bad completion at %u rc=%d flags=%u\n",index,(int)rc,(unsigned)flags);
    }else ++s->frames;
    pthread_mutex_unlock(&s->lock);
}
static OSStatus prop(VTCompressionSessionRef s,CFStringRef k,id v){
    return VTSessionSetProperty(s,k,(__bridge CFTypeRef)v);
}
int main(int argc,char **argv){@autoreleasepool{
    const bool low=argc>1 && !strcmp(argv[1],"--low-latency");
    if(low){++argv;--argc;}
    const bool hevc=argc>1 && !strcmp(argv[1],"hevc");
    if(hevc){++argv;--argc;}
    if(argc<4 || argc>6)return 2;
    if(argc>4 && strcmp(argv[4],"full") && strcmp(argv[4],"video"))return 2;
    const int w=atoi(argv[1]),h=atoi(argv[2]),count=atoi(argv[3]);
    if(w<128 || w>4096 || h<128 || h>4096 || (w|h)&1 || count<1 || count>900)return 2;
    const bool full=argc>4 && !strcmp(argv[4],"full");
    const int forced=argc>5 ? atoi(argv[5]):-1;
    if(argc>5 && (forced<0 || forced>=count))return 2;
    Stats state={.hevc=hevc,.lock=PTHREAD_MUTEX_INITIALIZER,.count=(unsigned)count,.force=(unsigned)forced};
    OSType fmt=full?kCVPixelFormatType_420YpCbCr8BiPlanarFullRange:kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    NSMutableDictionary *spec=[NSMutableDictionary dictionary];
    spec[(__bridge NSString *)kVTVideoEncoderSpecification_RequireHardwareAcceleratedVideoEncoder]=@YES;
    if(low)spec[(__bridge NSString *)kVTVideoEncoderSpecification_EnableLowLatencyRateControl]=@YES;
    NSDictionary *attrs=@{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(fmt),
        (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{},
        (__bridge NSString *)kCVPixelBufferWidthKey:@(w),(__bridge NSString *)kCVPixelBufferHeightKey:@(h)};
    VTCompressionSessionRef vt=NULL;
    const Board before=counters();
    OSStatus rc=VTCompressionSessionCreate(NULL,w,h,hevc?kCMVideoCodecType_HEVC:kCMVideoCodecType_H264,(__bridge CFDictionaryRef)spec,
        low?NULL:(__bridge CFDictionaryRef)attrs,NULL,output,&state,&vt);
    fprintf(stderr,"create=%d %dx%d n=%d codec=%s range=%s\n",(int)rc,w,h,count,hevc?"hevc":"h264",full?"pc":"tv");
    if(rc || !vt)return 3;
    CFTypeRef name=NULL;
    VTSessionCopyProperty(vt,kVTCompressionPropertyKey_EncoderID,NULL,&name);
    id value=CFBridgingRelease(name);
    fprintf(stderr,"low=%d id=%s\n",low,[value isKindOfClass:NSString.class]?[value UTF8String]:"none");
    const bool wrapper=low && [value isKindOfClass:NSString.class] &&
        [value isEqualToString:hevc?@"com.apple.videotoolbox.videoencoder.hevc.rtvc":
                                   @"com.apple.videotoolbox.videoencoder.h264.rtvc"];
    if (low) {
        const int ps=(int)prop(vt,kVTCompressionPropertyKey_ProfileLevel,
                           (__bridge NSString *)(hevc?kVTProfileLevel_HEVC_Main_AutoLevel:kVTProfileLevel_H264_High_AutoLevel));
        if(ps){fprintf(stderr,"profile=%d\n",ps);VTCompressionSessionInvalidate(vt);CFRelease(vt);return 5;}
    }
    fprintf(stderr,"rt=%d reorder=%d gop=%d fps=%d bitrate=%d\n",
        (int)prop(vt,kVTCompressionPropertyKey_RealTime,@YES),
        (int)prop(vt,kVTCompressionPropertyKey_AllowFrameReordering,@NO),
        (int)prop(vt,kVTCompressionPropertyKey_MaxKeyFrameInterval,@30),
        (int)prop(vt,kVTCompressionPropertyKey_ExpectedFrameRate,@30),
        (int)prop(vt,kVTCompressionPropertyKey_AverageBitRate,@(w>1920?12000000:4000000)));
    rc=VTCompressionSessionPrepareToEncodeFrames(vt);
    const int hw=hardware(vt);
    const bool allowed=hw==1 || (wrapper && hw==-1);
    fprintf(stderr,"prepare=%d hw=%d\n",(int)rc,hw);counters();
    int sent=0;
    CFAbsoluteTime start=CFAbsoluteTimeGetCurrent();
    for(int frame=0;!rc && allowed && frame<count;frame++){@autoreleasepool{
        CVPixelBufferRef pixel=NULL;
        rc=CVPixelBufferCreate(NULL,w,h,fmt,(__bridge CFDictionaryRef)attrs,&pixel);
        if(rc || !pixel)break;
        rc=CVPixelBufferLockBaseAddress(pixel,0);
        if(rc){CVPixelBufferRelease(pixel);break;}
        for(int plane=0;plane<2;plane++){
            size_t stride=CVPixelBufferGetBytesPerRowOfPlane(pixel,plane);
            uint8_t *dst=CVPixelBufferGetBaseAddressOfPlane(pixel,plane);
            const int rows=plane?h/2:h;
            if(!dst || stride<(size_t)w){rc=-1;break;}
            if(plane) memset(dst,128,stride*rows);
            else {
                for(int x=0;x<w;x++)dst[x]=24+28*(((8*x)/w+frame)%8);
                for(int y=1;y<rows;y++)memcpy(dst+y*stride,dst,w);
            }
        }
        CVPixelBufferUnlockBaseAddress(pixel,0);
        VTEncodeInfoFlags flags=0;
        NSDictionary *options=frame==forced?@{(__bridge NSString *)kVTEncodeFrameOptionKey_ForceKeyFrame:@YES}:nil;
        if(!rc)rc=VTCompressionSessionEncodeFrame(vt,pixel,CMTimeMake(frame,30),CMTimeMake(1,30),
            (__bridge CFDictionaryRef)options,(void *)(uintptr_t)(frame+1),&flags);
        CVPixelBufferRelease(pixel);
        if(rc || (flags&kVTEncodeInfo_FrameDropped)){fprintf(stderr,"submit=%d rc=%d flags=%u\n",frame,(int)rc,(unsigned)flags);break;}
        sent++;
    }}
    if(!rc && allowed)rc=VTCompressionSessionCompleteFrames(vt,kCMTimeInvalid);
    const int finalHW=hardware(vt);
    const int proof=hw==finalHW?hw:0;
    VTCompressionSessionInvalidate(vt);CFRelease(vt);
    fprintf(stderr,"finish=%d hardware=%d sent=%d received=%u errors=%u idr=%u forced=%u bytes=%zu elapsed=%.4f\n",
            (int)rc,proof,sent,state.frames,state.bad,state.keys,state.forceKey,state.total,CFAbsoluteTimeGetCurrent()-start);
    const Board after=counters();
    // Apple's outer RTVC session can lack the hardware property. In that
    // case require an exact Gen1 completion and DPB for every callback.
    const bool rtProof=wrapper && proof!=0 && before.valid && after.valid &&
        after.hevc-before.hevc==(hevc?(unsigned)count:0) &&
        after.avc-before.avc==(hevc?0:(unsigned)count) &&
        after.attachments-before.attachments==(unsigned)count;
    fprintf(stderr,"rt_proof=%d\n",rtProof);
    return !rc && (low?rtProof:proof==1) && sent==count && state.frames==state.count && !state.bad && state.firstKey &&
           (forced<0 || state.forceKey) && !fflush(stdout)?0:4;
}}
