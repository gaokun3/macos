// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunR3Support/GaokunUsbXhci.cpp 1821-2010, linux gcc-sc8280xp.c,
// phy-qcom-snps-femto-v2.c and dwc3-qcom.c. MP and external USB-C.
// Preserve the boot DMA route. Never change the APPS SMMU here.
#include <pexpert/pexpert.h>
#include "GaokunUsb.h"
extern "C" int gaokun_cover_supply(void);
extern "C" void gaokun_usb_checkpoint(void);
#if GK3_MAIN
namespace {
static bool dpBeginUsb(unsigned);
static void dpEndUsbPrepare(int rc,unsigned);
static unsigned dpIndex(uint32_t);
static bool dpRouteMatches(unsigned);
static bool dpWatchUsb(void *, bool (*)(void *), int (*)(void *,bool,unsigned,unsigned), unsigned &, unsigned);
}
#endif
extern "C" int gaokun_ec_usb_orientation(unsigned,unsigned *) __attribute__((weak_import));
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

namespace {
struct QmpWrite { unsigned off; uint8_t value; };
constexpr unsigned kGccBase=0x100000, kGccSpan=0xc0000;
constexpr unsigned kQmpBase[2]={0x088eb000,0x08903000};
constexpr unsigned kQscrBase[2]={0x0a6f8800,0x0a8f8800};
constexpr unsigned kGccPhy[2]={0x0f000,0x10000};
constexpr unsigned kGccRef[2]={0x8c02c,0x8c010};
// sc8280xp.dtsi: usb_0_qmpphy resets = GCC_USB3_PHY_PRIM_BCR (0x50000),
// GCC_USB4_DP_PHY_PRIM_BCR (0x4a008); usb_1_qmpphy = GCC_USB3_PHY_SEC_BCR
// (0x5000c), GCC_USB4_1_DP_PHY_PRIM_BCR (0xb9020).
constexpr unsigned kGccBcrPhy[2]={0x50000,0x5000c};
constexpr unsigned kGccBcrCom[2]={0x4a008,0xb9020};

// sc8280xp_usb43dp_phy_cfg from the pinned Linux tree.  The PCS table keeps
// the SC8280XP values, rather than the newer X1E tuning values.
constexpr QmpWrite kSerdes[]={
    {0x010,0x01},{0x01c,0x31},{0x020,0x01},{0x024,0xfd},{0x028,0x0d},
    {0x030,0xfd},{0x034,0x0d},{0x050,0x0a},{0x074,0x02},{0x078,0x02},
    {0x07c,0x16},{0x080,0x16},{0x084,0x36},{0x088,0x36},{0x094,0x1a},
    {0x0a4,0x04},{0x0ac,0x14},{0x0b0,0x34},{0x0b4,0x34},{0x0b8,0x82},
    {0x0bc,0x04},{0x0c0,0x01},{0x0c4,0x04},{0x0c8,0x01},{0x0cc,0x55},
    {0x0d0,0xd5},{0x0d4,0x05},{0x0d8,0x55},{0x0dc,0xd5},{0x0e0,0x05},
    {0x10c,0x02},{0x110,0xd4},{0x114,0x00},{0x118,0xd4},{0x11c,0x00},
    {0x158,0x13},{0x15c,0x00},{0x168,0x0a},{0x16c,0x04},{0x174,0x60},
    {0x17c,0x76},{0x058,0xff},{0x0ec,0x20},{0x0f4,0x20},{0x124,0x00},
    {0x134,0x01},{0x184,0x0a}
};
constexpr QmpWrite kTx[]={
    {0x078,0x05},{0x07c,0xc2},{0x080,0x10},{0x030,0x1f},{0x034,0x0a}
};
constexpr QmpWrite kRx[]={
    {0x1ec,0x04},{0x1f4,0x0e},{0x1e8,0x00},
    {0x228,0xd2},{0x22c,0xd2},{0x230,0xdb},{0x234,0x21},
    {0x238,0x3f},{0x23c,0x80},{0x240,0x45},{0x244,0x00},
    {0x248,0x6b},{0x24c,0x63},{0x250,0xb6},{0x254,0x23},
    {0x258,0x35},{0x25c,0x30},{0x260,0x8e},{0x264,0x00},
    {0x130,0x00},{0x138,0x80},{0x140,0x1b},{0x294,0x38},
    {0x0bc,0x15},{0x088,0x0a},{0x13c,0x7c},{0x198,0x00},
    {0x1a0,0x0d},{0x178,0x00},{0x154,0x45},{0x1bc,0x09},
    {0x0a4,0x09},{0x0b4,0x05},{0x310,0x3f}
};
constexpr QmpWrite kPcs[]={
    {0x190,0xe7},{0x194,0x03},{0x0c4,0xc4},{0x0c8,0x89},
    {0x0cc,0x20},{0x0d8,0x13},{0x0dc,0x21},{0x188,0x33},
    {0x1b0,0x0a},{0x1c0,0xd4},{0x1c4,0x30},{0x1d0,0x0c},
    {0x1dc,0x4b},{0x1ec,0x10}
};
// V5 USB3-specific PCS registers live at usb3_pcs_usb (0x1700), not pcs (0x1400).
// Keeping them off 0x1400 avoids aliasing PCS_SW_RESET (0x1400+0) and properly
// programs LFPS / Gen2 RXEQ DFE / POWER_STATE_CONFIG1 on 0x1700.
constexpr QmpWrite kPcsUsb[]={{0x018,0xf8},{0x03c,0x07},{0x000,0x68}};
static_assert([]() constexpr {
    for(auto r:kPcs) if(!r.off)return false;
    return true;
}(), "PCS setup cannot release SW_RESET");
constexpr unsigned kSwReset=0x04, kPowerDown=0x08, kTypec=0x10,
                   kResetOverride=0x1c, kPhyMode=0x00, kSwi=0x0c;
constexpr unsigned kPcsReset=0x000, kPcsStatus=0x014,
                   kPcsPowerDown=0x040, kPcsStart=0x044;
constexpr unsigned kPhystatus=1u<<6;
constexpr unsigned kUsb3Mode=1u, kSwUsb3Reset=1u<<2, kSwUsb3ResetMux=1u<<3,
                   kSwPortselectMux=1u<<1, kSwPortselectVal=1u;

bool qwrite(Window &w,unsigned off,uint32_t value) {
    if(!w.ptr || (off&3) || off>=w.length)return false;
    w.ptr[off/4]=value;
    __asm__ volatile("dsb sy":::"memory");
    return true;
}
bool qset(Window &w,unsigned off,uint32_t bits) {
    uint32_t value=w.read(off);
    return value!=UINT32_MAX && qwrite(w,off,value|bits);
}
bool qclear(Window &w,unsigned off,uint32_t bits) {
    uint32_t value=w.read(off);
    return value!=UINT32_MAX && qwrite(w,off,value&~bits);
}
bool qwait(Window &w,unsigned off,uint32_t mask,uint32_t value,unsigned n=500) {
    for(unsigned i=0;i<n;++i) {
        uint32_t v=w.read(off);
        if(v!=UINT32_MAX && (v&mask)==value)return true;
        IODelay(10);
    }
    return false;
}
bool ecOrientation(unsigned index,unsigned &state) {
    state=UINT32_MAX;
    if(!gaokun_ec_usb_orientation)return false;
    unsigned value=UINT32_MAX;
    if(gaokun_ec_usb_orientation(index,&value) || (value!=1u && value!=3u))return false;
    state=value;
    return true;
}
bool qmpMap(Window &qmp,unsigned index,bool readOnly) {
    return index<2 && qmp.open(kQmpBase[index],0x4000,readOnly);
}
bool qmpResetBcr(Window &gcc,unsigned index) {
    if(index>=2)return false;
    if(!qset(gcc,kGccBcrPhy[index],1u))return false;
    const bool asserted=qset(gcc,kGccBcrCom[index],1u);
    IODelay(20);
    const bool phy=qclear(gcc,kGccBcrPhy[index],1u);
    const bool com=asserted && qclear(gcc,kGccBcrCom[index],1u);
    if(!phy || !com)return false;
    IODelay(20);
    return !(gcc.read(kGccBcrPhy[index])&1u) && !(gcc.read(kGccBcrCom[index])&1u);
}
bool qmpOrientation(Window &qmp,unsigned state) {
    const uint32_t value=kSwPortselectMux|((state&2u)?kSwPortselectVal:0u);
    const auto old=qmp.read(kTypec);
    // Gaokun's QMP bridge can mirror the low byte across all four lanes
    // (0x02020202 for normal). Only SW_PORTSELECT_MUX/VAL are ours.
    if(old==UINT32_MAX || !qwrite(qmp,kTypec,(old&~3u)|value))return false;
    const auto actual=qmp.read(kTypec);
    return actual!=UINT32_MAX && (actual&3u)==value;
}
bool qmpInit(Window &gcc,unsigned index,Window &qmp,unsigned state,unsigned *failStep=nullptr) {
    auto fail=[&](unsigned s){ if(failStep)*failStep=s; return false; };
    const unsigned txa=0x400, rxa=0x600, txb=0xa00, rxb=0xc00,
                   serdes=0x1000, pcs=0x1400, pcsUsb=0x1700;
    const unsigned allResets=(1u<<1)|(1u<<0)|kSwUsb3ResetMux|kSwUsb3Reset|(1u<<5)|(1u<<4);
    if(!qmpResetBcr(gcc,index))return fail(1);
    if(!qset(qmp,kPowerDown,1u) || !qset(qmp,kResetOverride,allResets))return fail(2);
    if(!qmpOrientation(qmp,state))return fail(3);
    if(!qwrite(qmp,kPhyMode,kUsb3Mode) ||
       !qclear(qmp,kResetOverride,kSwUsb3ResetMux|kSwUsb3Reset) ||
       !qclear(qmp,kSwi,0x03) || !qclear(qmp,kSwReset,1u))return fail(4);
    if(!qset(qmp,pcs+kPcsPowerDown,1u))return fail(5);
    for(auto r:kSerdes)if(!qwrite(qmp,serdes+r.off,r.value))return fail(6);
    for(auto r:kTx)if(!qwrite(qmp,txa+r.off,r.value)||!qwrite(qmp,txb+r.off,r.value))return fail(6);
    for(auto r:kRx)if(!qwrite(qmp,rxa+r.off,r.value)||!qwrite(qmp,rxb+r.off,r.value))return fail(6);
    // Separate A/B: never enable the upstream tuning implicitly.
    unsigned tune=0;
    PE_parse_boot_argn("gk-pcs",&tune,sizeof(tune));
    for(auto r:kPcs) {
        unsigned v=r.value;
        if(tune==1) {
            // torvalds/linux a79543c10b20 sc8280xp_usb43dp_pcs_tbl
            switch(r.off) {
                case 0x0c4:v=0xd0;break;
                case 0x0c8:v=0x07;break;
                case 0x188:v=0xaa;break;
                case 0x1c0:v=0x88;break;
                case 0x1c4:v=0x13;break;
            }
        }
        if(!qwrite(qmp,pcs+r.off,v))return fail(6);
    }
    for(auto r:kPcsUsb)if(!qwrite(qmp,pcsUsb+r.off,r.value))return fail(6);
    gaokun_usb_log("GK3USBC-PCS c%u pcsusb tune=%u",index,unsigned(tune==1));
    IODelay(20);
    if(!qclear(qmp,pcs+kPcsReset,1u) || !qset(qmp,pcs+kPcsStart,3u))return fail(7);
    if(!qwait(qmp,pcs+kPcsStatus,kPhystatus,0,3000))return fail(8);
    return true;
}
// QMP V5 latches TYPEC_CTRL only across a COM/PCS reset cycle (matching Linux
// phy-qcom-qmp-combo.c qmp_combo_typec_switch_set).
bool qmpReinitOrientation(Window &gcc,unsigned index,Window &qmp,unsigned state,unsigned *failStep=nullptr) {
    constexpr unsigned pcs=0x1400;
    (void)qset(qmp,pcs+kPcsReset,1u);
    (void)qclear(qmp,pcs+kPcsStart,3u);
    (void)qclear(qmp,pcs+kPcsPowerDown,1u);
    (void)qclear(qmp,kPowerDown,1u);
    (void)qset(qmp,kSwReset,1u);
    return qmpInit(gcc,index,qmp,state,failStep);
}
// Track only the branch enables acquired by this call. Never power-cycle
// the DWC3 GDSC or change shared NoC votes under a working USB2 host.
struct ClockVotes {
    Window &gcc;
    unsigned acquired[4]{}, count=0;
    bool enable(unsigned off,bool pipe=false) {
        const auto old=gcc.read(off);
        if(old==UINT32_MAX)return false;
        if(!(old&1u)) {
            if(count>=4 || !qwrite(gcc,off,old|1u))return false;
            acquired[count++]=off;
        }
        // SC8280XP PIPE is BRANCH_HALT_DELAY. The PHY supplies this
        // clock, so polling CLK_OFF before PCS_START can deadlock.
        if(pipe) {
            IODelay(10);
            const auto v=gcc.read(off);
            return v!=UINT32_MAX && (v&1u);
        }
        return qwait(gcc,off,(1u<<31)|1u,1u);
    }
    ~ClockVotes() {
        while(count)qclear(gcc,acquired[--count],1u);
    }
};

bool freeSsLane(const Window &core) {
    // PORTSC2 is the SuperSpeed companion. Never flip a live, training,
    // resetting or suspended link, even if PED is temporarily zero.
    const auto p=core.read(portsc(2));
    const unsigned pls=(p>>5)&15u;
    return (p&((1u<<31)|(1u<<4)|(1u<<3)|3u))==0 && (pls==5 || pls==4);
}
bool usbHost(const Window &core) {
    return core.read(0xc120)==0x33313130u && (core.read(0xc110)&0x3800)==0x1000 &&
           core.read(4)==0x02000340 && !(core.read(sts)&fatal);
}
bool selectPipe(Window &scratch,unsigned value) {
    constexpr unsigned disable=1u<<8,sel=9;
    const auto old=scratch.read(8);
    if(old==UINT32_MAX || (old&disable))return false;
    if((old&sel)==value)return true;
    if(!qwrite(scratch,8,old|disable))return false;
    IODelay(100);
    const auto wanted=(old&~sel)|value;
    qwrite(scratch,8,wanted|disable);
    IODelay(100);
    qwrite(scratch,8,wanted);
    return (scratch.read(8)&(disable|sel))==value;
}
}

