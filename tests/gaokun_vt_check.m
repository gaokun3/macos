// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from limingerf/UniXNU-tb710fu 4c507c15, scripts/tests/tb710fu_vt_decode_check.m.
// One PTS-matched output per access unit, with visible rows only.
#include "gaokun_vt_frame.h"

struct DecodeCounts {
    atomic_uint pictures;
    atomic_uint errors;
    atomic_uint format;
    atomic_uint_fast64_t first_ns;
    atomic_uint_fast64_t last_ns;
};

static void picture(void *context, void *sample, OSStatus status, VTDecodeInfoFlags flags,
                    CVImageBufferRef image, CMTime pts, CMTime duration)
{
    struct Frame *f=sample;
    (void)duration;
    struct DecodeCounts *counts = context;
    if (status != noErr || (flags & kVTDecodeInfo_FrameDropped) || !image || !f ||
        !CMTIME_IS_NUMERIC(pts) || CMTimeCompare(f->pts,pts) || atomic_exchange(&f->returned,true) ||
        !digest_picture(image,f))
        atomic_fetch_add_explicit(&counts->errors, 1u, memory_order_relaxed);
    else {
        uint64_t now = clock_gettime_nsec_np(CLOCK_MONOTONIC_RAW);
        uint_fast64_t zero = 0;
        atomic_compare_exchange_strong(&counts->first_ns, &zero, now);
        atomic_store(&counts->last_ns, now);
        atomic_store(&counts->format, CVPixelBufferGetPixelFormatType(image));
        atomic_fetch_add_explicit(&counts->pictures, 1u, memory_order_relaxed);
    }
}

static AVAssetTrack *video_track(AVURLAsset *asset)
{
    __block AVAssetTrack *track = nil;
    dispatch_semaphore_t ready = dispatch_semaphore_create(0);
    [asset loadTracksWithMediaType:AVMediaTypeVideo
                 completionHandler:^(NSArray<AVAssetTrack *> *tracks, NSError *error) {
        if (error) fprintf(stderr, "%s\n", error.localizedDescription.UTF8String);
        track = tracks.firstObject;
        dispatch_semaphore_signal(ready);
    }];
    if (dispatch_semaphore_wait(ready, dispatch_time(DISPATCH_TIME_NOW, 15 * NSEC_PER_SEC))) return nil;
    return track;
}

