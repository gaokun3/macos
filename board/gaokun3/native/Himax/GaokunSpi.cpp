// SPDX-License-Identifier: GPL-2.0-only
// First, non-DMA SPI transport for Gaokun3. Pin assignment and timing
// follow EwokOS himaxd and the gaokun3-dev 7.4 panel device tree.
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <mach/mach_time.h>
#include <kern/clock.h>
#include "GaokunSpi.h"
#include "GaokunSpiRetry.h"
#include "GaokunTouchStats.h"
extern "C" {
#include "himax_protocol.h"
}

namespace gaokun {
namespace {
constexpr unsigned miso=154,mosi=155,clk=156,cs=157,mode=174,irq=175,rst=99;
constexpr unsigned pins[]={cs,clk,mosi,miso,irq,mode,rst};
constexpr uint64_t tlmm=0xf100000;
constexpr size_t extent=0xc0000;
constexpr unsigned out=1U<<9, drive=7u<<6, mux=15u<<2;
constexpr unsigned mask=out|drive|mux|3;
static_assert(HIMAX_STREAM_BYTES==5132);
struct Spi {
    IOMemoryMap *map;
    volatile uint32_t *regs;
    uint32_t ctl[7],latch[7];
    bool claimed;
    himax_dev_t dev;
    void *solver;
    uint16_t wire[HIMAX_STREAM_BYTES/2];
    volatile uint32_t &at(unsigned pin,unsigned word) {return regs[pin*1024+word];}
    void level(unsigned pin,bool high){at(pin,1)=high?2u:0u;}
    bool configure(unsigned pin,unsigned pull,bool output,bool high) {
        const unsigned want=(at(pin,0)&~mask)|pull|(output?out:0u);
        if(output)level(pin,high);
        at(pin,0)=want;
        __asm__ volatile("dsb sy":::"memory");
        return (at(pin,0)&mask)==(want&mask);
    }
    bool claim() {
        auto *mem=IODeviceMemory::withRange(tlmm,extent);
        if(!mem)return false;
        map=mem->map(kIOMapAnywhere|kIOMapInhibitCache);
        mem->release();
        if(!map || map->getPhysicalAddress()!=tlmm || map->getLength()!=extent || !map->getVirtualAddress())return false;
        regs=reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress());
        for(unsigned i=0;i<7;++i) {
            unsigned pin=pins[i];
            ctl[i]=at(pin,0);latch[i]=at(pin,1)&2;
            unsigned function=(ctl[i]&mux)>>2;
            if(ctl[i]==~0u || (function && !(pin>=miso && pin<=cs && function==1)))return false;
        }
        claimed=true;
        // The firmware samples GPIO174 at reset. Never switch mode with CS asserted.
        return configure(cs,1,true,true) && configure(clk,1,true,true) &&
            configure(mosi,1,true,true) && configure(miso,1,false,false) &&
            configure(irq,3,false,false) && configure(rst,0,true,true) && configure(mode,0,true,false);
    }
    static void reset(void *ctx,bool asserted) {
        static_cast<Spi *>(ctx)->level(rst,!asserted);
        __asm__ volatile("dsb sy":::"memory");
    }
    static void delay(void *,unsigned us) {
        if(us>=1000)IOSleep(us/1000);
        if(us%1000)IODelay(us%1000);
    }
    static int transfer(void *ctx,const uint8_t *tx,uint8_t *rx,size_t len) {
        auto &s=*static_cast<Spi *>(ctx);
        if(!s.claimed || !tx || !len || len>HIMAX_XFER_MAX)return -1;
        // CPOL=1, CPHA=1, MSB first. Single CS window. Never mask IRQs
        // or disable preemption across the 41k clock edges of a scan.
        auto &clock=s.at(clk,1);auto &data=s.at(mosi,1);auto &input=s.at(miso,1);
        unsigned prior=~0u;
        s.level(cs,false);
        for(size_t i=0;i<len;++i) {
            uint8_t byte=0;
            for(unsigned bit=128;bit;bit>>=1) {
                unsigned desired=tx[i]&bit?2u:0u;
                if(prior!=desired){data=desired;prior=desired;}
                clock=0;clock=2;
                if(rx && (input&1))byte|=uint8_t(bit);
            }
            if(rx)rx[i]=byte;
        }
        s.level(cs,true);
        __asm__ volatile("dsb sy":::"memory");
        return 0;
    }
    void restore() {
        if(!claimed)return;
        level(cs,true);level(rst,false);IOSleep(20);
        // Return the original pinmux before releasing reset to the previous bus.
        for(unsigned i=0;i<6;++i) {
            at(pins[i],1)=latch[i];at(pins[i],0)=ctl[i];
        }
        __asm__ volatile("dsb sy":::"memory");
        level(rst,true);IOSleep(200);
        at(rst,1)=latch[6];at(rst,0)=ctl[6];
        __asm__ volatile("dsb sy":::"memory");
        claimed=false;
    }
};
Spi bus{};
int readAndDecodeOnce(GkContact contacts[10], uint16_t hdr[2]) {
    const uint64_t start=mach_absolute_time();
    int rc=himax_read_frame(&bus.dev,reinterpret_cast<uint8_t *>(bus.wire));
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time()-start,&ns);
    GaokunTouchStats::set(gTouch.rawUs,unsigned(ns/1000));
    if(rc){GaokunTouchStats::bump(gTouch.ioErrors);return -10;}
    if(hdr){hdr[0]=bus.wire[0];hdr[1]=bus.wire[1];}
    return gk_hx_decode(bus.solver,bus.wire,sizeof(bus.wire),contacts);
}
}
void closeSpi() {
    bus.restore();
    if(bus.solver)IOFreeData(bus.solver,gk_hx_state_size());
    bus.solver=nullptr;
    OSSafeReleaseNULL(bus.map);
    bus.regs=nullptr;
}
int sampleSpiFirst(GkContact contacts[10], uint16_t hdr[2]) {
    if(!bus.solver || !bus.claimed)return -1;
    if(hdr){hdr[0]=0;hdr[1]=0;}
    SpiRetryOutcome outcome=kSpiBadFrame;
    // Polled SPI reads can catch an in-flight event-stack update (hdr != 0xa55a
    // or bad checksum). Retry up to 8 times before giving up on the SPI handoff.
    const int rc=sampleSpiWithRetry(
        8,10,
        [&]{return readAndDecodeOnce(contacts,hdr);},
        [](unsigned ms){IOSleep(ms);},
        outcome);
    if(outcome==kSpiOk)GaokunTouchStats::bump(gTouch.rawOk);
    else if(outcome==kSpiFwReset)GaokunTouchStats::bump(gTouch.fwReset);
    else if(outcome==kSpiBadFrame)GaokunTouchStats::bump(gTouch.checksum);
    return rc;
}
int sampleSpi(GkContact contacts[10]) {
    if(!bus.solver || !bus.claimed)return -1;
    SpiRetryOutcome outcome=kSpiBadFrame;
    const int rc=sampleSpiWithRetry(
        5,4,
        [&]{return readAndDecodeOnce(contacts,nullptr);},
        [](unsigned ms){IOSleep(ms);},
        outcome);
    if(outcome==kSpiOk)GaokunTouchStats::bump(gTouch.rawOk);
    else if(outcome==kSpiFwReset)GaokunTouchStats::bump(gTouch.fwReset);
    else if(outcome==kSpiBadFrame)GaokunTouchStats::bump(gTouch.checksum);
    return rc;
}
bool openSpi() {
    if(bus.map)return false;
    bus.solver=IOMallocData(gk_hx_state_size());
    if(!bus.solver || !bus.claim()) {
        IOLog("GK3Touch: SPI pins unavailable\n");
        closeSpi();return false;
    }
    gk_hx_begin(bus.solver);
    bus.dev={};
    bus.dev.bus={Spi::transfer,&bus};
    bus.dev.reset=Spi::reset;bus.dev.delay_us=Spi::delay;bus.dev.hw_ctx=&bus;
    int rc=himax_probe(&bus.dev);
    IOLog("GK3Touch: SPI probe=%d chip=%x stage=%s\n",rc,bus.dev.ic_id,bus.dev.stage?bus.dev.stage:"unknown");
    if(rc || bus.dev.ic_id!=HIMAX_IC_ID){closeSpi();return false;}
    // Allow HX83121A to complete its first raw-out scan after RAW_OUT_SEL (0xf6).
    IOSleep(25);
    GaokunTouchStats::set(gTouch.bus,2);
    return true;
}
} // namespace gaokun
