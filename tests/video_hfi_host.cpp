// SPDX-License-Identifier: GPL-2.0-only
#include "GaokunVideoHfi.h"
#include <cassert>
#include <cstdio>
#include <cstring>

using namespace gaokun::video;
alignas(4096) static uint8_t bytes[0x400000];
static uint32_t *ring(unsigned n) {
    return reinterpret_cast<uint32_t *>(bytes+sizeof(qcom_iris_queue_table)+n*QCOM_IRIS_IFACEQ_QUEUE_SIZE);
}
enum Mode { Good, Missing, Short, BadId, Rejected, Watchdog, Fatal, ShortEvent,
            ShortVersion, EmptyVersion, WrongProperty, ShortInit, ShortEnd,
            StaleEnd, EarlyEnd, RejectLastEnd, MissingEnd, RejectEncOpen, WrongEncId, RejectEncEnd, NoEncEnd };
static Mode mode;
static unsigned calls,interframe;

static uint32_t readReg(void *,uint32_t off) {
    assert(off==0xb000c);
    return mode==Watchdog ? 8 : 4;
}
static void writeReg(void *,uint32_t off,uint32_t value) {
    assert(value==1);
    if (off==0xa001c) return;
    assert(off==0xa0150);
    auto *h = reinterpret_cast<qcom_iris_queue_table *>(bytes)->q_hdr;
    const auto *cmd = ring(0)+h[0].read_idx;
    assert(cmd[0]==4*(h[0].write_idx-h[0].read_idx));
    h[0].read_idx=h[0].write_idx;
    if (cmd[1]==0x10005) {
        assert(calls==2 && cmd[0]==20 && cmd[2]==1 && cmd[3]==5 && cmd[4]==1);
        ++interframe;
        return;
    }
    if ((mode==NoEncEnd && calls==7) || mode==Missing || (mode==MissingEnd && calls==5)) return;
    uint32_t *p = ring(1)+h[1].write_idx;
    p[0]=16;
    switch (calls++) {
    case 0:
        assert(cmd[0]==12 && cmd[1]==0x10001 && cmd[2]==1);
        p[1]=0x20001;
        if (mode==Short) p[0]=12;
        if (mode==ShortEvent) {p[0]=20; p[1]=0x21001;}
        if (mode==Fatal) {p[0]=24; p[1]=0x21001; p[3]=1; p[4]=9;}
        break;
    case 1:
        assert(cmd[0]==16 && cmd[1]==0x10006 && cmd[2]==1 && cmd[3]==6);
        p[0]=144; p[1]=0x2000a; p[2]=1; p[3]=6;
        if (mode!=EmptyVersion) memcpy(p+4,"test VPU",9);
        if (mode==ShortVersion) p[0]=140;
        if (mode==WrongProperty) p[3]=7;
        break;
    case 2: case 4: case 6: {
        // Check independent wire values, not the serializer's own macros.
        const unsigned sid=(calls-1)/2;
        assert(cmd[0]==20 && cmd[1]==0x10007 && cmd[2]==sid);
        assert(cmd[3]==(sid==3 ? 1u : 2u));
        assert(cmd[4]==(sid%2 ? 2u : 0x2000u));
        p[0]=mode==ShortInit ? 16 : 20;
        p[1]=mode==EarlyEnd ? 0x20007 : 0x20006;
        p[2]=mode==BadId ? 0x100 : sid;
        p[3]=mode==Rejected ? 0x101 : 0;
        if(sid==3 && mode==RejectEncOpen) p[3]=0x101;
        if(sid==3 && mode==WrongEncId) p[2]=1;
        break;
    }
    case 3: case 5: case 7:
        assert(cmd[0]==12 && cmd[1]==0x10008 && cmd[2]==(calls-2)/2);
        p[1]=0x20007; p[2]=cmd[2];
        if (mode==ShortEnd) p[0]=12;
        if (mode==RejectEncEnd && calls==8) p[3]=0x101;
        if (mode==StaleEnd && calls==6) p[2]=1;
        if (mode==RejectLastEnd && calls==6) p[3]=0x101;
        break;
    default: assert(false);
    }
    h[1].write_idx+=p[0]/4;
}
static int run(Mode m, unsigned stage = 6, bool hw = false) {
    mode=m;
    calls=0;
    const qcom_iris_vpu_io io{nullptr,readReg,writeReg,[](void *,unsigned) {}};
    BootReport report{};
    report.dec.mode=hw ? 3u : 0;
    interframe=0;
    gen1::iris_core core{&io,{bytes,0x25800000},&report,{}};
    memset(bytes,0,sizeof(bytes));
    qcom_iris_queues_init(&core.q,nullptr);
    const int result=gen1::probe(core,stage);
    assert(interframe==unsigned(hw && m==Good));
    assert(report.dec.mode==(hw ? (m==Good ? 7u : 3u) : 0u));
    if (m==Good) {
        assert(report.replies==(stage==5 ? 2u : 6u) && report.replies==calls);
        assert(!strcmp(report.version,"test_VPU") && report.phase==(stage==5 ? 8u : 10u));
        assert(report.sessions==(stage==5 ? 0u : 2u));
    } else if (m==RejectLastEnd || m==StaleEnd || m==MissingEnd) {
        assert(report.phase==10 && report.sessions==1 && calls==(m==MissingEnd ? 5u : 6u));
    } else assert(!report.sessions);
    return result;
}
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
static void checkEnc(Mode m,int expected) {
    mode=m;calls=interframe=0;
    const qcom_iris_vpu_io io{nullptr,readReg,writeReg,[](void *,unsigned) {}};
    BootReport report{};
    gen1::iris_core core{&io,{bytes,0x25800000},&report,{}};
    memset(bytes,0,sizeof(bytes));
    qcom_iris_queues_init(&core.q,nullptr);
    assert(gen1::session(core,3,HFI_VIDEO_CODEC_H264,gen1::H264_ENCODER)==-173);
    report.encoderProbe=report.separate=true;
    assert(gen1::probe(core,6)==expected);
    assert(report.sessions==2 && report.phase==11);
    assert(report.encoderOpened==unsigned(m!=RejectEncOpen && m!=WrongEncId));
    assert(report.encoderClosed==unsigned(m==Good));
    assert(calls==(report.encoderOpened ? (m==NoEncEnd?7u:8u) : 7u));
    assert(gen1::session(core,3,HFI_VIDEO_CODEC_HEVC,gen1::H264_ENCODER)==-173);
}
#endif
static unsigned queries;
static uint32_t available=0x39f, failed=0;
void gaokun::video::queryBootServices(BootReport &r) {
    assert(!r.caps && !r.queryErrors);
    ++queries;
    r.caps=available;
    r.queryErrors=failed;
}
static void testFirmwareErrors() {
    memset(bytes,0,sizeof(bytes));
    const qcom_iris_vpu_io io{nullptr,readReg,[](void *,uint32_t off,uint32_t value) {
        assert(off==0xa0150 && value==1);
        const uint32_t debug[]={24,0x10005,1,1,0x18,1};
        assert(!memcmp(ring(0),debug,sizeof(debug)));
    },[](void *,unsigned){}};
    BootReport report{};
    gen1::iris_core core{&io,{bytes,0x25800000},&report,{}};
    auto *sfr=reinterpret_cast<volatile uint32_t *>(bytes+QCOM_IRIS_QUEUE_BYTES);
    qcom_iris_queues_init(&core.q,sfr);
    assert(!gen1::selectErrors(core) && report.debugEnabled);
    auto *headers=reinterpret_cast<qcom_iris_queue_table *>(bytes)->q_hdr;
    const char message[]="VCODEC HW is hung due to (CCE 0 VPP 1 VSP 0)";
    const size_t n=sizeof(message)-1;
    auto *p=ring(2);
    p[0]=24+((n+3)&~3u);
    p[1]=0x20004;p[2]=0x08;p[3]=n;
    memcpy(p+6,message,n);
    headers[2].write_idx=p[0]/4;
    // A malformed length cannot make the decoder read outside this packet.
    p+=headers[2].write_idx;
    p[0]=24;p[1]=0x20004;p[2]=0x10;p[3]=UINT32_MAX;
    headers[2].write_idx+=6;
    assert(!gen1::inspectDebug(core,8) && report.debug==2 && report.debugInvalid==1);
    assert(report.debugType==8 && report.debugHints==9);
    const char reason[]="BSE wd fired";
    memcpy(bytes+QCOM_IRIS_QUEUE_BYTES+4,reason,sizeof(reason));
    sfr[0]=UINT32_MAX;gen1::inspectSfr(core);assert(!report.sfrHints);
    sfr[0]=QCOM_IRIS_SFR_SIZE;gen1::inspectSfr(core);assert(report.sfrHints==2);
    const uint8_t cut[]={'H','U','N','G'};
    assert(!gen1::firmwareHints(cut,3) && gen1::firmwareHints(cut,4)==1);
    puts("PASS Venus ERROR/FATAL packet, bounded IRQ debug and SFR hints");
}

