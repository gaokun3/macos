// SPDX-License-Identifier: GPL-2.0-only
// First, non-DMA SPI transport for Gaokun3. Pin assignment and timing
// follow EwokOS himaxd and the gaokun3-dev 7.4 panel device tree.
#include "../GaokunBootArgs.h"
#include <IOKit/IOLib.h>
#include <IOKit/IODeviceMemory.h>
#include <mach/mach_time.h>
#include <kern/clock.h>
#include <pexpert/pexpert.h>
#include "GaokunSpi.h"
#include "GaokunSpiRetry.h"
#include "GaokunTouchStats.h"
#if GK3_MAIN
#include "../GaokunGeniSpi.h"
#include "GaokunGeniFrame.h"
#include "GaokunHimaxRate.h"
#endif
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

#if GK3_MAIN
// Strictly bounded MMIO window for QUP0 SE6 hardware GENI SPI FIFO/PIO mode.
// Never allows SE_DMA_* (0xc00..0xdfc) writes or enabling GSI events.
struct GeniMmioBus {
    IOMemoryMap *window=nullptr;
    uint32_t mappedBase=0, mappedLen=0;
    bool readOnly=true;
    void unmap() {
        OSSafeReleaseNULL(window);
        mappedBase=0;
        mappedLen=0;
    }
    bool map(uint32_t address,uint32_t length) {
        unmap();
        IODeviceMemory *mem=IODeviceMemory::withRange(address,length);
        window=mem?mem->map(kIOMapAnywhere | kIOMapInhibitCache):nullptr;
        if(mem)mem->release();
        if(!window || !window->getVirtualAddress() ||
           window->getPhysicalAddress()!=address || window->getLength()!=length) {
            unmap();
            return false;
        }
        mappedBase=address;
        mappedLen=length;
        return true;
    }
    uint32_t read(uint32_t offset) const {
        if(!window || (offset&3U) || offset+4U>mappedLen)return UINT32_MAX;
        const auto v=reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset/4U];
        __asm__ volatile("dsb ld":::"memory");
        return v;
    }
    void write(uint32_t offset,uint32_t value) {
        if(readOnly || !window || (offset&3U) || offset+4U>mappedLen)return;
        if(mappedBase==GaokunGeniSpi::kGccVotePage && offset!=GaokunGeniSpi::kGccAppsVoteOff)return;
        if(mappedBase==GaokunGeniSpi::kQup0Se6Base &&
           ((offset>=0xc00U && offset<0xe00U) ||
            (offset==GaokunGeniSpi::kSeGsiEventEn && value) ||
            (offset==GaokunGeniSpi::kGeniDmaModeEn && (value&1U)) ||
            offset==GaokunGeniSpi::kSeDmaDebug0))return;
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset/4U]=value;
        __asm__ volatile("dsb st":::"memory");
    }
    void delayUs(unsigned us) { IODelay(us); }
};
#endif

