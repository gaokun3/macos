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
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include "../GaokunGeniSpi.h"
#include "GaokunGeniFrame.h"
#include "GaokunHimaxRate.h"
#include "GaokunTouchIrq.h"
#include "GaokunTouchPitchPalm.h"
extern "C" {
IOReturn armcpu_spi_share(uint32_t, void (*)(void *), void *) __attribute__((weak_import));
IOReturn armcpu_spi_mask(uint32_t, bool) __attribute__((weak_import));
}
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
    bool allowGpll0Vote=false;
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
    static bool isFifoHotReg(uint32_t offset) {
        return offset == GaokunGeniSpi::kGeniRxFifo0 ||
               offset == GaokunGeniSpi::kGeniTxFifo0 ||
               offset == GaokunGeniSpi::kGeniRxFifoStatus ||
               offset == GaokunGeniSpi::kGeniTxFifoStatus ||
               offset == GaokunGeniSpi::kGeniMIrqStatus;
    }
    uint32_t read(uint32_t offset) const {
        if(!window || (offset&3U) || offset+4U>mappedLen)return UINT32_MAX;
        const auto v=reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset/4U];
        // Device-nGnRnE (kIOMapInhibitCache) strictly orders accesses within SE6;
        // omit per-word dsb stalls on hot FIFO data/status registers.
        if(mappedBase!=GaokunGeniSpi::kQup0Se6Base || !isFifoHotReg(offset))
            __asm__ volatile("dsb ld":::"memory");
        return v;
    }
    void write(uint32_t offset,uint32_t value) {
        if(readOnly || !window || (offset&3U) || offset+4U>mappedLen)return;
        if(mappedBase==GaokunGeniSpi::kGccVotePage &&
           offset!=GaokunGeniSpi::kGccAppsVoteOff &&
           (!allowGpll0Vote || offset!=GaokunGeniSpi::kGccGpll0VoteOff))return;
        if(mappedBase==GaokunGeniSpi::kGccBase &&
           offset!=GaokunGeniSpi::kGccSe6RcgCmdOff &&
           offset!=GaokunGeniSpi::kGccSe6RcgCfgOff)return;
        if(mappedBase==GaokunGeniSpi::kQup0Se6Base &&
           ((offset>=0xc00U && offset<0xe00U) ||
            (offset==GaokunGeniSpi::kSeGsiEventEn && value) ||
            (offset==GaokunGeniSpi::kGeniDmaModeEn && (value&1U)) ||
            offset==GaokunGeniSpi::kSeDmaDebug0))return;
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset/4U]=value;
        if(mappedBase!=GaokunGeniSpi::kQup0Se6Base || offset!=GaokunGeniSpi::kGeniTxFifo0)
            __asm__ volatile("dsb st":::"memory");
    }
    void delayUs(unsigned us) { IODelay(us); }
};

// Single-instruction 32-bit MMIO helpers for TLMM IRQ scan and permanent pin page.
static inline uint32_t tlmmRead32(volatile uint32_t *base, unsigned word) {
    uint32_t val;
    volatile uint32_t *addr = base + word;
#if defined(__aarch64__)
    __asm__ volatile("ldr %w0, [%1]" : "=r"(val) : "r"(addr) : "memory");
#else
    val = *addr;
#endif
    return val;
}
static inline void tlmmWrite32(volatile uint32_t *base, unsigned word, uint32_t val) {
    volatile uint32_t *addr = base + word;
#if defined(__aarch64__)
    __asm__ volatile("str %w0, [%1]" : : "r"(val), "r"(addr) : "memory");
#else
    *addr = val;
#endif
}

// Permanent GPIO175 4 KiB MMIO mapping (0x0f1af000) and lock-free IRQ state.
// armcpu_spi_share(240) retains handlers until platform shutdown, so this page
// and state MUST remain permanently mapped across closeSpi()/openSpi() resyncs.
IOMemoryMap *gTouchPinMap = nullptr;
volatile uint32_t *gTouchPinRegs = nullptr;
touch_irq::IrqState gTouchIrq{};
bool gTouchIrqStormLogged = false;

void syncTouchIrqStats() {
    GaokunTouchStats::set(gTouch.irqFired, gTouchIrq.loadFired());
    GaokunTouchStats::set(gTouch.irqSpurious, gTouchIrq.loadSpuriousTotal());
    const bool storm = gTouchIrq.isStorm();
    GaokunTouchStats::set(gTouch.irqStorm, unsigned(storm));
    if (storm) {
        GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModeStormFallback);
        if (!gTouchIrqStormLogged) {
            gTouchIrqStormLogged = true;
            IOLog("GK3Touch: GPIO175 IRQ storm breaker tripped (fired=%u spurious=%u), falling back to polled latch\n",
                  gTouchIrq.loadFired(), gTouchIrq.loadSpuriousTotal());
        }
    }
}

