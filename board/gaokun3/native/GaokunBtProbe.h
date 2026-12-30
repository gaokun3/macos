// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunBtQca.h"

namespace gaokun::bt {
// Only called for the exact disconnected M71 profile from BT3. All offsets
// are relative to the SE2 RCG and GPIO120, respectively.
template<class Board>
struct ProbeRoute {
    Board &hw;
    uint32_t orig[4]{};
    bool changed=false,powered=false;
    bool update(const uint32_t *values) {
        if(hw.clock(0)!=0)return false;
        for(unsigned i=4;i>0;--i)hw.clockWrite(i*4,values[i-1]);
        hw.clockWrite(0,1);
        for(unsigned i=0;i<1000;++i) {
            if(!(hw.clock(0)&1u))break;
            hw.delayUs(1);
        }
        if(hw.clock(0)&1u)return false;
        for(unsigned i=0;i<4;++i)if(hw.clock((i+1)*4)!=values[i])return false;
        return true;
    }
    bool readyPins() const {
        if(hw.pin(0xd000)!=1 || hw.pin(0xd004)!=0)return false;
        for(unsigned i=1;i<=4;++i)if(hw.pin(i<<12)!=1)return false;
        return true;
    }
    const char *prepare() {
        if(!readyPins())return "pins";
        if(hw.clock(0)!=0 || hw.clock(20)!=0x8020u || !hw.pllLocked())return "parent";
        for(unsigned i=0;i<4;++i)orig[i]=hw.clock((i+1)*4);
        if(orig[0]!=0x100000 || orig[1] || orig[2] || orig[3])return "clock-profile";
        // PLL0 even 300 MHz * 384 / 15625, HID 1, dual edge.
        constexpr uint32_t target[]={0x2601u,384u,~(15625u-384u)&65535u,~15625u&65535u};
        changed=true;
        if(!update(target) || !hw.pllLocked())return "root";
        return nullptr;
    }
    bool fastClock() {
        // GCC QUPv3 wrap0 S2. Keep PLL0 even selected, 300 MHz * 4/25.
        constexpr uint32_t slow[]={0x2601u,384u,~(15625u-384u)&65535u,~15625u&65535u};
        constexpr uint32_t fast[]={0x2601u,4u,~21u&65535u,~25u&65535u};
        if(!changed || !powered || !hw.pllLocked() || hw.clock(20)!=0x8020u)return false;
        for(unsigned i=0;i<4;++i)if(hw.clock(4+i*4)!=slow[i])return false;
        return update(fast) && hw.pllLocked();
    }
    bool connect() {
        if(!readyPins() || !hw.pllLocked())return false;
        // CTS keeper, TX/RTS no pull, RX pull up. Keep BT_EN low until
        // the UART is configured and confirmed in non-loopback mode.
        constexpr uint32_t cfg[]={6,4,4,7};
        powered=true;
        hw.pinWrite(0xd004,0);
        hw.pinWrite(0xd000,0x3c0);
        if(hw.pin(0xd000)!=0x3c0 || hw.pin(0xd004)!=0)return false;
        for(unsigned i=0;i<4;++i) {
            hw.pinWrite((i+1)<<12,cfg[i]);
            if(hw.pin((i+1)<<12)!=cfg[i])return false;
        }
        hw.pinWrite(0xd004,2);
        hw.waitPower();
        const auto level=hw.pin(0xd004);
        return (level==2 || level==3) && hw.pllLocked();
    }
    bool disconnect() {
        if(!powered)return true;
        hw.pinWrite(0xd004,0);
        hw.delayUs(1000);
        if(hw.pin(0xd004)&2u)return false;
        for(unsigned i=1;i<=4;++i)hw.pinWrite(i<<12,1);
        hw.pinWrite(0xd000,1);
        hw.delayUs(10);
        return readyPins();
    }
    bool restore() {return !changed || update(orig);}
};

template<class Port>
struct SingleVersion {
    Port &port;
    bool attempted=false, sent=false;
    unsigned bytes=0;
    bool writeBytes(const uint8_t *p,size_t n) {
        constexpr uint8_t cmd[]={1,0,0xfc,1,0x19};
        if(attempted || n!=sizeof cmd)return false;
        for(unsigned i=0;i<n;++i)if(cmd[i]!=p[i])return false;
        attempted=true;
        sent=port.writeBytes(p,n);
        return sent;
    }
    bool readBytes(uint8_t *p,size_t n) {
        if(!sent || !port.readBytes(p,n))return false;
        bytes+=unsigned(n);
        return true;
    }
};

struct FirmwareTrial {
    bool inspect=false;
    LocalInfo info{};
    const uint8_t *patch=nullptr, *nvm=nullptr;
    size_t patchBytes=0,nvmBytes=0;
    uint32_t sentPatch=0,sentNvm=0;
    unsigned baudEvent=0;
    void (*switched)(unsigned,int)=nullptr;
    void (*pauseMs)(unsigned)=nullptr;
    QcaSocVersion after{};
    int rc=0;
    bool reset=false;
    // Only the UART owner may use this result, while the chip is still powered.
    bool linkReady=false;
    void beginAttempt() {
        linkReady=false;
        info={};
        sentPatch=sentNvm=0;
        after={};
        rc=0;
        reset=false;
    }
    void stop() {linkReady=false;}
};

// Inspect the authenticated BT54 NVM without mutating the source.
inline size_t baudIndex(const uint8_t *b,size_t n) {
    if(!b || n<4 || b[0]!=2 || n-4!=(size_t(b[1])|size_t(b[2])<<8|size_t(b[3])<<16))return 0;
    size_t slot=0;
    for(size_t i=4;i<n;) {
        if(n-i<12)return 0;
        unsigned tag=unsigned(b[i])|unsigned(b[i+1])<<8;
        size_t len=size_t(b[i+2])|size_t(b[i+3])<<8;
        i+=12;
        if(len>n-i)return 0;
        if(tag==17) {
            if(slot || len<3 || b[i+1]!=kQcaBaud115200)return 0;
            slot=i+1;
        }
        i+=len;
    }
    return slot;
}

template<bool Fast=false,class Port>
const char *tryFirmware(Port &port, const QcaSocVersion &v, FirmwareTrial &f) {
    f.beginAttempt();
    if(v.socId!=0x400c1211U || v.productId!=0x13u || v.romVer!=0x201u ||
       v.patchVer!=0x38e6u)return "identity";
    if(!f.patch || !f.nvm || !f.pauseMs || f.patchBytes!=152784 || f.nvmBytes!=6450)return "inputs";
    Wcn6855BtDriver<Port> d(port);
    size_t slot=0;
    if constexpr(Fast) {
        slot=baudIndex(f.nvm,f.nvmBytes);
        if(!slot)return "baud-nvm";
        f.rc=int(d.setOperatingBaud(f.pauseMs,f.baudEvent));
        if(f.switched)f.switched(f.baudEvent,f.rc);
        if(f.rc)return "baud-switch";
        QcaSocVersion check{};
        f.rc=int(d.probeSocVersion(check));
        if(f.rc || check.socId!=v.socId || check.productId!=v.productId ||
           check.romVer!=v.romVer || check.patchVer!=v.patchVer)return "baud-probe";
    }
    f.rc=int(d.downloadTlvImage(f.patch,f.patchBytes,f.sentPatch,f.pauseMs));
    if(f.rc)return "patch";
    f.pauseMs(30);
    f.rc=int(d.downloadTlvImage(f.nvm,f.nvmBytes,f.sentNvm,f.pauseMs,slot));
    if(f.rc)return "nvm";
    f.pauseMs(20);
    f.rc=int(d.hciReset());
    if(f.rc)return "reset";
    f.reset=true;
    f.pauseMs(100);
    f.rc=int(d.probeSocVersion(f.after));
    if(f.rc)return "readback";
    if(f.after.productId!=v.productId || f.after.socId!=v.socId ||
       f.after.romVer!=v.romVer || f.after.patchVer!=0x8674u)return "different";
    if(!f.inspect)return "loaded";
    f.rc=int(d.inspectLocal(f.info));
    if(f.rc)return "hci-fail";
    // M71 expects a dual-mode Qualcomm controller, not merely a valid H4 response.
    const auto &h=f.info;
    if(h.completed!=3 || h.status || !h.hci || !h.lmp || h.manufacturer!=0x1du ||
       !h.classic || !h.le || !h.aclBytes || !h.aclPackets) {
        f.rc=int(BtStatus::BadResponse);
        return "hci-profile";
    }
    f.linkReady=true;
    return "hci-ok";
}

struct VersionReport {
    FirmwareTrial *trial=nullptr;
    QcaSocVersion version{};
    unsigned bytes=0;
    bool sent=false;
};
template<class Port>
const char *versionOnly(Port &port,VersionReport &report) {
    report.version={};
    report.sent=false;
    report.bytes=0;
    SingleVersion<Port> once{port};
    Wcn6855BtDriver<SingleVersion<Port>> driver(once);
    auto rc=driver.probeSocVersion(report.version);
    report.bytes=once.bytes;
    report.sent=once.sent;
    return rc==BtStatus::Ok?"version":!once.sent?"tx":rc==BtStatus::BadResponse?"bad-reply":"rx";
}
} // namespace gaokun::bt