struct Spi {
    IOMemoryMap *map;
    volatile uint32_t *regs;
    uint32_t ctl[7],latch[7];
    bool claimed;
#if GK3_MAIN
    bool useGeni, chunked, singleScan, timedFilter, rawChanged;
    uint64_t lastContact;
    unsigned geniErrLogs;
    GeniMmioBus gcc, voteBus, wrapper, se;
    GaokunGeniSpi::Session geni;
    geni_frame::ScanMailbox mailbox;
#endif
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
    bool configureMux(unsigned pin,unsigned func,unsigned pull) {
        const unsigned want=(at(pin,0)&~mask)|pull|((func&0xfU)<<2);
        at(pin,0)=want;
        __asm__ volatile("dsb sy":::"memory");
        return (at(pin,0)&mask)==(want&mask);
    }
    bool configureGpioSpiPins() {
        // The firmware samples GPIO174 at reset. Never switch mode with CS asserted.
        return configure(cs,1,true,true) && configure(clk,1,true,true) &&
            configure(mosi,1,true,true) && configure(miso,1,false,false) &&
            configure(irq,3,false,false) && configure(rst,0,true,true) && configure(mode,0,true,false);
    }
    bool configureGeniSpiPins() {
        // pinctrl-sc8280xp.c: GPIO154..157 function=1 (qup6), drive=2mA (0).
        // GPIO175 is unbiased as in ts0_default and HakiOS.
        // Keep active-low CS (GPIO157) pulled up (3) to avoid transient assert during mux switch.
        return configureMux(miso,1,1) && configureMux(mosi,1,1) &&
            configureMux(clk,1,1) && configureMux(cs,1,3) &&
            configure(irq,0,false,false) && configure(rst,0,true,true) && configure(mode,0,true,false);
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
        return configureGpioSpiPins();
    }
#if GK3_MAIN
    void releaseGeni() {
        GaokunGeniSpi::releaseFifoSession(voteBus, geni);
        se.unmap();
        wrapper.unmap();
        voteBus.unmap();
        gcc.unmap();
        useGeni=false;
    }
    const char *tryEnableGeni() {
        gcc.readOnly=true;
        voteBus.readOnly=false;
        wrapper.readOnly=true;
        se.readOnly=false;
        geniErrLogs=0U;
        chunked=false;
        // 19.2 MHz BI_TCXO / 2 = 9.6 MHz SPI Mode 0 (CPOL=0, CPHA=0; zero GPLL0/RCG writes).
        const char *err=GaokunGeniSpi::acquireFifoSession(
            gcc, voteBus, wrapper, se, geni,
            0U, 0U, 9600000U, 19200000U);
        IOLog("GK3Touch: SE6 %s dmaMode=%x gsi=%x activity=%x rx=%u\n",
              err?err:"fifo",geni.info.dmaModeEn,geni.info.gsiBefore,
              geni.info.dmaDebug,geni.info.rxFifoDepth);
        if(err) {
            releaseGeni();
            return err;
        }
        if(!configureGeniSpiPins()) {
            releaseGeni();
            return "tlmm-mux";
        }
        useGeni=true;
        return nullptr;
    }
    int readTrunks() {
        static_assert(geni_frame::wireBytes == HIMAX_STREAM_BYTES);
        // Same auto-increment sequence as himax_protocol.c:set_burst_mode(true).
        static const uint8_t conti[]={HIMAX_SPI_FUNCTION_WRITE,HIMAX_AHB_ADDR_CONTI,HIMAX_AHB_CMD_CONTI};
        static const uint8_t incr[]={HIMAX_SPI_FUNCTION_WRITE,HIMAX_AHB_ADDR_INCR4,
            HIMAX_AHB_CMD_INCR4|HIMAX_AHB_CMD_INCR4_ADD4};
        static const uint8_t cmd[1024]={HIMAX_SPI_FUNCTION_READ,HIMAX_AHB_ADDR_EVENT_STACK,0};
        auto *bytes=reinterpret_cast<uint8_t *>(wire);
        if(transferGeni(this,conti,nullptr,sizeof(conti)) ||
           transferGeni(this,incr,nullptr,sizeof(incr)) ||
           !geni_frame::trunks(bytes,sizeof(wire),[&](uint8_t *dst,size_t size) {
               return !transferGeni(this,cmd,dst,size);
           }))return -10;
        return geni_frame::alignRecord(bytes,sizeof(wire))?0:-1;
    }
    static int transferGeni(void *ctx,const uint8_t *tx,uint8_t *rx,size_t len) {
        auto &s=*static_cast<Spi *>(ctx);
        if(!s.claimed || !s.useGeni || !tx || !len || len>HIMAX_XFER_MAX)return -1;
        GaokunGeniSpi::TransferStats st{};
        const char *err=GaokunGeniSpi::transferFifo(
            s.se, s.geni.info, tx, rx, len, /*keepCs=*/false, 50000U, st);
        if(err && s.geniErrLogs<8U) {
            ++s.geniErrLogs;
            IOLog("GK3Touch: GENI xfer err=%s len=%zu tx=%zu rx=%zu irq=%x st=%x polls=%u\n",
                  err,len,st.txBytes,st.rxBytes,st.lastIrq,st.lastStatus,st.polls);
        }
        return err ? -1 : 0;
    }
#endif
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
        if(!claimed) {
#if GK3_MAIN
            releaseGeni();
#endif
            return;
        }
#if GK3_MAIN
        if(useGeni && (se.read(GaokunGeniSpi::kGeniStatus) & GaokunGeniSpi::kStatusMActive)) {
            GaokunGeniSpi::cancelCommand(se, 64U);
        }
#endif
        level(rst,false);IOSleep(20);
        // Return the original pinmux (including GPIO174 MODE) before releasing GENI clocks or reset.
        for(unsigned i=0;i<6;++i) {
            at(pins[i],1)=latch[i];at(pins[i],0)=ctl[i];
        }
        __asm__ volatile("dsb sy":::"memory");
#if GK3_MAIN
        releaseGeni();
#endif
        level(rst,true);IOSleep(200);
        at(rst,1)=latch[6];at(rst,0)=ctl[6];
        __asm__ volatile("dsb sy":::"memory");
        claimed=false;
    }
};
Spi bus{};
int readAndDecodeOnce(GkContact contacts[10], uint16_t hdr[2]) {
    const uint64_t start=mach_absolute_time();
    int rc;
#if GK3_MAIN
    if(bus.useGeni && bus.chunked)rc=bus.readTrunks();
    else
#endif
    rc=himax_read_frame(&bus.dev,reinterpret_cast<uint8_t *>(bus.wire))?-10:0;
    uint64_t ns=0;
    absolutetime_to_nanoseconds(mach_absolute_time()-start,&ns);
    GaokunTouchStats::set(gTouch.rawUs,unsigned(ns/1000));
    if(rc==-10)GaokunTouchStats::bump(gTouch.ioErrors);
    if(rc)return rc;
    if(hdr){hdr[0]=bus.wire[0];hdr[1]=bus.wire[1];}
#if GK3_MAIN
    unsigned filterHz=0;
    if(bus.useGeni && bus.timedFilter) {
        uint64_t elapsed=0;
        if(bus.lastContact && start>bus.lastContact)
            absolutetime_to_nanoseconds(start-bus.lastContact,&elapsed);
        filterHz=gk_hx_set_interval(bus.solver,elapsed);
    }
#endif
    rc=gk_hx_decode(bus.solver,bus.wire,sizeof(bus.wire),contacts);
#if GK3_MAIN
    if(bus.useGeni && !bus.chunked && (rc==-1 || rc==-2)) {
        // cd0835c himax_anchor: an update can shift a valid record inside
        // the window. Never feed hx-algo a partial or unchecked matrix.
        if(geni_frame::alignRecord(reinterpret_cast<uint8_t *>(bus.wire),sizeof(bus.wire))) {
            GaokunTouchStats::bump(gTouch.realigned);
            rc=gk_hx_decode(bus.solver,bus.wire,sizeof(bus.wire),contacts);
        }
        if(rc==-1) {
            GaokunTouchStats::bump(gTouch.missingHeader);
            uint32_t shiftOff=0U;
            const auto kind=geni_frame::classifyMissingHeader(
                reinterpret_cast<const uint8_t *>(bus.wire),sizeof(bus.wire),shiftOff);
            GaokunTouchStats::set(gTouch.lastBadHdr,bus.wire[0]);
            GaokunTouchStats::set(gTouch.lastShiftOff,shiftOff);
            if(kind==geni_frame::kNoHdrZero) GaokunTouchStats::bump(gTouch.noHdrZero);
            else if(kind==geni_frame::kNoHdrOnes) GaokunTouchStats::bump(gTouch.noHdrOnes);
            else if(kind==geni_frame::kNoHdrShifted) GaokunTouchStats::bump(gTouch.noHdrShifted);
            else GaokunTouchStats::bump(gTouch.noHdrOther);
        }
        if(rc==-2) GaokunTouchStats::bump(gTouch.torn);
    }
    // Do not consume an interval for a rejected or torn frame. A real UP
    // ends the series so a long idle never changes the next DOWN.
    if(bus.useGeni && bus.timedFilter && rc>=0) {
        bus.lastContact=rc>0 ? start : 0;
        if(rc>0 && filterHz) {
            GaokunTouchStats::set(gTouch.filterHz,filterHz);
            GaokunTouchStats::bump(gTouch.timedScans);
        }
    }
#endif
    return rc;
}
}
#if GK3_MAIN
bool geniTrunks() {return bus.useGeni && bus.chunked;}
bool geniPending() {return bus.useGeni && !(bus.at(irq,1)&1U);}
bool geniStartingContact() {return bus.useGeni && gk_hx_starting(bus.solver);}
bool requestScan120() {
    using Mailbox=geni_frame::ScanMailbox;
    auto result=Mailbox::Ineligible;
    if(bus.claimed && bus.useGeni && bus.singleScan && bus.solver &&
       bus.dev.ic_id==HIMAX_IC_ID && !geniStartingContact() &&
       !(bus.se.read(GaokunGeniSpi::kGeniStatus)&GaokunGeniSpi::kStatusMActive)) {
        result=bus.mailbox.scan120(
            [](uint32_t reg,const uint8_t *p,size_t len){return !himax_reg_write(&bus.dev,reg,p,len);},
            [](uint32_t reg,uint8_t *p,size_t len){return !himax_reg_read(&bus.dev,reg,p,len);});
    }
    GaokunTouchStats::set(gTouch.rateCmd,unsigned(result));
    return result==Mailbox::Sent;
}
// Same SPI worker as sampleSpi. Never reset from the display owner or an IRQ.
static bool rateBusIdle() {
    return bus.claimed && bus.useGeni && bus.singleScan && bus.solver &&
        bus.dev.ic_id==HIMAX_IC_ID && !geniStartingContact() &&
        !(bus.se.read(GaokunGeniSpi::kGeniStatus)&GaokunGeniSpi::kStatusMActive);
}
static bool restartRaw(bool report) {
    if(!rateBusIdle())return false;
    auto stage=hxrate::resume(bus.dev);
    if(stage==hxrate::Ready) {
        bus.mailbox={};
        if(!bus.mailbox.clear([](uint32_t reg,const uint8_t *p,size_t len){
            return !himax_reg_write(&bus.dev,reg,p,len);
        }))stage=hxrate::Mailbox;
    }
    if(report)GaokunTouchStats::set(gTouch.rateProbe,unsigned(stage));
    if(stage!=hxrate::Ready)return false;
    bus.rawChanged=false;
    bus.lastContact=0;
    gk_hx_begin(bus.solver);
    IOSleep(25);
    return true;
}
bool reprobeScan120() {
    GaokunTouchStats::bump(gTouch.rateAttempts);
    return restartRaw(true);
}
bool armRawScan120() {
    if(!rateBusIdle() || bus.chunked || bus.rawChanged || geniPending())return false;
    // Even a partial sequence must be followed by Linux reinit on restore.
    bus.rawChanged=true;
    const auto result=hxrate::armSingle(bus.dev);
    GaokunTouchStats::set(gTouch.rateArm,unsigned(result));
    if(result!=hxrate::Armed)return false;
    IOSleep(25);
    return true;
}
bool restoreRawScan60() {
    return !bus.rawChanged || restartRaw(false);
}
int sampleScan120(GkContact contacts[10]) {
    const auto zeros=GaokunTouchStats::get(gTouch.noHdrZero);
    const int rc=sampleSpi(contacts);
    if(rc==-1 && !bus.chunked) {
        uint16_t bits=0;
        for(auto word:bus.wire)bits|=word;
        if(!bits)GaokunTouchStats::bump(gTouch.rateBlank);
    }
    GaokunTouchStats::bump(rc>=0?gTouch.rateOk:rc==-2?gTouch.rateTorn:
        rc!=-1?gTouch.rateError:GaokunTouchStats::get(gTouch.noHdrZero)!=zeros?
        gTouch.rateZero:gTouch.rateHeader);
    return rc;
}
#endif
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
    int rc=sampleSpiWithRetry(
        8,10,
        [&]{return readAndDecodeOnce(contacts,hdr);},
        [](unsigned ms){IOSleep(ms);},
        outcome);