void touchIrqPrimary(void *ctx) {
    auto &st = *static_cast<touch_irq::IrqState *>(ctx);
    volatile uint32_t *regs = __atomic_load_n(&gTouchPinRegs, __ATOMIC_ACQUIRE);
    if (!regs) return;
    (void)touch_irq::handlePrimaryIrq(
        st,
        [&]() -> uint32_t {
            const uint32_t v = tlmmRead32(regs, touch_irq::kWordIntrStatus);
            __asm__ volatile("dsb ld" ::: "memory");
            return v;
        },
        [&]() {
            tlmmWrite32(regs, touch_irq::kWordIntrStatus, 0U);
            __asm__ volatile("dsb sy" ::: "memory");
        },
        [&]() {
            const uint32_t cfg = tlmmRead32(regs, touch_irq::kWordIntrCfg);
            __asm__ volatile("dsb ld" ::: "memory");
            const uint32_t masked = (cfg & ~touch_irq::kIntrCfgMask) | touch_irq::kCfgFallingMasked;
            tlmmWrite32(regs, touch_irq::kWordIntrCfg, masked);
            __asm__ volatile("dsb sy" ::: "memory");
        },
        [&]() {
            if (armcpu_spi_mask) (void)armcpu_spi_mask(touch_irq::kTlmmSummaryIntId, true);
        },
        [&]() {
            thread_wakeup(reinterpret_cast<event_t>(&st.seq));
        });
}
#endif

struct Spi {
    IOMemoryMap *map;
    volatile uint32_t *regs;
    uint32_t ctl[7],latch[7];
    uint32_t irqIntrCfg;
    bool claimed;
#if GK3_MAIN
    bool useGeni, chunked, singleScan, timedFilter, rawChanged, irqLatch, hasLastHash, lastFrameIdle;
    GeniFrameMeta frameMeta;
    uint64_t lastContact, lastFrameHash;
    unsigned geniErrLogs, dupeStreak;
    uint32_t seenIrqSeq;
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
        if(!(configureMux(miso,1,1) && configureMux(mosi,1,1) &&
             configureMux(clk,1,1) && configureMux(cs,1,3) &&
             configure(irq,0,false,false) && configure(rst,0,true,true) && configure(mode,0,true,false)))
            return false;
#if GK3_MAIN
        // Enable TLMM hardware falling-edge raw status latch on GPIO175 with
        // INTR_ENABLE=0 (zero GIC summary IRQ delivery):
        // pinctrl-sc8280xp.c + pinctrl-msm.c: RAW_STATUS_EN(bit4)=1,
        // DECT(bits3:2)=2 (falling edge), POL(bit1)=1, INTR_ENABLE(bit0)=0 -> 0x1a.
        const uint32_t cfg=(at(irq,2)&~0x1fu)|0x1au;
        at(irq,2)=cfg;
        __asm__ volatile("dsb sy":::"memory");
        at(irq,3)=0u;
        __asm__ volatile("dsb sy":::"memory");
        irqLatch=((at(irq,2)&0x1fu)==0x1au);
        GaokunTouchStats::set(gTouch.irqLatch,unsigned(irqLatch));
#endif
        return true;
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
        irqIntrCfg=at(irq,2);
        claimed=true;
#if GK3_MAIN
        // Read-only hardware panel vendor probe (sc8280xp-huawei-gaokun3.dts
        // panel-id-gpios: GPIO102=id0, GPIO91=id1). Trust only pins already
        // configured by UEFI as GPIO inputs; never mutate them.
        const uint32_t pid0Ctl=at(102u,0), pid1Ctl=at(91u,0);
        auto pitch=gaokun::touch_opt::PanelPitchKind::Even;
        if(!((pid0Ctl|pid1Ctl)&(out|mux))) {
            const uint32_t a=at(102u,1), b=at(91u,1);
            if(a!=~0u && b!=~0u)
                pitch=gaokun::touch_opt::classifyPanelPitch(uint8_t(a&1u),uint8_t(b&1u));
        }
        GaokunTouchStats::set(gTouch.panelPitch,unsigned(pitch));
#endif
        return configureGpioSpiPins();
    }
