// SPDX-License-Identifier: BSD-2-Clause-Patent
// NativeMetal AIR -> A690 IR3 at build time. The framebuffer is never a BO.
// Reuse Adreno650's v2 fixed submit ABI and its non-coherent import path.
#include "GaokunNativeRotate.h"
#include "GaokunRotateCommands.h"
#include <new>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

namespace gaokun::rotate {
namespace {
struct Surface {
    uintptr_t start;
    size_t size, pitch;
    bool read(IOSurfaceRef s, uint32_t w, uint32_t h, uint32_t bpp) {
        start=uintptr_t(IOSurfaceGetBaseAddress(s));
        size=IOSurfaceGetAllocSize(s);
        pitch=IOSurfaceGetBytesPerRow(s);
        return IOSurfaceGetWidth(s)==w && IOSurfaceGetHeight(s)==h &&
               !IOSurfaceGetPlaneCount(s) && IOSurfaceGetBytesPerElement(s)==bpp &&
               start && size && !((size|start) % page) && start<=UINTPTR_MAX-size &&
               pitch>=w*bpp && !(pitch%bpp) && pitch<=size/h && size<=kA690MaxSsboBytes;
    }
};

bool window(const NativeAdrenoAbiDeviceInfo &d, uint64_t bytes) {
    // NativeAdrenoPublish.cpp::kClientWindows[0] is the live compositor.
    // Reject slot 0 and unscoped connections before importing any memory.
    return d.chip_id==0x06090000 && d.flags==NativeAdrenoDeviceClientIova &&
           !d.reserved && !(d.va_start & 4095) && d.va_start>=0x60000000 &&
           d.va_start<0x80000000 && d.va_size<=0x80000000-d.va_start && bytes<=d.va_size;
}

void hold(IOSurfaceRef s) { CFRetain(s); IOSurfaceIncrementUseCount(s); }
void drop(IOSurfaceRef s) { IOSurfaceDecrementUseCount(s); CFRelease(s); }

// NativeAdrenoPublish.cpp::externalMethod dispatches the v2 structures
// directly at table[selector-1]. Use only an existing authorized connection.
// No selector discovery, mailbox, additional open, or alternate path on denial.
IOReturn callMethod(void *cookie, uint32_t method, const void *input, size_t inBytes,
                    void *output, size_t outBytes) {
    size_t returned=outBytes;
    const auto rc=IOConnectCallStructMethod(io_connect_t(uintptr_t(cookie)),method,
        input,inBytes,output,outBytes ? &returned : nullptr);
    if (rc) return rc;
    return returned==outBytes ? kIOReturnSuccess : kIOReturnUnderrun;
}
} // namespace

bool NativePair::attachRenderer(io_service_t service, IOSurfaceRef src, IOSurfaceRef dst) {
    // AdrenoMetal bfb49d4 passes this service to deviceForPort. As in
    // tu_knl_darwin.cc, ask for the plugin connection. No selector probing,
    // alternate service, or change to the KMD's WindowServer-only policy.
    if (state_!=State::Empty || owned_ || !src || !dst || !MACH_PORT_VALID(service) ||
        !IOObjectConformsTo(service,"AGXAccelerator")) return false;
    io_connect_t channel=MACH_PORT_NULL;
    if (IOServiceOpen(service,mach_task_self(),0x4147u,&channel) ||
        !MACH_PORT_VALID(channel)) return false;
    if (attach(channel,src,dst)) { owned_=channel; return true; }
    // attach() may have pinned imports if the KMD refused a partial unwind.
    if (state_==State::Quarantined) owned_=channel;
    else IOServiceClose(channel);
    return false;
}

bool NativePair::attach(io_connect_t connection, IOSurfaceRef src, IOSurfaceRef dst) {
    if (!MACH_PORT_VALID(connection)) return false;
    return attach(NativeAdrenoTransport{reinterpret_cast<void *>(uintptr_t(connection)),
                                      callMethod},src,dst);
}

bool NativePair::attach(const NativeAdrenoTransport &io, IOSurfaceRef src, IOSurfaceRef dst) {
    if (state_!=State::Empty || getpagesize()!=page || !src || !dst ||
        IOSurfaceGetID(src)==IOSurfaceGetID(dst) || IOSurfaceGetPixelFormat(dst)!=bgra) return false;
    const bool half=IOSurfaceGetPixelFormat(src)==rgbHalf;
    if (!half && IOSurfaceGetPixelFormat(src)!=bgra) return false;
    const uint32_t scale=IOSurfaceGetWidth(src)==width ? 1 : 2;
    Surface a{}, b{};
    if (!a.read(src,width*scale,height*scale,half?8:4) || !b.read(dst,height,width,4) ||
        (a.start<b.start+b.size && b.start<a.start+a.size)) return false;
    if (client_.open(&io)) return false;
    auto fail=[this] { release(); return false; };
    NativeAdrenoAbiDeviceInfo d{};
    const auto &params=client_.info();
    const uint32_t scratch=2*page+(half?lutBytes:0);
    if (params.input_bits!=34 || params.output_bits!=36 ||
        params.flags!=NativeAdrenoParamsHostImport ||
        params.max_bo_bytes<a.size || params.max_bo_bytes<b.size ||
        params.max_bo_bytes<scratch || client_.deviceInfo(&d) ||
        !window(d,scratch+a.size+b.size)) return fail();
    void *allocation=nullptr;
    if (posix_memalign(&allocation,page,scratch)) return fail();
    storage_=allocation;
    memset(storage_,0,scratch);
    auto *mem=static_cast<uint8_t *>(storage_);
    if (half) {
        auto *codes=reinterpret_cast<uint32_t *>(mem+2*page);
        for (unsigned i=0;i<65536;++i) codes[i]=native_half::code(uint16_t(i),true);
    }
    hold(src); hold(dst);
    source_=src; output_=dst;
    base_=d.va_start;
    const uint64_t input=base_+scratch, output=input+a.size;
    Job j{half,scale,uint32_t(a.pitch),uint32_t(b.pitch),input,output,base_+2*page,
          base_+offsetof(Commands,code),base_+offsetof(Commands,table),base_+page};
    // Static frame geometry, program and descriptors. Only the final fence
    // payload changes on reuse (CP_EVENT_WRITE is the last packet).
    marker_=1;
    auto *cmd=new(storage_) Commands{};
    words_=encode(j,*cmd,marker_);
    if (!words_) return fail();
    auto pin=[&](unsigned i,uintptr_t addr,size_t size,uint64_t va,bool write) {
        const NativeAdrenoAbiBoImport request{addr,size};
        NativeAdrenoAbiBoAllocReply reply{};
        if (io.call(io.cookie,NativeAdrenoMethodBoImport,&request,sizeof(request),
                    &reply,sizeof(reply)) || !reply.handle) return false;
        handles_[i]=reply.handle;
        uint64_t mapped=0;
        return !client_.mapBo(reply.handle,va,write?3:1,0,2,&mapped) && mapped==va;
    };
    if (!pin(0,uintptr_t(mem),page,base_,false) ||
        !pin(1,uintptr_t(mem)+page,page,base_+page,true) ||
        !pin(2,a.start,a.size,input,false) || !pin(3,b.start,b.size,output,true) ||
        (half && !pin(4,uintptr_t(mem)+2*page,lutBytes,base_+2*page,false))) return fail();
    state_=State::Ready;
    return true;
}

bool NativePair::submit() {
    if (state_!=State::Ready) return false;
    auto &cmd=*static_cast<Commands *>(storage_);
    cmd.ib[words_-1]=marker_;
    *reinterpret_cast<volatile uint32_t *>(static_cast<uint8_t *>(storage_)+page)=0;
    const NativeAdrenoAbiSubmitBuffer ib{handles_[0],base_,uint64_t(words_)*4};
    uint64_t fence=0;
    state_=State::InFlight;
    // Method 5 retains the IB. Keep every other import pinned explicitly.
    if (client_.submit(&ib,1,0,0,&fence) || !fence || fence>UINT32_MAX || fence==fence_)
        return quarantine();
    fence_=uint32_t(fence);
    return true;
}

bool NativePair::retire() {
    if (state_!=State::InFlight) return false;
    // KMD acquireImported runs on successful retirement. Never read from
    // device-owned pages after a timeout or an uncertain doorbell.
    if (client_.waitFence(fence_,200000000)) return quarantine();
    const auto *done=static_cast<const uint8_t *>(storage_)+page;
    if (*reinterpret_cast<const volatile uint32_t *>(done)!=marker_) return quarantine();
    if (!++marker_) ++marker_;
    state_=State::Ready;
    return true;
}

bool NativePair::copyFrame(uint32_t *bad) {
    if (bad) *bad=UINT32_MAX; // unmeasured, including a changing producer
    if (state_!=State::Ready) return false;
    const uint32_t before=IOSurfaceGetSeed(source_);
    if (!submit() || !retire() || IOSurfaceGetSeed(source_)!=before) return false;
    if (!bad) return true;
    // Follow AdrenoMetal's post-fence scanout comparison, with Gaokun3's
    // portrait layout. Never log the input or output pixels. No CPU copy.
    constexpr uint32_t ro=kIOSurfaceLockReadOnly;
    if (IOSurfaceLock(source_,ro,nullptr)) return false;
    if (IOSurfaceLock(output_,ro,nullptr)) {
        IOSurfaceUnlock(source_,ro,nullptr);
        return false;
    }
    const bool half=IOSurfaceGetPixelFormat(source_)==rgbHalf;
    const unsigned scale=IOSurfaceGetWidth(source_)==width?1:2;
    const auto *in=static_cast<const uint32_t *>(IOSurfaceGetBaseAddress(source_));
    const auto *out=static_cast<const uint32_t *>(IOSurfaceGetBaseAddress(output_));
    const size_t ss=IOSurfaceGetBytesPerRow(source_)/4, ds=IOSurfaceGetBytesPerRow(output_)/4;
    uint32_t mismatches=0;
    for (unsigned y=0;y<height;++y) {
        const auto *row=in+size_t(y)*scale*ss;
        for (unsigned x=0;x<width;++x) {
            const auto *p=row+x*scale*(half?2u:1u);
            uint32_t rgb=p[0];
            if (half) {
                const auto channel=[](uint32_t bits) {
                    return uint32_t(native_half::code(uint16_t(bits),true));
                };
                rgb=channel(p[0])<<16 | channel(p[0]>>16)<<8 | channel(p[1]);
            }
            mismatches+=out[x*ds+height-1-y]!=(0xff000000u|rgb);
        }
    }
    const auto outStatus=IOSurfaceUnlock(output_,ro,nullptr);
    const auto srcStatus=IOSurfaceUnlock(source_,ro,nullptr);
    if (outStatus || srcStatus || IOSurfaceGetSeed(source_)!=before) return false;
    *bad=mismatches;
    return !mismatches;
}

bool NativePair::release() {
    for (auto &handle:handles_) if (handle) {
        if (client_.freeBo(handle)) return quarantine();
        handle=0;
    }
    if (client_.close()) return quarantine();
    if (owned_ && IOServiceClose(owned_)) return quarantine();
    owned_=MACH_PORT_NULL;
    if (output_) drop(output_);
    if (source_) drop(source_);
    free(storage_);
    storage_=nullptr;
    source_=output_=nullptr;
    state_=State::Empty;
    fence_=marker_=words_=0;
    return true;
}
bool NativePair::detach() { return state_==State::Ready && release(); }

} // namespace gaokun::rotate