static int verify_clip(NSString *path,bool requireBoard)
{
    for (unsigned i=0;i<kLimit;++i) atomic_store(&frames[i].returned,false);
    AVURLAsset *asset = [AVURLAsset URLAssetWithURL:[NSURL fileURLWithPath:path] options:nil];
    AVAssetTrack *track = video_track(asset);
    if (!track) {
        fputs("Could not load a video track\n", stderr);
        return 1;
    }

    AVAssetReader *reader = [[AVAssetReader alloc] initWithAsset:asset error:NULL];
    AVAssetReaderTrackOutput *output = [[AVAssetReaderTrackOutput alloc] initWithTrack:track
                                                                      outputSettings:nil];
    if (!reader || ![reader canAddOutput:output]) {
        fputs("Could not open the compressed video samples\n", stderr);
        return 1;
    }
    [reader addOutput:output];
    if (![reader startReading]) {
        fputs("Could not read the compressed video samples\n", stderr);
        return 1;
    }

    struct DecodeCounts counts = {0};
    VTDecompressionSessionRef decoder = NULL;
    OSStatus status = noErr;
    unsigned submitted = 0;
    unsigned accepted = 0;
    bool hevc=false,vp9=false;
    struct GkVtStats before={0},after={0};
    CMSampleBufferRef sample;
    while ((sample = [output copyNextSampleBuffer]) != NULL) {
        // AVAssetReader can return a zero-sample timing marker before the first frame.
        if (CMSampleBufferGetNumSamples(sample) == 0) {
            CFRelease(sample);
            continue;
        }
        if (!decoder) {
            CMFormatDescriptionRef format = CMSampleBufferGetFormatDescription(sample);
            const FourCharCode codec = format ? CMFormatDescriptionGetMediaSubType(format) : 0u;
            if (codec != kCMVideoCodecType_H264 && codec != kCMVideoCodecType_HEVC && codec != kCMVideoCodecType_VP9) {
                fputs("Use an H.264, HEVC or VP9 clip\n", stderr);
                CFRelease(sample);
                return 1;
            }
            hevc=codec==kCMVideoCodecType_HEVC;
            vp9=codec==kCMVideoCodecType_VP9;
            if (vp9) VTRegisterSupplementalVideoDecoderIfAvailable(codec);
            printf("codec=%c%c%c%c vt_hw_supported=%u\n",codec>>24,(codec>>16)&255,(codec>>8)&255,codec&255,
                   (unsigned)VTIsHardwareDecodeSupported(codec));
            // Register first. VT may issue a probe frame before our session.
            if (requireBoard && !idle_snapshot(&before,true)) {
                fputs("Gaokun3 decoder unavailable or busy\n",stderr);
                CFRelease(sample);
                return 1;
            }
            NSDictionary *requireHardware = @{
                (__bridge NSString *)kVTVideoDecoderSpecification_RequireHardwareAcceleratedVideoDecoder: @YES,
            };
            NSDictionary *pixel=@{(__bridge NSString *)kCVPixelBufferPixelFormatTypeKey:@(requested),
                                  (__bridge NSString *)kCVPixelBufferIOSurfacePropertiesKey:@{}};
            VTDecompressionOutputCallbackRecord callback = {picture, &counts};
            status = VTDecompressionSessionCreate(kCFAllocatorDefault, format,
                (__bridge CFDictionaryRef)requireHardware, (__bridge CFDictionaryRef)pixel, &callback, &decoder);
            if (status != noErr) {
                CFRelease(sample);
                break;
            }
        }

        CMTime pts=CMSampleBufferGetOutputPresentationTimeStamp(sample);
        if (CMSampleBufferGetNumSamples(sample)!=1 || !CMTIME_IS_NUMERIC(pts) || submitted==kLimit) {
            CFRelease(sample);
            status=paramErr;
            break;
        }
        struct Frame *f=&frames[submitted++];
        f->pts=pts;
        status = VTDecompressionSessionDecodeFrame(decoder, sample,
            kVTDecodeFrame_EnableAsynchronousDecompression | kVTDecodeFrame_EnableTemporalProcessing,
            f, NULL);
        accepted += (unsigned)CMSampleBufferGetNumSamples(sample);
        CFRelease(sample);
        if (status != noErr) break;
    }

    bool hardware = false;
    if (decoder) {
        const OSStatus flushed = VTDecompressionSessionFinishDelayedFrames(decoder);
        const OSStatus waited = VTDecompressionSessionWaitForAsynchronousFrames(decoder);
        if (status == noErr) status = flushed != noErr ? flushed : waited;
        CFTypeRef property = NULL;
        if (VTSessionCopyProperty(decoder, kVTDecompressionPropertyKey_UsingHardwareAcceleratedVideoDecoder,
                                  kCFAllocatorDefault, &property) == noErr && property)
            hardware = CFEqual(property, kCFBooleanTrue);
        if (property) CFRelease(property);
        VTDecompressionSessionInvalidate(decoder);
        CFRelease(decoder);
    }
    const unsigned decoded = atomic_load_explicit(&counts.pictures, memory_order_relaxed);
    const unsigned errors = atomic_load_explicit(&counts.errors, memory_order_relaxed);
    const uint64_t first = atomic_load(&counts.first_ns), last = atomic_load(&counts.last_ns);
    const unsigned fmt = atomic_load(&counts.format);
    if (decoded > 1 && last > first)
        printf("output=%c%c%c%c callback_fps=%.2f\n", fmt >> 24, (fmt >> 16) & 255,
               (fmt >> 8) & 255, fmt & 255, (decoded - 1) * 1e9 / (last - first));
    bool boardOK=!requireBoard;
    if (requireBoard) {
        const bool idle=idle_snapshot(&after,false);
        const unsigned required=vp9 ? (requested==kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ? 31u : 15u) : hevc ? 7u : 1u;
        const bool ok=hardware && idle && (after.mask & required)==required &&
                      gk_stats_match(&before,&after,accepted,hevc);
        printf("gaokun=%u mask=%x in=%u out=%u pic=%u sessions=%u maps=%u bytes=%llu\n",
            (unsigned)ok,after.mask,after.in-before.in,after.out-before.out,after.pic-before.pic,
            after.closed-before.closed,after.maps,after.bytes);
        boardOK=ok;
    }
    printf("hardware=%d submitted=%u input_frames=%u decoded=%u callback_errors=%u status=%d\n",
           hardware, submitted, accepted, decoded, errors, status);
    for (unsigned i=0;i<accepted && !errors;++i) {
        if (!atomic_load(&frames[i].returned)) return 1;
        printf("frame=%u time=%lld/%d hash=",i,(long long)frames[i].pts.value,frames[i].pts.timescale);
        for (unsigned j=0;j<CC_SHA256_DIGEST_LENGTH;++j) printf("%02x",frames[i].hash[j]);
        putchar('\n');
    }
    return boardOK && hardware && status == noErr && reader.status == AVAssetReaderStatusCompleted &&
           accepted > 0 && decoded == accepted && errors == 0 ? 0 : 1;
}

int main(int argc, char **argv)
{
    bool ten=false,requireBoard=false;
    int index=1;
    while (index<argc && argv[index][0]=='-') {
        if (!strcmp(argv[index],"--p010") && !ten) ten=true;
        else if (!strcmp(argv[index],"--gaokun") && !requireBoard) requireBoard=true;
        else return 2;
        ++index;
    }
    if (argc!=index+1) {
        fputs("Usage: gaokun-vt-check [--gaokun] [--p010] SHORT_CLIP\n",stderr);
        return 2;
    }
    requested=ten ? kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange :
                    kCVPixelFormatType_420YpCbCr8BiPlanarVideoRange;
    @autoreleasepool {
        NSString *path=[NSString stringWithUTF8String:argv[index]];
        return path ? verify_clip(path,requireBoard) : 2;
    }
}
