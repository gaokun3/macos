// SPDX-License-Identifier: GPL-2.0-only
#include "GaokunAvcFrame.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>
using namespace gaokun::video;
namespace {
enum Test { Normal, Stale, BadAddress, BadPts, BadLength, BadTag, Duplicate,
            Corrupt, WrongId, NoEnd, Drop, NoPic, BadInput, MissingHeader, DuplicatePts };
alignas(16384) static uint8_t queues[4<<20],storage[FrameArena::limit];
static gen1::AccessUnit au;
static Test fail;
static unsigned commands, inputs, outputs, cpBuffers, periods;
static gk_avc_plan expected{};
static uint32_t readReg(void*,uint32_t off) {assert(off==0xb000c);return 4;}
static uint32_t *ring(unsigned n){
    return reinterpret_cast<uint32_t *>(queues+sizeof(qcom_iris_queue_table)+n*QCOM_IRIS_IFACEQ_QUEUE_SIZE);
}
static void doorbell(void *,uint32_t off,uint32_t value){
    assert(value==1);
    if(off==0xa001c)return;
    assert(off==0xa0150);
    auto *q=reinterpret_cast<qcom_iris_queue_table *>(queues)->q_hdr;
    const auto *cmd=ring(0)+q[0].read_idx;
    assert(cmd[0]==4*(q[0].write_idx-q[0].read_idx) && cmd[2]==gkAvcSid);
    q[0].read_idx=q[0].write_idx;
    ++commands;
    auto emit=[&](unsigned type,unsigned size=16u){
        auto *w=ring(1)+q[1].write_idx;
        w[0]=size;w[1]=type;w[2]=gkAvcSid;w[3]=0;
        q[1].write_idx+=size/4;return w;
    };
    switch(cmd[1]){
    case HFI_CMD_SYS_SESSION_INIT:
        assert(cmd[3]==1 && cmd[4]==2);
        emit(HFI_MSG_SYS_SESSION_INIT,20)[2]=fail==WrongId?3:gkAvcSid;
        return;
    case HFI_CMD_SESSION_SET_PROPERTY:
        assert(cmd[3]==1);
        if (cmd[4]==0x2006003) {
            assert(cmd[0]==28 && cmd[5]==29 && cmd[6]==0);
            ++periods;
        }
        return;
    case HFI_CMD_SESSION_SET_BUFFERS:
        if(cmd[3]==HFI_BUFFER_INTERNAL_PERSIST){
            assert(cmd[4]==204800 && cmd[8]==0x01000000);
            ++cpBuffers;
        }else assert(cmd[8]>=expected.first && cmd[8]<expected.raw[0]);
        return;
    case HFI_CMD_SESSION_LOAD_RESOURCES:
        assert(cpBuffers==1 && periods==1);
        emit(HFI_MSG_SESSION_LOAD_RESOURCES);return;
    case HFI_CMD_SESSION_START:emit(HFI_MSG_SESSION_START);return;
    case HFI_CMD_SESSION_FILL_BUFFER:{
        hfi_session_fill_buffer_pkt b{};
        assert(cmd[0]==sizeof(b));
        memcpy(&b,cmd,sizeof(b));
        assert(outputs<gkAvcOutputs && b.output_tag==outputs);
        assert(b.packet_buffer==expected.output[outputs] && b.alloc_len==expected.capacity);
        ++outputs;return;
    }
    case HFI_CMD_SESSION_EMPTY_BUFFER:{
        hfi_session_empty_buffer_uncompressed_pkt b{};
        assert(cmd[0]==sizeof(b) && outputs==gkAvcOutputs);
        memcpy(&b,cmd,sizeof(b));
        const unsigned idx=inputs++;
        if(idx<gkAvcPictures){
            assert(b.input_tag==idx && b.packet_buffer==expected.raw[idx] && b.filled_len==expected.rawBytes);
            assert(b.time_stamp_lo==gkAvcStampUs+idx*gkAvcPeriodUs);
            auto *in=storage+(expected.raw[idx]-expected.first);
            assert(in[0]==24+28*idx && in[511]==24+28*((idx+7)%8) && in[gkAvcWidth*gkAvcHeight]==128);
            auto *r=emit(HFI_MSG_SESSION_EMPTY_BUFFER,sizeof(hfi_msg_session_empty_buffer_done_pkt));
            r[6]=idx;
            r[7]=fail==BadInput?0x666u:b.packet_buffer;
            return;
        }
        assert(b.flags&HFI_BUFFERFLAG_EOS);
        if(fail==NoPic)return;
        // Minimal NAL tags only exercise framing, not an actual codec.
        const uint8_t marker[]={0,0,0,1,0x67,0,0,1,0x68,0,0,1,0x65,0x88};
        auto *dst=storage+(expected.output[0]-expected.first);
        memcpy(dst,marker,sizeof(marker));
        if(fail==MissingHeader) dst[4]=0x06;
        auto fill=[&](unsigned i){
            if(i) memcpy(storage+(expected.output[i]-expected.first),dst,sizeof(marker));
            hfi_msg_session_fbd_compressed_pkt f{};
            f.time_stamp_lo=fail==BadPts?0u:gkAvcStampUs+(fail==DuplicatePts?0:i*gkAvcPeriodUs);
            f.alloc_len=expected.capacity;
            f.filled_len=sizeof(marker);
            f.flags=fail==Corrupt?HFI_BUFFERFLAG_DATACORRUPT:fail==Drop?HFI_BUFFERFLAG_DROP_FRAME:0;
            if(fail==BadLength) f.offset=UINT32_MAX;
            f.packet_buffer=expected.output[i]+unsigned(fail==BadAddress);
            f.output_tag=fail==BadTag?UINT32_MAX:i;
            auto *r=emit(HFI_MSG_SESSION_FILL_BUFFER,sizeof(f));
            memcpy(r+3,reinterpret_cast<uint8_t *>(&f)+12,sizeof(f)-12);
            if(fail==Stale) r[2]=1;
        };
        for (unsigned k=0;k<gkAvcPictures;k++) fill(fail==Duplicate?0:k);
        emit(HFI_MSG_SESSION_FILL_BUFFER,sizeof(hfi_msg_session_fbd_compressed_pkt))[6]=HFI_BUFFERFLAG_EOS;
        return;
    }
    case HFI_CMD_SESSION_FLUSH:emit(HFI_MSG_SESSION_FLUSH);return;
    case HFI_CMD_SESSION_STOP:emit(HFI_MSG_SESSION_STOP);return;
    case HFI_CMD_SESSION_RELEASE_RESOURCES:emit(HFI_MSG_SESSION_RELEASE_RESOURCES);return;
    case HFI_CMD_SYS_SESSION_END:if(fail!=NoEnd)emit(HFI_MSG_SYS_SESSION_END);return;
    default:assert(false);
    }
}
static void test(Test t) {
    fail=t;commands=inputs=outputs=cpBuffers=periods=0;
    memset(queues,0,sizeof(queues));au.size=au.types=0;
    BootReport report{};
    report.live=report.separate=true;
    const qcom_iris_vpu_io io{nullptr,readReg,doorbell,[](void *,unsigned){}};
    gen1::iris_core core{&io,{queues,0x25800000},&report,{}};
    qcom_iris_queues_init(&core.q,nullptr);
    FrameArena mem{storage,0x26000000,0,[](const volatile void*,size_t){}};
    gen1::AvcFrame f{core,mem,report,report.dec,au};
    assert(!gk_avc_layout(&expected,mem.iova));
    assert(f.run(false)<0 && !commands);
    const int rc=f.run(true);
    assert((rc==0)==(t==Normal));
    assert((t==Normal)==bool(report.encoderClosed));
    if(t==Normal) {
        assert(report.encoderOpened && report.dec.in==gkAvcPictures && report.dec.pic==gkAvcPictures && au.complete());
        assert(report.dec.pts==gkAvcStampUs+(gkAvcPictures-1)*gkAvcPeriodUs && inputs==gkAvcPictures+1 && outputs==8 && cpBuffers==1);
    }
}
}
static void debugRing() {
    memset(queues,0,sizeof(queues));
    BootReport r{};
    const qcom_iris_vpu_io io{nullptr,readReg,doorbell,[](void *,unsigned){}};
    gen1::iris_core core{&io,{queues,0x25800000},&r,{}};
    qcom_iris_queues_init(&core.q,nullptr);
    auto &q=reinterpret_cast<qcom_iris_queue_table *>(queues)->q_hdr[QcomIrisDbgQ];
    q.write_idx=8;
    ring(QcomIrisDbgQ)[0]=31;
    assert(gen1::inspectDebug(core,1)==-163);
    cp::Job work{};r.picture=&work;
    q.read_idx=0;
    assert(!gen1::inspectDebug(core,1) && r.debugSize==31 && r.debugWords==8 && r.debugInvalid==1);
    assert(q.read_idx==8);
    q.write_idx=9;
    assert(gen1::inspectDebug(core,1)==-163);
    q.write_idx=UINT32_MAX;
    assert(gen1::inspectDebug(core,1)==-163);
    puts("PASS diagnostic debug discard isolated from message and invalid-index handling");
}
int main() {
    debugRing();
    assert(gk_avc_layout(&expected,gkAvcArp) && gk_avc_layout(&expected,UINT32_MAX));
    for(auto t:{Normal,Stale,BadAddress,BadPts,BadLength,BadTag,Duplicate,Corrupt,WrongId,NoEnd,
                Drop,NoPic,BadInput,MissingHeader,DuplicatePts})test(t);
    puts("PASS AVC picture transport, PERSIST only on CB15, wrong SID/tag/offset/PTS, corrupt and missing ACK");
}