static int prepareExternalUsbCImpl(unsigned index,Window &core,char *diag,size_t diagLen) {
    if(index>=2 || !usbHost(core) || (core.read(cmd)&3u) || !(core.read(sts)&1u))return -1;
    Window gcc,qmp,scratch;
    if(!gcc.open(kGccBase,kGccSpan,false) ||
       !scratch.open(kQscrBase[index],0x400,false))return -2;
    const auto b=kGccPhy[index];
    const auto pipe=core.read(0xc2c0),gctl0=core.read(0xc110),guctl10=core.read(0xc11c);
    const auto oldSel=scratch.read(8),mux=gcc.read(b+0x60),mux64=gcc.read(b+0x64);
    const auto resetPhy=gcc.read(kGccBcrPhy[index]),resetCom=gcc.read(kGccBcrCom[index]);
    if(resetPhy==UINT32_MAX || resetCom==UINT32_MAX)return -3;
    const unsigned bcrPhy=resetPhy&1u,bcrCom=resetCom&1u;
    if(pipe==UINT32_MAX || gctl0==UINT32_MAX || guctl10==UINT32_MAX ||
       oldSel==UINT32_MAX || mux==UINT32_MAX || mux64==UINT32_MAX ||
       (oldSel&0x100) || ((mux&3u)!=0 && (mux&3u)!=2))return -3;
    ClockVotes votes{gcc};
    if(!votes.enable(b+0x54) || !votes.enable(kGccRef[index]) ||
       !votes.enable(b+0x58) || !qmpMap(qmp,index,false))return -4;
    const unsigned offsets[]={kPhyMode,kTypec,kPowerDown,kResetOverride,kSwi,kSwReset,
                             0x1400+kPcsPowerDown,0x1400+kPcsReset,0x1400+kPcsStart};
    unsigned saved[sizeof(offsets)/sizeof(offsets[0])]{};
    for(unsigned i=0;i<sizeof(saved)/sizeof(saved[0]);i++) {
        saved[i]=qmp.read(offsets[i]);
        if(saved[i]==UINT32_MAX)return -5;
    }
    if(saved[0]&6u)return -6; // DP / USB4 owns the combo block
    unsigned state=0;
    const bool hasEc=ecOrientation(index,state);
    if(!hasEc)state=(saved[1]&1u)?3u:1u;
    const bool running=!bcrPhy && !bcrCom && (saved[8]&3u)==3u && !(saved[7]&1u) &&
                       !(qmp.read(0x1400+kPcsStatus)&kPhystatus);
    const bool inherited=running && (saved[0]&kUsb3Mode);
    const bool ready=inherited && !(oldSel&9u) && !(mux&3u) && !(mux64&3u) &&
                     !(pipe&((1u<<31)|(1u<<17)));
    const bool idle=freeSsLane(core);
    const bool needReinit=inherited && idle && idleCompanion(core.read(portsc(1))) && hasEc &&
        (saved[1]&3u)!=(kSwPortselectMux|(state>>1));
    if(!ready && (!idle || !idleCompanion(core.read(portsc(1)))))return -7;
    if(!votes.enable(b+0x5c,true))return -8;
    auto applyGen1=[&]() {
        unsigned gen1=0;
        if(!PE_parse_boot_argn("gaokun-usbc-gen1",&gen1,sizeof(gen1)) || gen1!=1)return 0;
        if(!freeSsLane(core))return -1;
        const auto llu=core.read(0xd024);
        if(llu==UINT32_MAX || !qwrite(core,0xd024,llu|(1u<<10)))return -1;
        const auto v=core.read(0xd024);
        return v!=UINT32_MAX && (v&(1u<<10)) ? 1 : -1;
    };
    if(ready && !needReinit) {
        const int gen=applyGen1();
        votes.count=0;
        if(diag && diagLen)
            snprintf(diag,diagLen,"inh,ori=%u,ec=%u,gen1=%d",saved[1]&1u,unsigned(hasEc),gen);
        return 0;
    }
    // Don't replace the working UTMI source until the PHY reports ready.
    // Match Linux dwc3_ss_phy_setup + QcomDwc3 host quirks: clear
    // PHYSOFTRST/UX_EXIT_PX/DEPOCHANGE/SUSPHY, assert DISRXDETINP3, disable
    // SS/HS/FSLS park mode, and keep USB2 PHY awake across CORESOFTRESET.
    constexpr unsigned kU2phyMask=(1u<<31)|(1u<<8)|(1u<<6);
    const auto u2phy0=core.read(0xc200);
    const unsigned wantedU2phy=(u2phy0!=UINT32_MAX) ? (u2phy0&~kU2phyMask) : 0u;
    auto u2phySettled=[&](unsigned want) {
        for(unsigned t=0;t<20u;++t) {
            if(((core.read(0xc200)^want)&kU2phyMask)==0u)return true;
            IODelay(50);
        }
        return ((core.read(0xc200)^want)&kU2phyMask)==0u;
    };
    const unsigned wantedPipe=(pipe&~((1u<<31)|(1u<<27)|(1u<<18)|(1u<<17)))|(1u<<28);
    const unsigned wantedGctl=(gctl0&~((3u<<12)|(1u<<11)|(3u<<4)|(1u<<3)))|
                              (1u<<12)|(1u<<2)|1u;
    const unsigned wantedGuctl1=(guctl10&~(1u<<26))|(1u<<17)|(1u<<16)|(1u<<15)|(1u<<10);
    int rc=-9;
    unsigned failStep=0;
    const bool phyOk=needReinit ? qmpReinitOrientation(gcc,index,qmp,state,&failStep) :
        (inherited || qmpInit(gcc,index,qmp,state,&failStep));
    if(phyOk) {
        rc=-10;
        // Pulse GCTL.CORESOFTRESET + both PHYSOFTRSTs across the
        // UTMI->PIPE clock switch so DWC3 SS/HS MACs lock cleanly.
        (void)qwrite(core,0xc110,gctl0|(1u<<11));
        if(u2phy0!=UINT32_MAX) (void)qwrite(core,0xc200,wantedU2phy|(1u<<31));
        (void)qwrite(core,0xc2c0,wantedPipe|(1u<<31));
        IODelay(100);
        if(qclear(gcc,b+0x64,3u) && !(gcc.read(b+0x64)&3u) &&
           qclear(gcc,b+0x60,3u) && !(gcc.read(b+0x60)&3u) &&
           selectPipe(scratch,0) &&
           (u2phy0==UINT32_MAX || (qwrite(core,0xc200,wantedU2phy) && u2phySettled(wantedU2phy))) &&
           qwrite(core,0xc2c0,wantedPipe) &&
           !((core.read(0xc2c0)^wantedPipe)&((1u<<31)|(1u<<17)))) {
            IOSleep(10);
            (void)qwrite(core,0xc110,wantedGctl);
            IOSleep(10);
            for(unsigned t=0;t<50u && (core.read(sts)&(1u<<11));++t) IOSleep(1);
            if(usbHost(core) && (core.read(sts)&1u) && !(core.read(0xc110)&(1u<<11)) &&
               qwrite(core,0xc11c,wantedGuctl1) &&
               !((core.read(0xc11c)^wantedGuctl1)&((1u<<26)|(1u<<17)|(1u<<16)|(1u<<15)|(1u<<10)))) {
                const int gen=applyGen1();
                votes.count=0;
                if(diag && diagLen)
                    snprintf(diag,diagLen,"pcs=%s,ori=%u,ec=%u,gen1=%d,g=%x,u=%x,p=%x",
                             inherited && !needReinit ? "reuse" : "pcsusb",
                             (state>>1)&1u,unsigned(hasEc),gen,gctl0,guctl10,pipe);
                gaokun_usb_log("GK3USBC-QMP c%u ready ori=%u",index,(state>>1)&1u);
                return 0;
            }
            failStep=9;
        }
        if(u2phy0!=UINT32_MAX) qwrite(core,0xc200,u2phy0);
        qwrite(core,0xc2c0,pipe);
        qwrite(core,0xc110,gctl0);
        qwrite(core,0xc11c,guctl10);
        qwrite(gcc,b+0x60,mux);
        qwrite(gcc,b+0x64,mux64);
        selectPipe(scratch,oldSel&9u);
    }
    if(diag && diagLen)
        snprintf(diag,diagLen,"s=%u,st=%x,tc=%x,m=%x,bcr=%u%u,ec=%u",
                 failStep,qmp.read(0x1400+kPcsStatus),qmp.read(kTypec),saved[0],bcrPhy,bcrCom,unsigned(hasEc));
    // Recover control state. Analogue tuning tables are not read back.
    for(unsigned i=sizeof(saved)/sizeof(saved[0]);i>0;--i)
        qwrite(qmp,offsets[i-1],saved[i-1]);
    qwrite(gcc,kGccBcrPhy[index],resetPhy);
    qwrite(gcc,kGccBcrCom[index],resetCom);
    if(gcc.read(kGccBcrPhy[index])!=resetPhy || gcc.read(kGccBcrCom[index])!=resetCom ||
       core.read(0xc110)!=gctl0 || core.read(0xc11c)!=guctl10 ||
       (scratch.read(8)&0x109u)!=(oldSel&0x109u) || (gcc.read(b+0x60)&3u)!=(mux&3u) ||
       (gcc.read(b+0x64)&3u)!=(mux64&3u) ||
       core.read(0xc2c0)!=pipe ||
       (u2phy0!=UINT32_MAX && !u2phySettled(u2phy0)))return -12;
    return rc;
}

