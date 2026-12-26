// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunR3Support/GaokunUsbXhci.cpp 1821-2010, linux gcc-sc8280xp.c,
// phy-qcom-snps-femto-v2.c and dwc3-qcom.c. Only the internal MP block.
// Preserve the boot DMA route. Do not map the APPS SMMU or Type-C PHYs.
#include "GaokunUsb.h"
extern "C" int gaokun_cover_supply(void);
extern "C" void gaokun_usb_checkpoint(void);
namespace gkusb {
namespace {
struct Registers:Window {
    void write(unsigned off,uint32_t value) {
        if(!ptr || off%4 || off>=length)return;
        ptr[off/4]=value;
        __asm__ volatile("dsb sy":::"memory");
    }
    bool change(unsigned off,uint32_t mask,uint32_t value) {
        auto old=read(off);
        if(old==UINT32_MAX)return false;
        write(off,(old&~mask)|(value&mask));
        return (read(off)&mask)==(value&mask);
    }
    bool wait(unsigned off,uint32_t mask,uint32_t value)const {
        for(unsigned i=0;i<100;++i) {
            uint32_t v=read(off);
            if(v==UINT32_MAX)return false;
            if((v&mask)==value)return true;
            IOSleep(1);
        }
        return false;
    }
};
bool pulse(Registers &gcc,unsigned off,unsigned us) {
    if(gcc.read(off)&1 || !gcc.change(off,1,1))return false;
    IODelay(us);
    return gcc.change(off,1,0);
}
bool initPhy(Registers &p) {
    auto set=[&](unsigned off,unsigned mask,unsigned val){
        auto v=p.read(off);
        if(v==UINT32_MAX)return false;
        p.write(off,((v&255)&~mask)|(val&mask));
        return (p.read(off)&mask)==(val&mask);
    };
    if(!set(0x94,2,2) || !set(0x50,2,2))return false;
    IODelay(20);
    constexpr struct { unsigned off,mask,value; } init[]={
        {0x54,0x70,0},{0x58,0x20,0x20},{0xa0,3,2},{0x58,0x10,0x10},
        {0x60,1,1},{0x5c,1,1},{0x50,1,0},{0x84,0x50,0},{0x54,3,0},{0x80,255,0},
        {0x6c,255,0x63},{0x70,255,0xc7},{0x74,255,0x17},{0x78,255,3},
        {0x64,12,12},{0x3c,1,1},{0x54,12,8}
    };
    for(auto r:init)if(!set(r.off,r.mask,r.value))return false;
    IODelay(20);
    if(!set(0x50,2,0))return false;
    IODelay(20);
    return set(0x64,8,0) && set(0x94,2,0) && !(p.read(0x54)&4);
}
bool halted(const Registers &r) {
    return r.read(0)==0x01100020 && r.read(4)==0x06000340 &&
           r.read(8)==0x140000f1 && r.read(16)==mp.hcc &&
           r.read(20)==db && r.read(24)==0x1000 && r.read(0x28)==1 &&
           (r.read(cmd)&15)==0 && (r.read(sts)&(1|fatal))==1 &&
           !(r.read(crcr)&8) && r.read(0xc120)==0x33313130 &&
           (r.read(0xc110)&0x3800)==0x1000;
}
}
int prepareCoverHost() {
    Controller clocks;
    Registers gcc,core,qsc,phy[4];
    unsigned mask=0;
    if(!clocks.gcc.open(0x100000,0xac000) || !clocks.clocked(mp,mask) ||
       !gcc.open(0x100000,0xac000) || !core.open(mp.base,0xd000) ||
       !qsc.open(mp.base+0xf8800,0x400))return -101;
    for(unsigned i=0;i<4;i++)if(!phy[i].open(0x088e7000+0x1000*i,0x400))return -102;
    // #4679: HCH=1, CRR=0, BIOS ownership clear and OS semaphore set.
    // ERST and DCBAA may still be populated. Never dereference an inherited ring.
    const unsigned legacy=(mp.hcc>>16)*4;
    if(!halted(core) || (core.read(legacy)&0x010100ff)!=0x01000001)return -103;
    int rc=gaokun_cover_supply();
    if(rc)return rc;
    gaokun_usb_log("cover rails=7 ack=21");
    gaokun_usb_checkpoint();
    IOSleep(10);
    if(!clocks.clocked(mp,mask) || !halted(core) ||
       (core.read(legacy)&0x010100ff)!=0x01000001)return -104;
    constexpr unsigned branches[]={0xab010,0xab018,0xab01c,0xab084,0xab088,
                                   0x8c044,0x8c048,0x8c04c,0x8c050};
    if(!pulse(gcc,0xab000,200))return -105;
    IODelay(100);
    for(auto off:branches)if(!gcc.change(off,1,1) || !gcc.wait(off,0x80000000,0))return -106;
    if(!gcc.change(0xab060,3,2)||!gcc.change(0xab068,3,2))return -107;
    IODelay(50);
    if(!clocks.clocked(mp,mask) || !qsc.change(8,1<<8,1<<8))return -108;
    IODelay(200);
    if(!qsc.change(8,9,9)||!qsc.change(8,1<<9,0))return -109;
    IODelay(200);
    if(!qsc.change(8,1<<8,0)||!qsc.change(8,1<<24,1<<24))return -110;
    IODelay(50);
    // R35 GaokunUsbXhci.cpp:1892-1903: QSCRATCH Port 0..3 wake/IRQ enable
    {
        static const unsigned kPwrEv[4][3] = {
            {0x058u, 0x05cu, 0x024u}, {0x1dcu, 0x1e0u, 0x1f0u},
            {0x228u, 0x22cu, 0x230u}, {0x238u, 0x23cu, 0x240u},
        };
        for(unsigned idx=0;idx<4;++idx) {
            qsc.write(kPwrEv[idx][0], qsc.read(kPwrEv[idx][0]));
            qsc.write(kPwrEv[idx][1], qsc.read(kPwrEv[idx][1]) | 0x1028u);
            qsc.write(kPwrEv[idx][2], qsc.read(kPwrEv[idx][2]));
            qsc.write(0x020u, qsc.read(0x020u) | (1u << (12u + idx)));
        }
    }
    if(core.read(0xc120)!=0x33313130 || !core.change(0xc110,0x800,0x800))return -111;
    constexpr unsigned rst=1u<<31;
    for(unsigned i=0;i<4;i++)
        if(!core.change(0xc200+4*i,rst|0x3d48,rst|(9u<<10)))return -112;
    for(unsigned i=0;i<2;i++)
        if(!core.change(0xc2c0+4*i,rst|(1u<<17),rst))return -113;
    IODelay(100);
    for(unsigned i=0;i<4;i++) {
        if(!pulse(gcc,0x12008+4*i,150))return -114;
        IODelay(50);
        if(!initPhy(phy[i]))return -120-int(i);
    }
    gaokun_usb_log("cover phys=4 siddq=0");
    gaokun_usb_checkpoint();
    IODelay(100);
    for(unsigned i=0;i<4;i++)if(!core.change(0xc200+4*i,rst|0x140,0))return -124;
    for(unsigned i=0;i<2;i++)if(!core.change(0xc2c0+4*i,rst|(1u<<17),0))return -125;
    IOSleep(50);
    if(!core.change(0xc110,0x3835,0x1005))return -126;
    constexpr struct { unsigned off,val; } bus[]={
        {0xc100,0x2222000e},{0xc104,0x7f00},{0xc108,0},{0xc10c,0x00d00000},
        {0xc12c,0x0d014802},{0xc11c,0x81601808},{0xc630,0x8c80c8a0}
    };
    for(auto r:bus)core.write(r.off,r.val);
    if(!core.change(0xc60c,1u<<16,1u<<16) || core.read(0xc100)!=bus[0].val ||
       !core.wait(sts,1|fatal,1) || !halted(core))return -127;
    unsigned diff=0;
    for(unsigned i=0;i<sizeof(bus)/sizeof(bus[0]);++i)
        if(core.read(bus[i].off)!=bus[i].val)diff|=1u<<i;
    gaokun_usb_log("cover busDiff=%x gctl=%x qscratch=%x clocks=%x",
                   diff,core.read(0xc110),qsc.read(8),mask);
    if((core.read(legacy)&0x100ff)!=1 || !core.change(legacy,1u<<24,1u<<24))return -128;
    // No RUN/doorbell here. Return halted, without any inherited DMA rings.
    gaokun_usb_log("cover host halted, issuing HCRST");
    gaokun_usb_checkpoint();
    core.write(cmd,2);
    if(!core.wait(cmd,2,0)||!core.wait(sts,1|fatal,1)||!halted(core))return -129;
    if(core.readPair(dcbaa)||(core.readPair(crcr)&~1ull))return -130;
    for(unsigned i=0;i<3;++i) {
        const unsigned d=i*32;
        if((core.read(iman+d)&3)||(core.read(erstsz+d)&65535)||
           core.readPair(erstba+d)||(core.readPair(erdp+d)&~15ull))return -131;
    }
    return 0;
}
}
