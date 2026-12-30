// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <cassert>
#include <initializer_list>
#include <cstdint>
#include <cstdio>
#include <cstring>
static constexpr uint8_t kPowerBit = 128;
static int g_ponApid = 11;
static unsigned calls;
static int failAt = -1;
static uint8_t input;
constexpr unsigned kPonPpid = 0x13;
namespace gaokun_spmi {
constexpr unsigned kApidMapV5=0x900, kOwnerV5=0x700;
constexpr unsigned kVerV5Min=0x50000000, kVerV7Min=0x70000000;
struct Arb {
    bool ok = true;
    unsigned apids=512, version=kVerV5Min;
    uint32_t core[0x1100/4]={}, cnfg[0xf00/4]={};
};
static Arb g_arb;
static unsigned maps, released;
static bool missing, locked;
static bool lockEnter() { assert(!locked); locked=true; return true; }
static void lockLeave() { assert(locked); locked=false; }
static uint32_t pic[0x108/4];
struct Map {
    uintptr_t getVirtualAddress() { return reinterpret_cast<uintptr_t>(pic); }
    void release() { ++released; }
};
static Map *mapMmio(uint64_t base, uint64_t len) {
    assert(!locked && base==0xc6b0000 && len==0x4000);
    ++maps;
    static Map m;
    return missing ? nullptr : &m;
}
static int readObs8(int apid, uint8_t reg, uint8_t *out) {
    assert(apid==11);
    const uint8_t allowed[] = {0x10,0x11,0x12,0x13,0x15,0x18};
    const unsigned i=calls++;
    assert(i<6 && reg==allowed[i]);
    if (int(i)==failAt) return 1;
    *out=uint8_t(0x7f | (((input>>i)&1u)<<7));
    return 0;
}
}
static uint32_t armcpu_gaokun_wake_lines() { return 0xa07fff; }
#include "GaokunWake.inc"
int main() {
    using namespace gaokun_spmi;
    constexpr unsigned pon=kPonPpid<<8, irq=1u<<24;
    gWakeOwner=0;
    auto *entry=g_arb.core+kApidMapV5/4;
    auto *owner=g_arb.cnfg+kOwnerV5/4;
    entry[10]=irq|(pon+256);
    entry[11]=pon;
    inspectPonRoute();
    assert(gPonRoute.matches==1 && gPonRoute.receiver==-1 && !maps);
    entry[11]|=irq;
    entry[511]=pon|irq;owner[511]=3;
    inspectPonRoute();
    assert(gPonRoute.flagged==2 && gPonRoute.receiver==511 && gPonRoute.ee==3 && !maps);
    owner[511]=0;entry[511]=pon;
    inspectPonRoute();
    assert(gPonRoute.local==2 && !maps);
    entry[511]=0;
    g_arb.version=kVerV7Min;
    inspectPonRoute();
    assert(!maps && !gPonRoute.matches);
    g_arb.version=kVerV5Min;
    missing=true;
    inspectPonRoute();
    assert(maps==1 && !released && gPonRoute.access==-1 && gPonRoute.pending==-1);
    missing=false;
    pic[0x100/4]=0xfffffffeu;
    pic[0x104/4]=0xffffff80u;
    inspectPonRoute();
    assert(maps==2 && released==1 && gPonRoute.access==0 && gPonRoute.pending==128);
    assert(!gPonRoute.canInspect(-1,0) && !gPonRoute.canInspect(11,1));
    assert(!gPonRoute.canInspect(12,0) && gPonRoute.canInspect(11,0));
    char buf[384];
    uint32_t pdc[0x1004/4]={}, summary[13]={};
    for (unsigned v : {0u,0x0203ffu,0x020400u,0x020401u,0x020700u,0x030000u,0x0301ffu,0x030200u,0x040000u,~0u}) {
        for (unsigned cfg=0;cfg<16;cfg++) for (unsigned bank=0;bank<4;bank++) {
            pdc[0x1000/4]=v; pdc[0x114/4]=cfg; pdc[0x10/4]=bank;
            inspectPdc(pdc);
            const bool ok=v==0x020400 || (v>=0x020700 && v<0x040000);
            assert(gPdcVersion==v && gPdcType==(ok?int(cfg%8):-1));
            assert(gPdcEnabled==(ok?int(v>=0x030200 ? cfg/8 : bank/2):-1));
        }
    }
    for (unsigned slot=0;slot<3;slot++) for (unsigned i=0;i<32;i++) {
        summary[12]=1u<<i;
        sampleOwner(summary,slot);
        assert(gAccSamples[slot]==(i==5?3u:5u));
    }
    summary[12]=0; sampleOwner(summary,0);
    summary[12]=33; sampleOwner(summary,1);
    assert(gAccSamples[0]==1 && gAccSamples[1]==7 && gAccSamples[2]==5);
    puts("PASS PDC v2.4/v2.7/v3.0/v3.2 layout, unknown versions and EE0 group 12");
    assert(!wakeRead(buf,sizeof(buf)));
    gWakeOwner=0;
    for (unsigned i=0;i<64;i++) {
        calls=0;
        input=uint8_t(i);
        recordWake(0);
        assert(calls==6 && gWakeSamples[0]==(0x80ffffc0u|i));
    }
    calls=0; recordWake(1);
    calls=0; recordWake(2);
    const int len=wakeRead(buf,sizeof(buf));
    assert(len==int(strlen(buf)+1));
    assert(strstr(buf,"edge=1 group=1 bootcpu=1 prio=160 gate=0"));
    assert(strstr(buf,"down=1 up=1 errors=0"));
    assert(strstr(buf,"matches=1 local=1 flags=1 rx=11 ee=0 access=0 pending=128"));
    assert(maps==66 && released==65 && !locked);
    assert(!wakeRead(buf,8));
    for (failAt=0;failAt<6;++failAt) {
        calls=0;recordWake(1);
        assert(((gWakeSamples[1]>>6)&63u)==((1u<<failAt)-1));
    }
    assert(gWakeErrors==6);
    g_ponApid=-1;calls=0;recordWake(0);
    assert(!calls && !(gWakeSamples[0]&0xfff));
    puts("PASS power observation bits, inaccessible PMIC and read failures");
}