// Claim before clock votes or resets. Covers both inherited and cold PHY success.
int prepareExternalUsbC(unsigned index,Window &core,char *diag,size_t diagLen) {
#if GK3_MAIN
    if(index>=2u || !dpBeginUsb(index)) return -6;
#endif
    const int rc=prepareExternalUsbCImpl(index,core,diag,diagLen);
#if GK3_MAIN
    dpEndUsbPrepare(rc,index);
#endif
    return rc;
}

#if GK3_MAIN
// The selected connector watcher is the sole user of these callbacks. Don't halt xHCI or
// touch PORTSC, DMA routing, or the USB2 PHY when handing off the SS lanes.
static bool dpUsbIdle(void *ctx) {
    auto &core=*static_cast<Window *>(ctx);
    return usbHost(core) && (core.read(cmd)&3u)==1u &&
           !(core.read(sts)&(1u|fatal|(1u<<11))) &&
           idleCompanion(core.read(portsc(1))) && freeSsLane(core);
}
// 0: completed, 1: no write / restored USB, -1: quarantine.
static int dpUsbTransition(void *ctx,bool park,unsigned state,unsigned route) {
    Window gcc,qmp;
    const unsigned index=dpIndex(route);
    if(!gcc.open(kGccBase,kGccSpan,false) || !qmpMap(qmp,index,false) ||
       (gcc.read(kGccBcrPhy[index])&1u) || (gcc.read(kGccBcrCom[index])&1u) ||
       (qmp.read(kPhyMode)&7u)!=kUsb3Mode)return 1;
    const unsigned ctl=qmp.read(kTypec);
    if(ctl==UINT32_MAX || !dpUsbIdle(ctx))return 1;
    constexpr unsigned reset=0x1400+kPcsReset, start=0x1400+kPcsStart;
    if(park) {
        const unsigned rst=qmp.read(reset),run=qmp.read(start);
        if((rst&1u) || run==UINT32_MAX || (run&3u)!=3u)return 1;
        if(!dpRouteMatches(route))return 1;
        if(qset(qmp,reset,1u) && qclear(qmp,start,3u) &&
           qwait(qmp,reset,1u,1u) && qwait(qmp,start,3u,0u))return 0;
        // Abort a partial park without retuning the lanes.
        if(!qwrite(qmp,reset,rst) || !qwrite(qmp,start,run) ||
           !qwait(qmp,0x1400+kPcsStatus,kPhystatus,0u,3000))return -1;
        return 1;
    }
    unsigned fresh=0,step=0;
    if(!state)state=1u|((ctl&1u)<<1);
    else if(!ecOrientation(index,fresh) || fresh!=state)return 1;
    if(!dpUsbIdle(ctx) || !dpRouteMatches(route))return 1;
    if(!qmpReinitOrientation(gcc,index,qmp,state,&step))return -1;
    const unsigned actual=qmp.read(kTypec);
    return actual!=UINT32_MAX && (actual&3u)==(kSwPortselectMux|(state>>1)) &&
           (qmp.read(kPhyMode)&7u)==kUsb3Mode ? 0 : -1;
}
#endif

