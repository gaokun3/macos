// SPDX-License-Identifier: GPL-2.0-only
#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include "GaokunVideoPackets.h"
#include "iris_hfi_gen1_defines.h"

struct Sink {
    uint32_t count=0, fail=0;
    uint32_t data[32][64]{};
    static int send(void *ctx,const void *v,uint32_t size) {
        auto &m=*static_cast<Sink *>(ctx);
        if (m.fail && (m.count+1)==m.fail) return -99;
        assert(size>=12 && !(size&3) && size<=256 && m.count<32);
        auto *u=m.data[m.count++];
        memcpy(u,v,size);
        assert(u[0]==size && u[2]==77);
        return 0;
    }
};
static Sink sink;
static void run(qcom_iris_codec codec,bool ten) {
    qcom_iris_buffer_query q{};
    q.codec=codec;
    q.src_width=q.dst_width=q.crop_width=320;
    q.src_height=q.dst_height=q.crop_height=192;
    q.num_vpp_pipe=4;
    q.output_min_count=6;
    q.ten_bit=ten;
    q.max_mbpf=138240;
    const uint32_t bin=qcom_iris_buffer_size(&q,QcomIrisBufBin);
    const uint32_t scratch=qcom_iris_buffer_size(&q,QcomIrisBufScratch1);
    const uint32_t persist=qcom_iris_buffer_size(&q,QcomIrisBufPersist);
    const uint32_t dpb=qcom_iris_buffer_size(&q,QcomIrisBufDpb);
    const uint32_t pic=qcom_iris_buffer_size(&q,QcomIrisBufOutput);
    printf("G1 %u:%u bin=%u scratch=%u persist=%u dpb=%u output=%u\n",unsigned(codec),unsigned(ten),bin,scratch,persist,dpb,pic);
    assert(bin && persist && dpb && pic && scratch);
    // SCRATCH_1 uses VIDEO_MAX_FRAME, unlike the stand-alone Gen2 COMV query.
    auto maxPictures=q;
    maxPictures.output_min_count=32;
    assert(scratch==qcom_iris_buffer_size(&maxPictures,QcomIrisBufComv)+
        qcom_iris_buffer_size(&q,QcomIrisBufNonComv)+qcom_iris_buffer_size(&q,QcomIrisBufLine));
    assert(qcom_iris_buffer_count(&q,QcomIrisBufDpb)==6);
    gk_gen1_channel channel{&sink,Sink::send,77};
    sink.count=0;
    assert(gk_gen1_configure(&channel,&q,false)==0);
    assert(sink.count==15);
    assert(sink.data[13][4]==0x1015 && sink.data[13][5]==1);
    assert(sink.data[14][4]==0x1017 && sink.data[14][5]==4);
    for (unsigned i=0;i<sink.count;++i) assert(sink.data[i][1]==HFI_CMD_SESSION_SET_PROPERTY && sink.data[i][3]==1);
    assert(sink.data[1][5]==HFI_BUFFER_OUTPUT && sink.data[1][6]==(ten ? 0xc002u : 0x8002u));
    assert(sink.data[2][5]==HFI_BUFFER_OUTPUT2 && sink.data[2][6]==(ten ? 0x4003u : 2u));
    assert(sink.data[3][7]==(ten ? 256u : 128u));
    assert(sink.data[11][6]==dpb && sink.data[12][6]==pic);
    q.fw_min_count=9;
    sink.count=0;
    assert(!gk_gen1_configure(&channel,&q,true) && sink.count==11);
    assert(sink.data[5][6]==9);
    assert(!gk_gen1_controls(&channel,&q) && sink.count==13);
    sink.count=0; sink.fail=2;
    assert(gk_gen1_configure(&channel,&q,true)==-99 && sink.count==1);
    sink.fail=0; sink.count=0;
    q.encoder=true;
    assert(gk_gen1_configure(&channel,&q,false) && !qcom_iris_buffer_count(&q,QcomIrisBufOutput));
    gk_gen1_buffer b{QcomIrisBufInput,5,0x26000000,0x10000,64,2000,0x1012345678ULL};
    assert(!gk_gen1_queue(&channel,&b));
    auto *p=sink.data[0];
    assert(p[1]==HFI_CMD_SESSION_EMPTY_BUFFER && p[3]==0x10 && p[4]==0x12345678 && p[8]==64 &&
           p[9]==b.capacity && p[10]==b.bytes && p[11]==5 && p[12]==b.address && !p[13] && !p[14]);
    b.offset=0; b.bytes=0;
    b.type=QcomIrisBufOutput;
    assert(!gk_gen1_queue(&channel,&b) && sink.data[1][3]==1);
    b.type=QcomIrisBufDpb;
    assert(!gk_gen1_queue(&channel,&b) && sink.data[2][3]==0);
    b.type=QcomIrisBufScratch1;
    assert(!gk_gen1_queue(&channel,&b) && sink.data[3][3]==HFI_BUFFER_INTERNAL_SCRATCH_1);
    assert(!gk_gen1_unset(&channel,&b));
    assert(sink.data[4][0]==36 && sink.data[4][1]==HFI_CMD_SESSION_RELEASE_BUFFERS &&
           sink.data[4][3]==7 && sink.data[4][4]==b.capacity && !sink.data[4][5] &&
           sink.data[4][6]==1 && sink.data[4][7]==1 && sink.data[4][8]==b.address);
    b.type=QcomIrisBufArp;
    assert(gk_gen1_unset(&channel,&b));
    assert(gk_gen1_queue(&channel,&b));
    b.type=QcomIrisBufInput;b.bytes=0x10001;
    assert(gk_gen1_queue(&channel,&b));
    b.bytes=1;b.address=0xfffff000;
    assert(gk_gen1_queue(&channel,&b));
    assert(!gk_gen1_eos(&channel) && sink.data[5][5]==HFI_BUFFERFLAG_EOS);
}
int main() {
    run(QcomIrisCodecH264,false);
    run(QcomIrisCodecHevc,false);
    run(QcomIrisCodecHevc,true);
    run(QcomIrisCodecVp9,false);
    run(QcomIrisCodecVp9,true);
    puts("PASS Gen1 property order, internal buffers, DPB, ETB, FTB and EOS");
}
