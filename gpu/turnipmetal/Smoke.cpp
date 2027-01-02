// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "Image.h"
#include "kernel.h"
#include "Profile.h"
#include <cstdio>
#include <cstring>
#include <cstdlib>

namespace kernel {bool shutdown();}
int main() {
    setbuf(stdout,nullptr);
    io_service_t service=0;
#ifndef GKTM_HOST
    service=IOServiceGetMatchingService(kIOMainPortDefault,IOServiceMatching("AGXAccelerator"));
    if (!service) return 2;
#endif
    auto *d=adreno::open(service);
#ifndef GKTM_HOST
    IOObjectRelease(service);
#endif
    if (!d) {std::fprintf(stderr,"Turnip device initialization failed\n");return 3;}
    VkPhysicalDeviceProperties props{};
    vkGetPhysicalDeviceProperties(d->physical,&props);
    std::printf("TurnipMetal device=%s chip=%x gmem=%u\n",props.deviceName,kernel::info().chip_id,kernel::info().gmem_bytes);
    adreno::Allocation buf{};
    constexpr unsigned length=256*1024;
    if (!adreno::allocate(d,length,256,adreno::Storage::Shared,&buf) || !buf.contents || !buf.address) return 4;
    auto *bytes=static_cast<volatile uint8_t*>(buf.contents);
    for (unsigned i=0;i<length;i++) bytes[i]=uint8_t((i*43u)^(i>>8));
    for (unsigned i=0;i<length;i++) if(bytes[i]!=uint8_t((i*43u)^(i>>8))) return 5;
    std::puts("PASS TurnipMetal shared allocation + CPU readback, no GPU submission");
    auto *q=adreno::makeQueue(d);
    if (!q) return 6;
#if defined(GKTM_HOST) || defined(GKTM_SUBMIT)
    VkCommandBuffer cmd=adreno::begin(d,VK_COMMAND_BUFFER_LEVEL_PRIMARY,nullptr);
    if (!cmd) return 7;
    constexpr unsigned offset=4096;
#ifdef GKTM_IMAGE
    gktm::Image picture;
    constexpr unsigned written=gktm::Image::width*gktm::Image::height*4;
    static_assert(written+2*offset<=length);
    if (!picture.record(d,cmd,buf.address+offset)) return 12;
#else
    constexpr unsigned written=length-offset*2;
    constexpr uint32_t marker=0x39b2a561;
    // Leave a guard on each end. This test only exercises Turnip's transfer path.
    adreno::fill(cmd,{buf.address+offset,written},marker);
#endif
    if (vkEndCommandBuffer(cmd)!=VK_SUCCESS) return 8;
    const auto value=adreno::submit(d,q,{&cmd,1},{},{},{});
    if (!value || adreno::completed(q)!=value || adreno::newestFault(q)) return 9;
    for (unsigned i=0;i<length;++i) {
        const bool guard=i<offset || i>=offset+written;
#ifdef GKTM_IMAGE
        const uint32_t marker=guard?0:gktm::Image::expected((i-offset)/4);
#endif
        const uint8_t expected=guard?uint8_t((i*43u)^(i>>8)):uint8_t(marker>>(8*(i%4)));
        if (bytes[i]!=expected) {
            std::fprintf(stderr,"Readback mismatch at %u expected %u got %u\n",i,expected,bytes[i]);
            return 11;
        }
    }
    adreno::recycle(d,cmd);
#ifdef GKTM_IMAGE
    picture.release(d);
    std::puts("PASS offscreen 128x96 RGBA8 render + rectangle + 12288 pixels + guards");
#else
    std::puts("PASS GPU fill + CPU readback + both guards");
#endif
#endif
    adreno::freeQueue(d,q);
    adreno::free(d,buf);
    if (!kernel::shutdown()) return 10;
    std::puts("PASS queue lifecycle and teardown");
    return 0;
}
