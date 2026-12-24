// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real host IOSurfaces and Adreno650 client, capture ABI transactions only.
// No IOKit connection or GPU execution. Marker injection tests retirement.
#import <Foundation/Foundation.h>
#include <cassert>
#include <initializer_list>
#include <cstdio>
#define GK_ROTATE_COMPARE
#include "display/GaokunNativeRotate.cpp"

namespace gaokun::rotate {
using Coord=uint32_t __attribute__((ext_vector_type(2)));
extern "C" void gaokun_rotate_half(const uint32_t *,uint32_t *,const uint32_t *,const uint32_t *,Coord);
extern "C" void gaokun_rotate_bgra(const uint32_t *,uint32_t *,const uint32_t *,Coord);
static IOSurfaceRef surface(unsigned w,unsigned h,unsigned bpp,unsigned fmt,unsigned pad=0) {
    NSDictionary *spec = @{
        (__bridge NSString *)kIOSurfaceWidth: @(w),
        (__bridge NSString *)kIOSurfaceHeight: @(h),
        (__bridge NSString *)kIOSurfaceBytesPerRow: @(w*bpp+pad),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(bpp),
        (__bridge NSString *)kIOSurfacePixelFormat: @(fmt)
    };
    IOSurfaceRef s=IOSurfaceCreate((__bridge CFDictionaryRef)spec);
    assert(s && IOSurfaceGetBytesPerRow(s)==w*bpp+pad);
    return s;
}

static void differential() {
    for (bool half : {false,true}) for (unsigned scale : {1,2}) {
        Commands c{};
        Job j{half,scale,width*scale*(half ? 8u : 4u),height*4,
              0x30000000,0x40000000,0x50000000,0x20000000,0x20004000,0x20008000};
        auto n=encode(j,c,1);
        auto same=[&](const auto &words) {
            assert(n && sizeof(words)==n*4 && !memcmp(words,c.ib,n*4));
        };
        if (half) { if (scale==1) same(goldenHalf1); else same(goldenHalf2); }
        else { if (scale==1) same(goldenBgra1); else same(goldenBgra2); }
        assert(!encode(j,c,0));
        j.srcPitch+=128;
        j.dstPitch+=128;
        assert(encode(j,c,77)==n && verifyA690ComputeStream(c.ib,n).fenceValue==77);
        assert(c.table[1]==j.srcPitch/4*height*scale);
        assert(c.table[17]==j.dstPitch/4*width);
        j.srcPitch-=132;
        assert(!encode(j,c,1));
        j.srcPitch=UINT32_MAX-7;
        assert(!encode(j,c,1));
    }
}

struct Capture {
    bool evaluate=false, corrupt=false;
    IOSurfaceRef changed=nullptr;
    unsigned imports=0, frees=0, submits=0, waits=0, failMap=0;
    enum Fault { None, Timeout, Stale, SubmitError, ZeroFence, DuplicateFence, TooWide };
    Fault fault=None;
    NativeAdrenoAbiDeviceInfo device{0x06090000,0x400000,0,0x1fffffffff000ULL,
        0x60000000,0x0aaa9000,16,6,1,4,NativeAdrenoDeviceClientIova,0};
    NativeAdrenoAbiBoImport bo[5]{};
    uint64_t address[5]{};
    unsigned marker=0;
    static IOReturn call(void *cookie,uint32_t method,const void *input,size_t is,void *output,size_t os) {
        auto &c=*static_cast<Capture *>(cookie);
        auto reply=[&](auto value) { assert(os==sizeof(value)); memcpy(output,&value,os); };
        switch (method) {
        case NativeAdrenoMethodQuery:
            assert(!is);
            reply(NativeAdrenoAbiParams{2,34,36,1,1u<<28});
            break;
        case NativeAdrenoMethodGetDeviceInfo:
            assert(!is);
            reply(c.device);
            break;
        case NativeAdrenoMethodBoImport: {
            assert(is==sizeof(c.bo[0]) && c.imports<5);
            auto &b=c.bo[c.imports++];
            memcpy(&b,input,is);
            assert(b.bytes && !((b.address|b.bytes)&(page-1)));
            reply(NativeAdrenoAbiBoAllocReply{c.imports});
            break;
        }
        case NativeAdrenoMethodBoMap: {
            assert(is==sizeof(NativeAdrenoAbiBoMap));
            auto &b=*static_cast<const NativeAdrenoAbiBoMap *>(input);
            assert(b.handle==c.imports && b.shareability==2 && !b.writeback);
            assert(b.permissions==((b.handle==2 || b.handle==4)?3u:1u));
            assert(b.iova>=c.device.va_start && b.iova+c.bo[b.handle-1].bytes<=c.device.va_start+c.device.va_size);
            for (unsigned i=0;i<b.handle-1;++i)
                assert(b.iova>=c.address[i]+c.bo[i].bytes || c.address[i]>=b.iova+c.bo[b.handle-1].bytes);
            if (c.failMap==b.handle) return kIOReturnError;
            c.address[b.handle-1]=b.iova;
            reply(NativeAdrenoAbiBoMapReply{b.iova});
            break;
        }
        case NativeAdrenoMethodSubmit: {
            assert(is==sizeof(NativeAdrenoAbiSubmit));
            auto &r=*static_cast<const NativeAdrenoAbiSubmit *>(input);
            assert(r.buffer_count==1 && !r.queue && !r.wait_fence && !r.reserved);
            auto &b=r.buffers[0];
            assert(b.handle==1 && b.iova==c.address[0] && b.bytes==130*4);
            auto &cmd=*reinterpret_cast<const Commands *>(c.bo[0].address);
            auto v=verifyA690ComputeStream(cmd.ib,b.bytes/4);
            assert(v.error==TargetError::Ok && v.fenceIova==c.address[1] && v.fenceValue==c.marker+1);
            assert(v.numUavs==c.imports-2);
            for(unsigned i=0;i<v.numUavs;++i) {
                auto desc=cmd.table+16*i;
                assert(desc[4]==c.address[2+i] && !desc[5]);
            }
            c.marker=v.fenceValue;
            const uint64_t next=100+(++c.submits);
            if (c.fault==SubmitError) return kIOReturnError;
            reply(NativeAdrenoAbiSubmitReply{c.fault==ZeroFence ? 0 :
                c.fault==DuplicateFence ? next-1 :
                c.fault==TooWide ? (uint64_t(1)<<32)+next : next});
            break;
        }
        case NativeAdrenoMethodWaitFence: {
            assert(is==sizeof(NativeAdrenoAbiWaitFence) && !os);
            auto &w=*static_cast<const NativeAdrenoAbiWaitFence *>(input);
            assert(w.fence==100+c.submits && w.timeout_ns==200000000);
            ++c.waits;
            if (c.fault==Timeout) return kIOReturnTimeout;
            if (c.evaluate) {
                auto *cmd=reinterpret_cast<const Commands *>(c.bo[0].address);
                auto *src=reinterpret_cast<const uint32_t *>(c.bo[2].address);
                auto *dst=reinterpret_cast<uint32_t *>(c.bo[3].address);
                auto *lut=reinterpret_cast<const uint32_t *>(c.bo[4].address);
                alignas(16) uint32_t params[4]{};
                unsigned uploads=0;
                for (unsigned i=0;i+36<=130;++i) {
                    if (cmd->ib[i]!=pm4Type7Header(kCpLoadState6Frag,35)) continue;
                    memcpy(params,cmd->ib+i+4,sizeof(params));
                    ++uploads;
                }
                assert(uploads==1 && params[0]==height && (params[1]==1 || params[1]==2));
                for (unsigned y=0;y<width;++y)
                    for (unsigned x=0;x<height;++x)
                        if (lut) gaokun_rotate_half(src,dst,lut,params,Coord{x,y});
                        else gaokun_rotate_bgra(src,dst,params,Coord{x,y});
                if (c.corrupt) dst[(width-1)*params[3]+height-1]^=1;
            }
            if (c.changed) {
                assert(!IOSurfaceLock(c.changed,0,nullptr));
                assert(!IOSurfaceUnlock(c.changed,0,nullptr));
            }
            *reinterpret_cast<uint32_t *>(c.bo[1].address)=c.fault==Stale ? c.marker-1 : c.marker;
            break;
        }
        case NativeAdrenoMethodBoFree:
            assert(is==sizeof(NativeAdrenoAbiBoFree) && !os);
            ++c.frees;
            break;
        default: assert(false);
        }
        return kIOReturnSuccess;
    }
};

static void frames(bool half,unsigned scale) {
    auto src=surface(width*scale,height*scale,half?8:4,half?rgbHalf:bgra,128);
    auto dst=surface(height,width,4,bgra,128);
    assert(!IOSurfaceLock(src,0,nullptr));
    auto *p=static_cast<uint32_t *>(IOSurfaceGetBaseAddress(src));
    for (size_t i=0;i<IOSurfaceGetAllocSize(src)/4;++i) p[i]=uint32_t(i)*0x9e3779b1u;
    assert(!IOSurfaceUnlock(src,0,nullptr));
    Capture c;
    NativePair pair;
    assert(!pair.attachRenderer(MACH_PORT_NULL,src,dst));
    assert(pair.attach(NativeAdrenoTransport{&c,Capture::call},src,dst));
    c.evaluate=true;
    uint32_t bad=0;
    assert(pair.copyFrame(&bad) && bad==0);
    c.corrupt=true;
    assert(!pair.copyFrame(&bad) && bad==1);
    c.evaluate=false;
    c.changed=src;
    assert(!pair.copyFrame(&bad) && bad==UINT32_MAX);
    assert(pair.detach() && c.imports==c.frees);
    CFRelease(src); CFRelease(dst);
}

static void exercise(bool half, unsigned scale, unsigned failMap, Capture::Fault fault=Capture::None) {
    IOSurfaceRef src=surface(width*scale,height*scale,half?8:4,half?rgbHalf:bgra,128);
    IOSurfaceRef dst=surface(height,width,4,bgra,128);
    Capture c;
    c.failMap=failMap;
    NativeAdrenoTransport io{&c,Capture::call};
    NativePair pair;
    using State=NativePair::State;
    assert(!pair.attach(MACH_PORT_NULL,src,dst) && !pair.attach(MACH_PORT_DEAD,src,dst));
    assert(!pair.attach(io,src,src) && !pair.retire() && !pair.submit());
    c.device.chip_id=0x43050a01;
    assert(!pair.attach(io,src,dst) && !c.imports);
    c.device.chip_id=0x06090000;
    auto size=c.device.va_size;
    const auto start=c.device.va_start;
    c.device.va_start=0x20000000;
    c.device.va_size=0x40000000;
    assert(!pair.attach(io,src,dst) && !c.imports);
    c.device.va_start=start;
    c.device.va_size=page;
    assert(!pair.attach(io,src,dst) && !c.imports);
    c.device.va_size=size;
    if (failMap) {
        assert(!pair.attach(io,src,dst) && pair.state()==State::Empty);
        assert(c.imports==failMap && c.frees==c.imports && !c.submits);
    } else {
        assert(pair.attach(io,src,dst) && pair.state()==State::Ready && c.imports==(half?5u:4u));
        assert(c.bo[2].address==uintptr_t(IOSurfaceGetBaseAddress(src)));
        assert(c.bo[3].address==uintptr_t(IOSurfaceGetBaseAddress(dst)));
        assert(pair.submit() && !pair.submit() && !pair.detach() && pair.fence()==101);
        assert(pair.retire() && pair.state()==State::Ready && !pair.retire());
        c.fault=fault;
        bool submitted=fault==Capture::None || fault==Capture::Stale || fault==Capture::Timeout;
        assert(pair.submit()==submitted);
        if (submitted) assert(pair.fence()==102);
        if (!fault) {
            assert(pair.retire() && pair.detach() && c.frees==c.imports);
        } else {
            assert(!pair.retire() && pair.state()==State::Quarantined);
            assert(!pair.submit() && !pair.retire() && !pair.detach() && !c.frees);
            // The capture transport has no DMA. Simulate final device teardown.
            drop(src); drop(dst);
            free(reinterpret_cast<void *>(c.bo[0].address));
        }
        assert(c.waits==(submitted?2u:1u) && c.submits==2);
    }
    CFRelease(src); CFRelease(dst);
}
} // namespace

int main() {
    using namespace gaokun::rotate;
    @autoreleasepool {
        differential();
        for (bool half : {false,true}) for (unsigned scale : {1,2}) frames(half,scale);
        for (bool half : {false,true}) for (unsigned scale : {1,2}) exercise(half,scale,0);
        for (unsigned i=1;i<=5;++i) exercise(true,1,i);
        for (auto fault : {Capture::Timeout, Capture::Stale, Capture::SubmitError,
                           Capture::ZeroFence, Capture::DuplicateFence, Capture::TooWide})
            exercise(false,1,0,fault);
    }
    puts("PASS host IOSurface + Adreno650 ABI capture: 4 AIR matches, full frames, corrupted pixels, producer changes, 5 map rollbacks, 6 quarantines. No GPU.");
}