#if GK3_MAIN
    void releaseGeni() {
        GaokunGeniSpi::releaseFifoSession(gcc, voteBus, se, geni);
        se.unmap();
        wrapper.unmap();
        voteBus.unmap();
        gcc.unmap();
        useGeni=false;
    }
    const char *tryEnableGeni(bool allow12M) {
        // When gk-touch-12m=0, gcc stays strictly read-only and GPLL0 vote is blocked
        // (zero RCG/GPLL0 writes). When enabled, GeniMmioBus::write() still whitelists
        // ONLY SE6 CMD/CFG RCG and GPLL0 vote bit.
        gcc.readOnly=!allow12M;
        voteBus.readOnly=false;
        voteBus.allowGpll0Vote=allow12M;
        wrapper.readOnly=true;
        se.readOnly=false;
        geniErrLogs=0U;
        chunked=false;
        const uint32_t targetHz = allow12M ? GaokunGeniSpi::kSpiTargetHz12M
                                           : GaokunGeniSpi::kSpiFallbackHz9M6;
        const char *err=GaokunGeniSpi::acquireFifoSession(
            gcc, voteBus, wrapper, se, geni,
            0U, 0U, targetHz, GaokunGeniSpi::kSpiTcxoHz);
        unsigned verboseSpi=0;
        if(err || (PE_parse_boot_argn("gaokun-verbose",&verboseSpi,sizeof(verboseSpi)) && verboseSpi==1))
            IOLog("GK3Touch: SE6 %s hz=%u mode=%u sel=%u div=%u dmaMode=%x gsi=%x activity=%x rx=%u\n",
                  err?err:"fifo",geni.actualSpeedHz,unsigned(geni.clockMode),
                  geni.clkSel,geni.clkDiv,geni.info.dmaModeEn,geni.info.gsiBefore,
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
    void disableTouchIrq() {
        __atomic_store_n(&gTouchIrq.armed, 0U, __ATOMIC_RELEASE);
        volatile uint32_t *pinRegs = __atomic_load_n(&gTouchPinRegs, __ATOMIC_ACQUIRE);
        if (pinRegs) {
            const uint32_t cur = tlmmRead32(pinRegs, touch_irq::kWordIntrCfg);
            __asm__ volatile("dsb ld" ::: "memory");
            const uint32_t masked = (cur & ~touch_irq::kIntrCfgMask) | touch_irq::kCfgFallingMasked;
            tlmmWrite32(pinRegs, touch_irq::kWordIntrCfg, masked);
            __asm__ volatile("dsb sy" ::: "memory");
            tlmmWrite32(pinRegs, touch_irq::kWordIntrStatus, 0U);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        __atomic_thread_fence(__ATOMIC_SEQ_CST);
        thread_wakeup(reinterpret_cast<event_t>(&gTouchIrq.seq));
        if (!gTouchIrq.isStorm() &&
            GaokunTouchStats::get(gTouch.irqMode) == touch_irq::kIrqModeArmed) {
            GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModePolled);
        }
        syncTouchIrqStats();
    }
    void enableTouchIrq() {
        unsigned irqArg = 1U;
        PE_parse_boot_argn("gk-touch-irq", &irqArg, sizeof(irqArg));
        if (irqArg == 0U) {
            GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModePolled);
            IOLog("GK3Touch: GPIO175 IRQ disabled (gk-touch-irq=0), using polled latch\n");
            return;
        }
        if (gTouchIrq.isStorm()) {
            syncTouchIrqStats();
            return;
        }
        if (!armcpu_spi_share || !armcpu_spi_mask) {
            GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModePolled);
            IOLog("GK3Touch: GPIO175 IRQ unavailable (no armcpu_spi_share), using polled latch\n");
            return;
        }
        // Guard 1: Pre-attach read-only scan of all non-reserved TLMM GPIO pages (0..227,
        // skipping GPIO175 and TZ XPU reserved GPIOs). Zero mutation of foreign pins.
        touch_irq::ScanResult scan{false, UINT32_MAX, 0U, 0U};
        {
            IODeviceMemory *scanMem = IODeviceMemory::withRange(
                touch_irq::kTlmmBase, touch_irq::kTlmmScanSpan);
            IOMemoryMap *scanMap = scanMem ? scanMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
            if (scanMem) scanMem->release();
            if (!scanMap || scanMap->getPhysicalAddress() != touch_irq::kTlmmBase ||
                scanMap->getLength() != touch_irq::kTlmmScanSpan || !scanMap->getVirtualAddress()) {
                OSSafeReleaseNULL(scanMap);
                GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModePolled);
                IOLog("GK3Touch: GPIO175 IRQ scan map failed, using polled latch\n");
                return;
            }
            auto *scanRegs = reinterpret_cast<volatile uint32_t *>(scanMap->getVirtualAddress());
            scan = touch_irq::scanForeignKpssSummaryPins([&](unsigned pin) -> uint32_t {
                const uint32_t v = tlmmRead32(scanRegs, pin * 1024U + touch_irq::kWordIntrCfg);
                __asm__ volatile("dsb ld" ::: "memory");
                return v;
            });
            OSSafeReleaseNULL(scanMap);
        }
        if (!scan.clean) {
            GaokunTouchStats::set(gTouch.irqForeignPin, scan.foreignPin);
            GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModeForeignBypass);
            IOLog("GK3Touch: GPIO175 IRQ bypassed (foreign KPSS pin=%u cfg=%x scanned=%u), using polled latch\n",
                  scan.foreignPin, scan.foreignCfg, scan.scannedPins);
            return;
        }
        // Guard 3: Permanent 4 KiB mapping for GPIO175 (0x0f1af000), never unmapped across resyncs.
        volatile uint32_t *pinRegs = __atomic_load_n(&gTouchPinRegs, __ATOMIC_ACQUIRE);
        if (!pinRegs) {
            IODeviceMemory *pinMem = IODeviceMemory::withRange(
                touch_irq::kTouchPinBase, touch_irq::kTouchPinSpan);
            IOMemoryMap *pinMap = pinMem ? pinMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
            if (pinMem) pinMem->release();
            if (!pinMap || pinMap->getPhysicalAddress() != touch_irq::kTouchPinBase ||
                pinMap->getLength() != touch_irq::kTouchPinSpan || !pinMap->getVirtualAddress()) {
                OSSafeReleaseNULL(pinMap);
                GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModePolled);
                IOLog("GK3Touch: GPIO175 IRQ pin map failed, using polled latch\n");
                return;
            }
            gTouchPinMap = pinMap;
            pinRegs = reinterpret_cast<volatile uint32_t *>(pinMap->getVirtualAddress());
            __atomic_store_n(&gTouchPinRegs, pinRegs, __ATOMIC_RELEASE);
        }
        // Program TARGET_PROC=3 (KPSS) + falling edge + RAW_STATUS_EN with INTR_ENABLE=0 (0x7a),
        // clear INTR_STATUS=0, arm storm breaker before GIC unmask, then set INTR_ENABLE=1 (0x7b) last.
        const uint32_t curCfg = tlmmRead32(pinRegs, touch_irq::kWordIntrCfg);
        __asm__ volatile("dsb ld" ::: "memory");
        const uint32_t maskedCfg = (curCfg & ~touch_irq::kIntrCfgMask) | touch_irq::kCfgFallingMasked;
        tlmmWrite32(pinRegs, touch_irq::kWordIntrCfg, maskedCfg);
        __asm__ volatile("dsb sy" ::: "memory");
        const uint32_t verifyMasked = tlmmRead32(pinRegs, touch_irq::kWordIntrCfg);
        __asm__ volatile("dsb ld" ::: "memory");
        if ((verifyMasked & touch_irq::kIntrCfgMask) != touch_irq::kCfgFallingMasked) {
            GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModePolled);
            IOLog("GK3Touch: GPIO175 IRQ cfg verify failed (%x), using polled latch\n", verifyMasked);
            return;
        }
        tlmmWrite32(pinRegs, touch_irq::kWordIntrStatus, 0U);
        __asm__ volatile("dsb sy" ::: "memory");
        __atomic_store_n(&gTouchIrq.spurious, 0U, __ATOMIC_RELAXED);
        __atomic_store_n(&gTouchIrq.armed, 1U, __ATOMIC_RELEASE);
        if (__atomic_load_n(&gTouchIrq.attached, __ATOMIC_ACQUIRE) == 0U) {
            const IOReturn rc = armcpu_spi_share(touch_irq::kTlmmSummaryIntId, touchIrqPrimary, &gTouchIrq);
            if (rc != kIOReturnSuccess) {
                __atomic_store_n(&gTouchIrq.armed, 0U, __ATOMIC_RELEASE);
                GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModePolled);
                IOLog("GK3Touch: GPIO175 IRQ share(%u) rc=%x, using polled latch\n",
                      touch_irq::kTlmmSummaryIntId, unsigned(rc));
                return;
            }
            __atomic_store_n(&gTouchIrq.attached, 1U, __ATOMIC_RELEASE);
        }
        if (gTouchIrq.isStorm()) {
            syncTouchIrqStats();
            return;
        }
        seenIrqSeq = gTouchIrq.loadSeq();
        const uint32_t armedCfg = (curCfg & ~touch_irq::kIntrCfgMask) | touch_irq::kCfgFallingArmed;
        tlmmWrite32(pinRegs, touch_irq::kWordIntrCfg, armedCfg);
        __asm__ volatile("dsb sy" ::: "memory");
        const uint32_t verifyArmed = tlmmRead32(pinRegs, touch_irq::kWordIntrCfg);
        __asm__ volatile("dsb ld" ::: "memory");
        if (gTouchIrq.isStorm()) {
            syncTouchIrqStats();
            return;
        }
        if ((verifyArmed & touch_irq::kIntrCfgMask) != touch_irq::kCfgFallingArmed) {
            disableTouchIrq();
            GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModePolled);
            IOLog("GK3Touch: GPIO175 IRQ arm verify failed (%x), using polled latch\n", verifyArmed);
            return;
        }
        irqLatch = true;
        GaokunTouchStats::set(gTouch.irqLatch, 1U);
        GaokunTouchStats::set(gTouch.irqMode, touch_irq::kIrqModeArmed);
        syncTouchIrqStats();
        IOLog("GK3Touch: GPIO175 IRQ armed (intid=%u cfg=%x scanned=%u)\n",
              touch_irq::kTlmmSummaryIntId, verifyArmed & touch_irq::kIntrCfgMask, scan.scannedPins);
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
        disableTouchIrq();
        if(useGeni && (se.read(GaokunGeniSpi::kGeniStatus) & GaokunGeniSpi::kStatusMActive)) {
            GaokunGeniSpi::cancelCommand(se, 64U);
        }
