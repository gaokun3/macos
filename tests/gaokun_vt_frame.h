// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#import <AVFoundation/AVFoundation.h>
#import <CommonCrypto/CommonDigest.h>
#import <VideoToolbox/VideoToolbox.h>
#include <dispatch/dispatch.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <sys/sysctl.h>
#include <unistd.h>
#include "gaokun_vt_evidence.h"
#include <time.h>
#include <string.h>

enum { kLimit=2048 };
struct Frame {
    CMTime pts;
    atomic_bool returned;
    unsigned char hash[CC_SHA256_DIGEST_LENGTH];
};
static struct Frame frames[kLimit];
static OSType requested;

static bool digest_picture(CVPixelBufferRef b, struct Frame *f)
{
    if (CVPixelBufferGetPixelFormatType(b)!=requested || CVPixelBufferGetPlaneCount(b)!=2)
        return false;
    const size_t width=CVPixelBufferGetWidth(b), height=CVPixelBufferGetHeight(b);
    if (!width || !height || (width|height)&1 || width>8192 || height>8192 ||
        CVPixelBufferLockBaseAddress(b,kCVPixelBufferLock_ReadOnly)!=kCVReturnSuccess) return false;
    bool ok=true;
    const size_t row=width*(requested==kCVPixelFormatType_420YpCbCr10BiPlanarVideoRange ? 2 : 1);
    CC_SHA256_CTX digest;
    CC_SHA256_Init(&digest);
    for (unsigned plane=0;plane<2;plane++) {
        const unsigned char *bytes=CVPixelBufferGetBaseAddressOfPlane(b,plane);
        const size_t stride=CVPixelBufferGetBytesPerRowOfPlane(b,plane);
        if (!bytes || stride<row || CVPixelBufferGetHeightOfPlane(b,plane)<(height>>plane)) {
            ok=false;
            break;
        }
        for (size_t i=0;i<(height>>plane);++i)
            CC_SHA256_Update(&digest,bytes+i*stride,(CC_LONG)row);
    }
    CC_SHA256_Final(f->hash,&digest);
    CVPixelBufferUnlockBaseAddress(b,kCVPixelBufferLock_ReadOnly);
    return ok;
}

static bool idle_snapshot(struct GkVtStats *s, bool before) {
    for (unsigned i=0;i<80;++i) {
        char text[512]={0};
        size_t n=sizeof(text);
        if (sysctlbyname("kern.gaokun_vt_info",text,&n,NULL,0) || !n || n>sizeof(text) ||
            text[n-1] || !gk_stats_parse(text,s) || !s->up || s->fault) return false;
        if (s->result) {
            if (!before || !gk_stats_can_start(s)) return false;
            if (i>=10) return true; // let the one-second thermal backoff expire
        }
        if (gk_stats_idle(s)) return true;
        usleep(100000);
    }
    return false;
}