int main() {
    static_assert(gaokun::video::availability(0,0)==0 && gaokun::video::availability(0,1)==1);
    static_assert(gaokun::video::availability(-1,1)==-1 && gaokun::video::availability(0,2)==-1);
    testFirmwareErrors();
    BootReport prior{};
    assert(prior.canRelease());
    prior.live=true;
    assert(!prior.canRelease());
    prior.live=false;
    prior.noc=2;
    assert(!prior.canRelease());
    prior.noc=0;
    prior.caps=0x3ff;
    assert(!preflightBoot(3,prior) && queries==0);
    assert(!preflightBoot(4,prior) && queries==1 && !prior.canBoot());
    assert(preflightBoot(5,prior)==-159 && queries==2);
    available=0x3ff;
    failed=1u<<5;
    assert(preflightBoot(6,prior)==-159 && queries==3);
    failed=0;
    assert(!preflightBoot(5,prior) && queries==4 && prior.canBoot());
    assert(preflightBoot(5,prior,true)==-195 && !prior.separate);
    available=0x39f;
    failed=1;
    assert(preflightBoot(5,prior,true)==-195 && !prior.separate);
    failed=0;
    assert(!preflightBoot(5,prior,true) && prior.separate && !prior.canBoot());
    prior.retained=true;
    assert(!prior.canRelease());
    assert(preflightBoot(5,prior)==-159 && !prior.separate);
    BootReport caps{};
    assert(!caps.canBoot());
    caps.caps=0x39f; // Gaokun3, no MP_VIDEO_VAR or PAS_GET_RSCTABLE
    assert(!caps.canBoot());
    for (unsigned i=0; i<10; ++i) {
        caps.caps=0x3ff & ~(1u<<i);
        caps.queryErrors=0;
        assert(caps.canBoot()==(i>=6));
        caps.caps=0x3ff;
        caps.queryErrors=1u<<i;
        assert(caps.canBoot()==(i>=6));
    }
    caps.caps=0x3f;
    caps.queryErrors=0;
    assert(caps.canBoot());
    assert(run(Good,5)==0 && run(Good)==0);
    assert(!run(Good,5,true) && run(ShortVersion,5,true)==-169);
    assert(run(Short)==-167 && run(Missing)==-172 && run(BadId)==-168);
    assert(run(EarlyEnd)==-168);
    assert(run(Rejected)==-171 && run(Watchdog)==-162 && run(Fatal)==-166);
    assert(run(ShortVersion)==-169 && run(WrongProperty)==-169 && run(EmptyVersion)==-170);
    assert(run(ShortEvent)==-165 && run(ShortInit)==-167 && run(ShortEnd)==-167);
    assert(run(StaleEnd)==-168);
    assert(run(MissingEnd)==-172 && run(RejectLastEnd)==-171);
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
    checkEnc(Good,0);
    checkEnc(RejectEncOpen,-171);
    checkEnc(WrongEncId,-168);
    checkEnc(RejectEncEnd,-171);
    checkEnc(NoEncEnd,-172);
    puts("PASS Gen1 empty H.264 encoder, matched INIT/END, stale decoder ID and failures");
#endif
    puts("PASS Gen1 SYS_INIT, version, H.264/HEVC decoder-only ACKs and errors");
}