// Each external nub owns one watcher. Never infer a failed USB3 link
// from USB2 traffic (a mouse or a HS disk may be working normally).
void serviceExternalUsbC(unsigned index,Window &core,unsigned &attempted) {
#if GK3_MAIN
    if(!dpWatchUsb(&core,dpUsbIdle,dpUsbTransition,attempted,index)) return;
#endif
    if(index>=2 || !usbHost(core) || (core.read(cmd)&3u)!=1u || (core.read(sts)&1u))return;
    unsigned state=0;
    if(!ecOrientation(index,state)) {
        if(freeSsLane(core) && !(core.read(portsc(1))&1u))attempted=0;
        return;
    }
    if(state==attempted || !freeSsLane(core))return;
    // Allow QMP SuperSpeed orientation switch even when the companion USB2
    // port is active (e.g. a flipped USB-C dock/hub brings up its USB2.1 hub
    // on p1 immediately while p2 waits for the right SuperSpeed lane).
    // qmpReinitOrientation only resets the QMP SS PHY and never touches USB2.
    Window gcc,qmp;
    if(!gcc.open(kGccBase,kGccSpan,false) ||
       (gcc.read(kGccBcrPhy[index])&1u) || (gcc.read(kGccBcrCom[index])&1u) ||
       !qmpMap(qmp,index,false) || (qmp.read(kPhyMode)&7u)!=kUsb3Mode)return;
    const auto ctl=qmp.read(kTypec);
    if(ctl==UINT32_MAX)return;
    const unsigned wanted=kSwPortselectMux|(state>>1);
    if((ctl&3u)==wanted) { attempted=state; return; }
    unsigned fresh=0,step=0;
    if(!ecOrientation(index,fresh) || fresh!=state || !freeSsLane(core) ||
       (qmp.read(kPhyMode)&7u)!=kUsb3Mode || (core.read(cmd)&3u)!=1u ||
       (core.read(sts)&(fatal|1u)))return;
    attempted=state; // one attempt per direction, no reset loop on timeout
    if(qmpReinitOrientation(gcc,index,qmp,state,&step)) {
        gaokun_usb_log("GK3USBC-QMP c%u switched pcs=pcsusb ori=%u",index,state>>1);
        return;
    }
    // Best effort restore only while no link or alternate mode took over.
    const bool restored=freeSsLane(core) && (qmp.read(kPhyMode)&7u)==kUsb3Mode &&
        qmpInit(gcc,index,qmp,(ctl&1u)?3u:1u);
    gaokun_usb_log("GK3USBC-QMP c%u switch failed step=%u restored=%u",
                   index,step,unsigned(restored));
}
}

#if GK3_MAIN
#include "GaokunDpKernel.inc"
#endif