#if GK3_MAIN
    // Decide framing once at handoff. A valid Linux full read always wins.
    // Never change framing under a live contact or on a firmware reset.
    if(bus.useGeni && outcome!=kSpiOk && outcome!=kSpiFwReset &&
       !(bus.se.read(GaokunGeniSpi::kGeniStatus) & GaokunGeniSpi::kStatusMActive)) {
        IOLog("GK3Touch: GENI full frame rc=%d, checking 1024-byte framing\n",rc);
        bus.chunked=true;
        rc=sampleSpiWithRetry(2,5,[&]{return readAndDecodeOnce(contacts,hdr);},
                              [](unsigned ms){IOSleep(ms);},outcome);
    }
    if(bus.useGeni)IOLog("GK3Touch: GENI frame=%s rc=%d us=%u\n",
        bus.chunked?"trunks":"full",rc,GaokunTouchStats::get(gTouch.rawUs));
#endif
    if(outcome==kSpiOk)GaokunTouchStats::bump(gTouch.rawOk);
    else if(outcome==kSpiFwReset)GaokunTouchStats::bump(gTouch.fwReset);
    else if(outcome==kSpiBadFrame)GaokunTouchStats::bump(gTouch.checksum);
    return rc;
}
int sampleSpi(GkContact contacts[10]) {
    if(!bus.solver || !bus.claimed)return -1;
#if GK3_MAIN
    // As in Linux, one frame per iteration. No 5-read stall before the
    // touch worker can decide whether a loss needs a genuine cancellation.
    if(bus.singleScan) {
        const int rc=readAndDecodeOnce(contacts,nullptr);
        if(rc>=0)GaokunTouchStats::bump(gTouch.rawOk);
        else if(rc==-3)GaokunTouchStats::bump(gTouch.fwReset);
        else if(rc!=-10)GaokunTouchStats::bump(gTouch.checksum);
        return rc;
    }
#endif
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
#if GK3_MAIN
    unsigned geniOn=0;
    bus.singleScan=GK_BOOT_ARG("gaokun-touch-geni",&geniOn,sizeof(geniOn)) && geniOn==1;
    unsigned timed=0,extra=0;
    bus.lastContact=0;
    bus.timedFilter=bus.singleScan && GK_BOOT_ARG("gaokun-touch-sync",&timed,sizeof(timed))
        && timed==1 && !(PE_parse_boot_argn("gaokun-touch-filter",&extra,sizeof(extra)) && extra==1);
    if(bus.singleScan) {
        const char *gerr=bus.tryEnableGeni();
        if(!gerr) {
            bus.dev={};
            bus.dev.bus={Spi::transferGeni,&bus};
            bus.dev.reset=Spi::reset;bus.dev.delay_us=Spi::delay;bus.dev.hw_ctx=&bus;
            int grc=himax_probe(&bus.dev);
            IOLog("GK3Touch: GENI SPI probe=%d chip=%x stage=%s hw=%x fw=%x depth=%u div=%u hwcg=%x rcg=%x/%x/%x\n",
                  grc,bus.dev.ic_id,bus.dev.stage?bus.dev.stage:"unknown",
                  bus.geni.info.qupHwVer,bus.geni.info.fwRev,bus.geni.info.txFifoDepth,
                  bus.geni.clkDiv,bus.geni.hwcgMask,
                  bus.geni.rcgCmd,bus.geni.rcgCfg,bus.geni.rcgDfsr);
            if(!grc && bus.dev.ic_id==HIMAX_IC_ID) {
                bus.rawChanged=false;
                bus.mailbox={};
                IOSleep(25);
                GaokunTouchStats::set(gTouch.bus,3);
                return true;
            }
            IOLog("GK3Touch: GENI SPI probe failed, falling back to GPIO SPI\n");
            bus.releaseGeni();
        } else {
            IOLog("GK3Touch: GENI SPI skipped (%s), falling back to GPIO SPI\n",gerr);
        }
        if(!bus.configureGpioSpiPins()) {
            closeSpi();return false;
        }
    }
#endif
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
