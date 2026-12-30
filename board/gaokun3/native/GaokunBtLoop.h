// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunGeniUart.h"
#include "GaokunBtProbe.h"
#include "GaokunBtPower.h"

namespace gaokun::bt {
struct IdleSnapshot {
    uint32_t loop=0, master=0, slave=0, active=0, gsi=0, dma=0, debug=0, tx=0, rx=0;
    template<class Bus>
    void sample(Bus &bus) {
        using namespace geni_uart;
        loop=bus.read(kLoopback);
        master=bus.read(kMIrqStatus);
        slave=bus.read(kSIrqStatus);
        active=bus.read(kStatus);
        gsi=bus.read(kSeGsiEventEn);
        dma=bus.read(kDmaModeEn);
        debug=bus.read(kSeDmaDebug0)&kDmaBusy;
        tx=bus.read(kTxFifoStatus);
        rx=bus.read(kRxFifoStatus);
    }
    unsigned mask() const {
        const uint32_t raw[]={loop,master,slave,active,gsi,dma,debug,tx,rx};
        unsigned result=0;
        for(unsigned i=0;i<9;++i)if(raw[i])result|=1u<<i;
        return result;
    }
};

// Linux geni-se.h M_TX_FIFO_WATERMARK_EN. With the test threshold at
// one word, clearing while the FIFO is empty can immediately reassert it.
constexpr uint32_t txWatermarkIrq=1u<<30;
template<class Bus>
bool releaseTxWatermark(Bus &bus) {
    using namespace geni_uart;
    IdleSnapshot snap;
    snap.sample(bus);
    if(snap.mask()!=2 || snap.master!=txWatermarkIrq ||
       bus.read(kTxWatermark)!=0 || (bus.read(kMIrqEn)&txWatermarkIrq))return false;
    // Only the retiring owner may acknowledge the level it caused.
    bus.write(kMIrqClear,txWatermarkIrq);
    return true;
}

struct LoopResult {
    uint32_t threshold=0,irqEnabled=0;
    bool ack=false;
    IdleSnapshot beforeClear{}, afterRestore{}, delayed{};
    const char *stage="not-run";
    bool idle=true, restored=false, hciVerified=false;
    bool powerVerified=false;
    unsigned tail=0;
    uint32_t status=0, tx=0, rx=0;
    uint32_t initialIrq=0, initialFifo=0, finalIrq=0, errors=0, lines=0;
};

// After a verified transaction, consume at most one final byte from the
// stopped receiver. Never read a live or ambiguous FIFO or log payloads.
template<class Bus>
unsigned stoppedTail(Bus &bus) {
    using namespace geni_uart;
    if(bus.read(kStatus) || bus.read(kSeDmaDebug0)&kDmaBusy)return 1;
    uint32_t rx=bus.read(kRxFifoStatus);
    if(!(rx&kRxFifoWcMask))return 0;
    if(rx!=0x90000001u || bus.read(kRxFifoStatus)!=rx)return 1;
    auto byte=uint8_t(bus.read(kRxFifo0));
    if(bus.read(kRxFifoStatus)&kRxFifoWcMask)return 1;
    if(byte==kIbsSleepInd)return 2;
    if(byte==kIbsWakeInd || byte==kIbsWakeAck)return 3;
    return 4;
}

// Only for the disconnected QUP0 SE2 on the M71 board. Caller owns the
// branch vote and must keep it if the engines could not be stopped.
template<class Bus>
LoopResult testFifo(Bus &bus, bool external, VersionReport &version, PowerRequest *power=nullptr) {
    using namespace geni_uart;
    LoopResult res{};
    if(version.trial)version.trial->beginAttempt();
    if(power && (!external || !version.trial || !version.trial->inspect ||
                 power->get()!=PowerRequest::Starting)) {
        res.stage="inactive";
        return res;
    }
    constexpr uint32_t regs[]={
        kSeIrqEn,kMIrqEn,kSIrqEn,kCgcCtrl,kOutputCtrl,kLoopback,
        kByteGran,kTxTransCfg,kTxWordLen,kTxStopBitLen,kTxParityCfg,
        kTxPack0,kTxPack1,kRxTransCfg,kRxWordLen,kRxParityCfg,
        kRxPack0,kRxPack1,kRxStaleCnt,kTxWatermark,kRxWatermark,
        kRxRfrWatermark,kClkSel,kSerMClkCfg,kSerSClkCfg,kManualRfr,kTxTransLen,
    };
    constexpr unsigned count=sizeof(regs)/sizeof(regs[0]);
    uint32_t saved[count]{};
    for(unsigned i=0;i<count;++i) {
        saved[i]=bus.read(regs[i]);
        if(saved[i]==0xffffffffu) {res.stage="unreadable";return res;}
    }
    if(bus.read(kLoopback)!=0 || bus.read(kMIrqStatus) || bus.read(kSIrqStatus) ||
       bus.read(kStatus) || bus.read(kSeGsiEventEn) || bus.read(kDmaModeEn) ||
       (bus.read(kSeDmaDebug0)&kDmaBusy) || bus.read(kTxFifoStatus) || bus.read(kRxFifoStatus)) {
        res.stage="busy";
        return res;
    }
    constexpr uint8_t pattern[]={0x55,0xaa,0x00,0xff,0x81,0x42,0x24,0x18,0x7e};
    uint8_t got[sizeof pattern]{};
    GeniUart2Transport<Bus> port(bus,version.trial?90000u:external?30000u:5000u);
    // Internal 19.2 MHz / 16 / 10 vs. external 7.3728 MHz / 16 / 4.
    const uint32_t clk=external?0x41u:0xa1u;
    const char *why=port.initFifo(external?115200u:120000u,!external,external);
    if(why)res.stage=why;
    else if(bus.read(kLoopback)!=(external?0u:3u) || bus.read(kTxTransCfg)!=(external?0u:2u) ||
            bus.read(kSerMClkCfg)!=clk || bus.read(kSerSClkCfg)!=clk ||
            bus.read(kTxPack0)!=kPack4x8Cfg0 || bus.read(kTxPack1)!=kPack4x8Cfg1 ||
            bus.read(kRxPack0)!=kPack4x8Cfg0 || bus.read(kRxPack1)!=kPack4x8Cfg1)res.stage="verify";
    else if(power && power->get()!=PowerRequest::Starting)res.stage="cancel";
    else if(external) {
        if(!bus.connect())res.stage="enable";
        else if(const char *rxWhy=port.startRx())res.stage=rxWhy;
        else {
            bus.delayUs(1000);
            res.initialIrq=bus.read(kSIrqStatus);
            res.initialFifo=bus.read(kRxFifoStatus);
            res.lines=bus.read(0x908u);
            if((res.initialIrq&kSIrqRxBreak) || (res.initialFifo&kRxFifoWcMask))res.stage="pre-rx";
            else {
                auto init=[&](auto &link) {
                    res.stage=versionOnly(link,version);
                    if(version.trial && version.version.socId)
                        res.stage=tryFirmware<true>(link,version.version,*version.trial);
                };
                if(power) {
                    StartingPort<decltype(port)> link{port,*power};
                    init(link);
                    auto &trial=*version.trial;
                    if(trial.linkReady) {
                        res.stage=holdPower(*power,port,trial.info,trial.pauseMs);
                        res.powerVerified=!strcmp(res.stage,"power-ok");
                    }
                } else init(port);
            }
            res.errors=port.rxErrors();
            res.finalIrq=bus.read(kSIrqStatus);
        }
    }
    else if(!port.writeBytes(pattern,sizeof pattern))res.stage="tx";
    else if(!port.readBytes(got,sizeof got))res.stage="rx";
    else {
        res.stage="pass";
        for(unsigned i=0;i<sizeof pattern;++i)
            if(pattern[i]!=got[i])res.stage="mismatch";
    }
    if(power)power->stop();
    if(version.trial) {
        res.hciVerified=version.trial->linkReady && !res.errors;
        if(version.trial->linkReady && res.errors)res.stage="hci-rx-err";
        version.trial->stop();
    }
    res.idle=port.stopFifo();
    if(power && res.powerVerified && res.idle)res.tail=stoppedTail(bus);
    if(external && !bus.disconnect())res.stage="disable";
    res.status=bus.read(kStatus);
    res.tx=bus.read(kTxFifoStatus);
    res.rx=bus.read(kRxFifoStatus);
    if(power && res.powerVerified && ((res.rx&kRxFifoWcMask) || res.tail==1)) {
        res.powerVerified=false;
        res.stage="fifo-tail";
    }
    if(res.status || (bus.read(kSeDmaDebug0)&kDmaBusy))res.idle=false;
    if(!res.idle)return res;
    if(power && power->cycle)res.beforeClear.sample(bus);
    // Restore the interrupt enables last. No IRQ was pending at entry.
    bus.write(kSIrqClear,bus.read(kSIrqStatus));
    bus.write(kMIrqClear,bus.read(kMIrqStatus));
    for(unsigned i=count;i--;) {
        if(bus.read(regs[i])!=saved[i])bus.write(regs[i],saved[i]);
    }
    for(unsigned i=0;i<count;++i)
        if(bus.read(regs[i])!=saved[i])return res;
    res.restored=true;
    if(power && power->cycle) {
        res.afterRestore.sample(bus);
        res.threshold=bus.read(kTxWatermark);
        res.irqEnabled=bus.read(kMIrqEn);
        if(res.powerVerified && res.hciVerified && !strcmp(res.stage,"power-ok") &&
           res.beforeClear.master&txWatermarkIrq && res.afterRestore.mask()==2 &&
           res.afterRestore.master==txWatermarkIrq)
            res.ack=releaseTxWatermark(bus);
        bus.delayUs(1000);
        res.delayed.sample(bus);
        if(res.delayed.mask() && res.powerVerified) {
            res.powerVerified=false;
            res.stage="watermark";
        }
    }
    return res;
}
} // namespace gaokun::bt