#endif
        level(rst,false);IOSleep(20);
        // Return the original pinmux (including GPIO174 MODE) before releasing GENI clocks or reset.
#if GK3_MAIN
        const uint32_t restoredIrqCfg = __atomic_load_n(&gTouchIrq.attached, __ATOMIC_ACQUIRE)
            ? (irqIntrCfg & ~touch_irq::kIntrEnableBit) : irqIntrCfg;
        at(irq,2)=restoredIrqCfg;
#else
        at(irq,2)=irqIntrCfg;
#endif
        at(irq,3)=0u;
#if GK3_MAIN
        irqLatch=false;
        hasLastHash=false;
        lastFrameIdle=false;
        frameMeta={};
        dupeStreak=0;
#endif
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
int readAndDecodeOnce(GkContact contacts[10], uint16_t hdr[2], bool dedupe = false) {
#if GK3_MAIN
    // Clear the hardware falling-edge latch right before reading the event stack
    // so any edge arriving after this read starts is preserved for the next frame.
    // Sole-clearer rule: while GPIO175 IRQ is armed, only touchIrqPrimary() clears
    // INTR_STATUS; snapshot seq instead so edges arriving during SPI transfer wake immediately.
    if(bus.useGeni) {
        if(gTouchIrq.isArmed()) {
            bus.seenIrqSeq=gTouchIrq.loadSeq();
        } else if(bus.irqLatch) {
            bus.at(irq,3)=0u;
            __asm__ volatile("dsb st":::"memory");
        }
        syncTouchIrqStats();
    }
#endif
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
    if(rc) {
#if GK3_MAIN
        bus.lastFrameIdle=false;
        bus.frameMeta={};
#endif
        return rc;
    }
    if(hdr){hdr[0]=bus.wire[0];hdr[1]=bus.wire[1];}
#if GK3_MAIN
    uint64_t frameHash=0;
    int hashRc=0;
    if(bus.useGeni && !bus.chunked) {
        hashRc=gk_hx_frame_hash(bus.wire,sizeof(bus.wire),&frameHash);
        if(hashRc<0) {
            // cd0835c himax_anchor: an update can shift a valid record inside
            // the window. Never feed hx-algo a partial or unchecked matrix.
            if(geni_frame::alignRecord(reinterpret_cast<uint8_t *>(bus.wire),sizeof(bus.wire))) {
                GaokunTouchStats::bump(gTouch.realigned);
                hashRc=gk_hx_frame_hash(bus.wire,sizeof(bus.wire),&frameHash);
            }
        }
        if(hashRc==0 && dedupe && bus.hasLastHash && frameHash==bus.lastFrameHash && bus.dupeStreak<2U) {
            ++bus.dupeStreak;
            GaokunTouchStats::bump(gTouch.dupes);
            return kSpiDuplicate;
        }
    }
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
    if(bus.useGeni && !bus.chunked) {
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
        if(rc>=0 && hashRc==0) {
            bus.lastFrameHash=frameHash;
            bus.hasLastHash=true;
            bus.dupeStreak=0;
        }
    }
    if(bus.useGeni && rc>=0) {
        bus.lastFrameIdle=(bus.wire[geni_frame::kStatusIdleWordIdx]==1U);
        bus.frameMeta.stylusNoise=bus.wire[geni_frame::kStatusStylusNoiseWordIdx];
        bus.frameMeta.noiseF0=bus.wire[geni_frame::kStatusNoiseF0WordIdx];
        bus.frameMeta.noiseF1=bus.wire[geni_frame::kStatusNoiseF1WordIdx];
        bus.frameMeta.freqSlot=bus.wire[geni_frame::kStatusFreqSlotWordIdx];
        bus.frameMeta.freqShiftDone=(bus.wire[geni_frame::kStatusFreqShiftDoneWordIdx]!=0U);
    } else {
        bus.lastFrameIdle=false;
        bus.frameMeta={};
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
bool geniPending() {
    if(!bus.useGeni)return false;
    if(gTouchIrq.isArmed()) {
        return gTouchIrq.loadSeq()!=bus.seenIrqSeq || !(bus.at(irq,1)&1U);
    }
    return (bus.irqLatch && (bus.at(irq,3)&1U)) || !(bus.at(irq,1)&1U);
}
void geniAckPending() {
    if(!bus.useGeni)return;
    if(gTouchIrq.isArmed()) {
        bus.seenIrqSeq=gTouchIrq.loadSeq();
    } else if(bus.irqLatch) {
        bus.at(irq,3)=0u;
        __asm__ volatile("dsb st":::"memory");
    }
}
bool geniIrqLatched() {return bus.useGeni && bus.irqLatch;}
bool geniIrqArmed() {return bus.useGeni && gTouchIrq.isArmed();}
bool waitForGeniIrq(unsigned limitMs, bool (*externalWake)(void *), void *ctx, bool &externalWoke) {
    externalWoke=false;
    if(!bus.useGeni || !gTouchIrq.isArmed()) {
        syncTouchIrqStats();
        return false;
    }
    volatile uint32_t *pinRegs=__atomic_load_n(&gTouchPinRegs,__ATOMIC_ACQUIRE);
    const auto res=touch_irq::waitForEdgeDekker(
        gTouchIrq,
        bus.seenIrqSeq,
        limitMs,
        [&]() -> bool {
            if(!pinRegs)return false;
            const uint32_t v=tlmmRead32(pinRegs,touch_irq::kWordInOut);
            __asm__ volatile("dsb ld":::"memory");
            return (v&1U)==0U;
        },
        [&]() -> bool { return externalWake && externalWake(ctx); },
        []() -> uint64_t {
            uint64_t ns=0;
            absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
            return ns;
        },
        [](unsigned remMs) -> bool {
            return assert_wait_timeout(reinterpret_cast<event_t>(&gTouchIrq.seq),
                                       THREAD_UNINT, remMs, kMillisecondScale)==THREAD_WAITING;
        },
        []() { clear_wait(current_thread(),THREAD_AWAKENED); },
        []() { thread_block(THREAD_CONTINUE_NULL); });
    syncTouchIrqStats();
    if(res==touch_irq::WaitResult::kExternal)
        externalWoke=(externalWake && externalWake(ctx));
    return res==touch_irq::WaitResult::kEdge;
}
void wakeSpiWaiter() {
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
    thread_wakeup(reinterpret_cast<event_t>(&gTouchIrq.seq));
}
bool geniStartingContact() {return bus.useGeni && gk_hx_starting(bus.solver);}
bool geniFrameIdle() {return bus.useGeni && bus.lastFrameIdle;}
bool geniFrameQuiet() {return bus.useGeni && bus.solver && gk_hx_frame_quiet(bus.solver);}
GeniFrameMeta geniFrameMeta() {return bus.useGeni ? bus.frameMeta : GeniFrameMeta{};}
static bool mailboxReady() {
    return bus.claimed && bus.useGeni && bus.singleScan && bus.solver &&
        bus.dev.ic_id==HIMAX_IC_ID && !geniStartingContact() &&
        !(bus.se.read(GaokunGeniSpi::kGeniStatus)&GaokunGeniSpi::kStatusMActive);
}
static int sendMailboxCmd(uint8_t cmd, uint8_t param) {
    using Mailbox=geni_frame::ScanMailbox;
    if(!mailboxReady()) return 0;
    const auto result=bus.mailbox.send(
        cmd, param,
        [](uint32_t reg,const uint8_t *p,size_t len){return !himax_reg_write(&bus.dev,reg,p,len);},
        [](uint32_t reg,uint8_t *p,size_t len){return !himax_reg_read(&bus.dev,reg,p,len);});
    return result==Mailbox::Sent ? 1 : -1;
}
int requestEnterIdle() {
    return sendMailboxCmd(geni_frame::ScanMailbox::kCmdEnterIdle, 0U);
}
int requestExitIdle() {
    return sendMailboxCmd(geni_frame::ScanMailbox::kCmdForceExitIdle, 0U);
}
int requestFreqPoint(uint8_t slot) {
    if(slot>=2U) return 0;
    return sendMailboxCmd(geni_frame::ScanMailbox::kCmdForceFreqPoint, slot);
}
int requestClearStatus(uint8_t statusMask) {
    if(statusMask==0U) return 0;
    return sendMailboxCmd(geni_frame::ScanMailbox::kCmdClearStatus, statusMask);
}
// Discard up to 3 stale/transient buffered frames after HX83121A hard or warm
// reset without feeding hx-algo or HID (matches EGoTouchRev HimaxChipLifecycle.cpp).
static void drainResetFrames() {
    if(!bus.claimed || !bus.useGeni) return;
    const unsigned drained=drainPostResetFrames(
        3U, 20U,
        []{return geniPending();},
        []{
            geniAckPending();
            if(bus.chunked) return bus.readTrunks()!=-10;
            return himax_read_frame(&bus.dev,reinterpret_cast<uint8_t *>(bus.wire))==0;
        },
        [](unsigned ms){IOSleep(ms);});
    if(drained) __atomic_fetch_add(&gTouch.resetDrained, drained, __ATOMIC_RELAXED);
    memset(bus.wire, 0, sizeof(bus.wire));
    bus.hasLastHash=false;
    bus.lastFrameIdle=false;
    bus.frameMeta={};
    bus.dupeStreak=0;
}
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
    bus.hasLastHash=false;
    bus.lastFrameIdle=false;
    bus.frameMeta={};
    bus.dupeStreak=0;
    gk_hx_begin(bus.solver);
    IOSleep(25);
    drainResetFrames();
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
int sampleScan120(GkContact contacts[10], bool dedupe) {
    const auto zeros=GaokunTouchStats::get(gTouch.noHdrZero);
    const int rc=sampleSpi(contacts, dedupe);
    if(rc==kSpiDuplicate)return rc;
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
    unsigned verboseSpi=0;
    if(bus.useGeni && (rc!=0 || (PE_parse_boot_argn("gaokun-verbose",&verboseSpi,sizeof(verboseSpi)) && verboseSpi==1)))
        IOLog("GK3Touch: GENI frame=%s rc=%d us=%u\n",
              bus.chunked?"trunks":"full",rc,GaokunTouchStats::get(gTouch.rawUs));
#endif
    if(outcome==kSpiOk)GaokunTouchStats::bump(gTouch.rawOk);
    else if(outcome==kSpiFwReset)GaokunTouchStats::bump(gTouch.fwReset);
    else if(outcome==kSpiBadFrame)GaokunTouchStats::bump(gTouch.checksum);
    return rc;
}
int sampleSpi(GkContact contacts[10], bool dedupe) {
    if(!bus.solver || !bus.claimed)return -1;
#if GK3_MAIN
    // As in Linux, one frame per iteration. No 5-read stall before the
    // touch worker can decide whether a loss needs a genuine cancellation.
    if(bus.singleScan) {
        const int rc=readAndDecodeOnce(contacts,nullptr,dedupe);
        if(rc==kSpiDuplicate)return rc;
        if(rc>=0)GaokunTouchStats::bump(gTouch.rawOk);
        else if(rc==-3)GaokunTouchStats::bump(gTouch.fwReset);
        else if(rc!=-10)GaokunTouchStats::bump(gTouch.checksum);
        return rc;
    }
#endif
    (void)dedupe;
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
    bus.hasLastHash=false;
    bus.lastFrameIdle=false;
    bus.frameMeta={};
    bus.dupeStreak=0;
    bus.irqLatch=false;
    bus.timedFilter=bus.singleScan && GK_BOOT_ARG("gaokun-touch-sync",&timed,sizeof(timed))
        && timed==1 && !(PE_parse_boot_argn("gaokun-touch-filter",&extra,sizeof(extra)) && extra==1);
    if(bus.singleScan) {
        unsigned fast12M=1U;
        PE_parse_boot_argn("gk-touch-12m",&fast12M,sizeof(fast12M));
        bool try12M=(fast12M!=0U);
        for(unsigned attempt=0U; attempt<2U; ++attempt) {
            const char *gerr=bus.tryEnableGeni(try12M);
            if(gerr) {
                IOLog("GK3Touch: GENI SPI skipped (%s), falling back to GPIO SPI\n",gerr);
                break;
            }
            bus.dev={};
            bus.dev.bus={Spi::transferGeni,&bus};
            bus.dev.reset=Spi::reset;bus.dev.delay_us=Spi::delay;bus.dev.hw_ctx=&bus;
            int grc=himax_probe(&bus.dev);
            unsigned verboseSpi=0;
            if(grc || bus.dev.ic_id!=HIMAX_IC_ID ||
               (PE_parse_boot_argn("gaokun-verbose",&verboseSpi,sizeof(verboseSpi)) && verboseSpi==1))
                IOLog("GK3Touch: GENI SPI probe=%d chip=%x stage=%s hw=%x fw=%x depth=%u hz=%u mode=%u sel=%u div=%u hwcg=%x rcg=%x/%x/%x\n",
                      grc,bus.dev.ic_id,bus.dev.stage?bus.dev.stage:"unknown",
                      bus.geni.info.qupHwVer,bus.geni.info.fwRev,bus.geni.info.txFifoDepth,
                      bus.geni.actualSpeedHz,unsigned(bus.geni.clockMode),
                      bus.geni.clkSel,bus.geni.clkDiv,bus.geni.hwcgMask,
                      bus.geni.rcgCmd,bus.geni.rcgCfg,bus.geni.rcgDfsr);
            if(!grc && bus.dev.ic_id==HIMAX_IC_ID) {
                bus.rawChanged=false;
                bus.mailbox={};
                const uint32_t clkCfg = (uint32_t(bus.geni.dfsActiveLevel) << 24) |
                                        ((bus.geni.clkSel & 0xffU) << 16) |
                                        (bus.geni.clkDiv & 0xffffU);
                IOLog("GK3Touch: SE6 clk mode=%u hz=%u sclk=%u sel=%u div=%u dfsr=%x->%x act=%u perf=%x/%x/%x pll=%x/%x/%x\n",
                      unsigned(bus.geni.clockMode),bus.geni.actualSpeedHz,
                      bus.geni.sclkHz,bus.geni.clkSel,bus.geni.clkDiv,
                      bus.geni.rcgDfsr,bus.geni.rcgDfsrAfter,unsigned(bus.geni.dfsActiveLevel),
                      bus.geni.dfsPerfCfg,bus.geni.dfsPerfM,bus.geni.dfsPerfN,
                      bus.geni.gpll0L,bus.geni.gpll0Alpha,bus.geni.gpll0UserCtl);
                GaokunTouchStats::set(gTouch.spiHz,bus.geni.actualSpeedHz);
                GaokunTouchStats::set(gTouch.spiClkMode,unsigned(bus.geni.clockMode));
                GaokunTouchStats::set(gTouch.spiSclkHz,bus.geni.sclkHz);
                GaokunTouchStats::set(gTouch.spiClkCfg,clkCfg);
                IOSleep(25);
                drainResetFrames();
                bus.enableTouchIrq();
                GaokunTouchStats::set(gTouch.bus,3);
                return true;
            }
            const bool wasFast=(bus.geni.actualSpeedHz>GaokunGeniSpi::kSpiFallbackHz9M6);
            bus.releaseGeni();
            if(wasFast && try12M) {
                IOLog("GK3Touch: GENI SPI 12 MHz probe failed, retrying at 9.6 MHz\n");
                try12M=false;
                continue;
            }
            IOLog("GK3Touch: GENI SPI probe failed, falling back to GPIO SPI\n");
            break;
        }
        GaokunTouchStats::set(gTouch.spiHz,0U);
        GaokunTouchStats::set(gTouch.spiClkMode,0U);
        GaokunTouchStats::set(gTouch.spiSclkHz,0U);
        GaokunTouchStats::set(gTouch.spiClkCfg,0U);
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
#if GK3_MAIN
extern "C" void gaokun_touch_wake_waiter(void) { gaokun::wakeSpiWaiter(); }
#endif
