// SPDX-License-Identifier: GPL-2.0-only
// Real session adapter and packet producers with a bounded fake firmware queue.
#include "GaokunIrisLive.h"
#include "QcomIrisCore.h"
#include "GaokunVideoDecode.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <cerrno>

static unsigned retired;
extern "C" void gk_iris_quarantine(qcom_iris_session *,uint32_t) {++retired;}
struct Fixture {
    qcom_iris_session s{};
    qcom_iris_session_ops ops{};
    qcom_iris_stream_info stream{};
    qcom_iris_frame last{};
    uint32_t count=0,free=0,next=0x26000000,ack=0,value=0,fail=0;
    unsigned sent=0,changed=0,error=0,returned=0,pics=0,signalled=0;
    unsigned loads=0,stops=0,rebinds=0;
    bool timeout=false,stale=false;
    uint32_t id=17;
    static Fixture &self(void *p) {return *static_cast<Fixture *>(p);}
    static int allocate(void *p,uint32_t n,uint64_t *a,void **b) {
        auto &f=self(p);
        if (++f.count==f.fail) return -ENOMEM;
        *a=f.next;*b=reinterpret_cast<void *>(uintptr_t(f.next));
        f.next+=(n+0x3fff)&~0x3fff;
        return 0;
    }
    static void drop(void *p,void *b) {assert(b);++self(p).free;}
    static int send(void *p,const void *data,uint32_t size) {
        const auto *cmd=static_cast<const uint32_t *>(data);
        auto &f=self(p);
        assert(size==cmd[0] && size>=12 && cmd[2]==f.id);
        ++f.sent;
        if (cmd[1]==HFI_CMD_SESSION_LOAD_RESOURCES) ++f.loads;
        if (cmd[1]==HFI_CMD_SESSION_STOP) ++f.stops;
        if (cmd[1]==HFI_CMD_SESSION_RELEASE_BUFFERS) ++f.rebinds;
        f.ack=0;
        switch (cmd[1]) {
        case HFI_CMD_SYS_SESSION_INIT:
            assert(cmd[3]==(f.s.encoder ? 1u : 2u));
            if (f.s.encoder) assert(cmd[4]==(f.s.codec==QcomIrisCodecHevc?HFI_VIDEO_CODEC_HEVC:HFI_VIDEO_CODEC_H264));
            f.ack=HFI_MSG_SYS_SESSION_INIT;break;
        case HFI_CMD_SESSION_LOAD_RESOURCES:f.ack=HFI_MSG_SESSION_LOAD_RESOURCES;break;
        case HFI_CMD_SESSION_START:f.ack=HFI_MSG_SESSION_START;break;
        case HFI_CMD_SESSION_FLUSH:f.ack=HFI_MSG_SESSION_FLUSH;f.value=cmd[3];break;
        case HFI_CMD_SESSION_STOP:f.ack=HFI_MSG_SESSION_STOP;break;
        case HFI_CMD_SESSION_RELEASE_RESOURCES:f.ack=HFI_MSG_SESSION_RELEASE_RESOURCES;break;
        case HFI_CMD_SYS_SESSION_END:f.ack=HFI_MSG_SYS_SESSION_END;break;
        case HFI_CMD_SESSION_RELEASE_BUFFERS:
            assert(size==36 && cmd[6]==1);
            f.ack=HFI_MSG_SESSION_RELEASE_BUFFERS;f.value=cmd[8];break;
        case HFI_CMD_SESSION_SET_BUFFERS:
            if (f.s.encoder) {
                if (cmd[3]==4) assert(cmd[4]==204800 && cmd[8]==0x01000000);
                else assert((cmd[3]==6 || cmd[3]==7 || cmd[3]==8) && cmd[8]>=0x26000000);
            } else assert(cmd[3]==5 || cmd[3]==6 || cmd[3]==7);
            break;
        case HFI_CMD_SESSION_SET_PROPERTY:
        case HFI_CMD_SESSION_EMPTY_BUFFER:
        case HFI_CMD_SESSION_FILL_BUFFER:
        case HFI_CMD_SESSION_CONTINUE:break;
        default: assert(false);
        }
        return 0;
    }
    static bool wait(void *p,qcom_iris_session *s,unsigned ms) {
        auto &f=self(p); assert(&f.s==s && ms==1000 && f.ack==s->g1.expected);
        if (f.timeout) return false;
        uint32_t a[6]={24,f.ack,f.id,0,1,0};
        if (f.ack==HFI_MSG_SESSION_FLUSH) a[4]=f.value;
        if (f.ack==HFI_MSG_SESSION_RELEASE_BUFFERS) a[5]=f.value+(f.stale ? 4096 : 0);
        f.ack=0;
        int rc=gk_iris_reply(s,a,sizeof a);
        return !rc;
    }
    static void signal(void *p,qcom_iris_session *) {++self(p).signalled;}
    static void settings(void *p,qcom_iris_session *,const qcom_iris_stream_info *info) {
        self(p).stream=*info;++self(p).changed;
    }
    static void picture(void *p,qcom_iris_session *,const qcom_iris_frame *f) {
        self(p).last=*f;++self(p).pics;
    }
    static void input(void *p,qcom_iris_session *,const qcom_iris_frame *f) {
        self(p).last=*f;++self(p).returned;
    }
    static void failed(void *p,qcom_iris_session *,uint32_t) {++self(p).error;}
    void init(qcom_iris_codec codec=QcomIrisCodecH264) {
        ops={this,send,allocate,drop,wait,signal,input,picture,settings,failed};
        qcom_iris_session_init(&s,&ops,nullptr,nullptr,id,false,codec,4);
    }
    void start(qcom_iris_codec codec=QcomIrisCodecH264) {
        init(codec);
        assert(!qcom_iris_session_open(&s));
        assert(!qcom_iris_decoder_set_format(&s,384,256));
        assert(!qcom_iris_session_set_cap(&s,QcomIrisCapOutputOrder,1));
        assert(!qcom_iris_decoder_start_input(&s));
    }
    int sequence(uint32_t depth=0, uint32_t width=384, uint32_t progressive=1) {
        uint32_t packet[]={0, HFI_MSG_EVENT_NOTIFY,id,HFI_EVENT_SESSION_SEQUENCE_CHANGED,
            HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT_BUF_RESOURCES,5,
            HFI_PROPERTY_PARAM_FRAME_SIZE,1,width,256,
            HFI_PROPERTY_PARAM_VDEC_PIXEL_BITDEPTH,2,depth,
            HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS,8,8,8,0,5,
            HFI_PROPERTY_PARAM_VDEC_PIC_STRUCT,progressive,
            HFI_INDEX_EXTRADATA_INPUT_CROP,28,1,0,0,0,width-2,252};
        packet[0]=sizeof(packet);
        return gk_iris_reply(&s,packet,sizeof(packet));
    }
    int ebd() {
        uint32_t msg[]={36,HFI_MSG_SESSION_EMPTY_BUFFER,id,0,0,0,2,0x40000000,0};
        return gk_iris_reply(&s,msg,sizeof msg);
    }
    int fbd(uint32_t bytes=147456,bool last=false,uint32_t address=0x48000000) {
        hfi_msg_session_fbd_uncompressed_plane0_pkt f{};
        f.shdr.hdr.size=sizeof f;
        f.shdr.hdr.pkt_type=HFI_MSG_SESSION_FILL_BUFFER;
        f.shdr.session_id=id; f.stream_id=1; f.output_tag=1;
        f.packet_buffer=address;f.filled_len=bytes;f.time_stamp_lo=12345;
        f.picture_type=HFI_GEN1_PICTURE_IDR;
        f.flags=last ? HFI_BUFFERFLAG_EOS : 0;
        return gk_iris_reply(&s,&f,sizeof f);
    }
    void exercise(bool ten,bool vp9=false) {
        start(vp9 ? QcomIrisCodecVp9 : ten ? QcomIrisCodecHevc : QcomIrisCodecH264);
        assert(!qcom_iris_session_queue_input(&s,2,0x40000000,0x10000,0,256,12345,0));
        assert(qcom_iris_session_queue_input(&s,2,0x40000000,0x10000,0,256,12345,0));
        assert(!sequence(ten ? HFI_BITDEPTH_10 : 0) && changed==1 && stream.supported);
        assert(stream.crop_width==382 && stream.crop_height==252 && stream.output_min_count==(vp9 ? 4 : 5));
        assert(stream.bit_depth==(ten ? 0xa000au : 0x80008u));
        assert(!qcom_iris_decoder_start_output(&s,stream.output_width,stream.output_height));
        assert(!ebd() && returned==1 && last.index==2 && last.timestamp==12345);
        assert(qcom_iris_session_queue_output(&s,1,0x48000000,64));
        assert(!qcom_iris_session_queue_output(&s,1,0x48000000,stream.output_size));
        assert(!qcom_iris_decoder_drain(&s));
        assert(!fbd(stream.output_size,true));
        assert(last.keyframe && last.last && !last.error && last.timestamp==12345 && pics==1);
        assert(!qcom_iris_decoder_resume(&s) && s.sub_state==0);
        assert(!sequence(ten ? HFI_BITDEPTH_10 : 0,640));
        assert(changed==1 && s.g1.flushing && value==HFI_FLUSH_OUTPUT);
        uint32_t flush[]={20,HFI_MSG_SESSION_FLUSH,id,0,HFI_FLUSH_OUTPUT};
        assert(!gk_iris_reply(&s,flush,sizeof flush) && changed==2);
        assert(!qcom_iris_session_stop(&s,false));
        assert(!qcom_iris_decoder_start_output(&s,640,256));
        assert(!qcom_iris_session_stop(&s,false));
        assert(!qcom_iris_session_stop(&s,true));
        assert(s.g1.seeking && s.g1.streaming && !stops && loads==1 && rebinds==4);
        assert(qcom_iris_session_queue_input(&s,0,0x48000000,4096,0,128,3,0));
        assert(!qcom_iris_decoder_start_input(&s));
        assert(!qcom_iris_decoder_start_output(&s,640,256));
        assert(!s.g1.seeking && !stops && loads==1 && rebinds==4);
        assert(!qcom_iris_session_close(&s) && stops==1);
        assert(!error && count==free);
    }
};
static Fixture fixture;
#ifdef GK3_IRIS_AVC
#include "GaokunAvcLive.h"
static void avcTest() {
    gaokun::video::EncoderSlots pool{};
    uint32_t address=0;
    assert(!pool.take(0,address));
    for (unsigned j=0;j<gk_enc_slots;j++) {
        assert(pool.take(100+j,address) && address==gk_enc_base+j*gk_enc_stride);
        assert(!pool.take(100+j,address));
    }
    assert(!pool.take(200,address) && !pool.drop(200));
    assert(pool.drop(103) && !pool.drop(103));
    assert(pool.take(200,address) && address==gk_enc_base+3*gk_enc_stride);
    for (const auto codec:{QcomIrisCodecH264,QcomIrisCodecHevc})
    for (unsigned w:{512u,1280u,1920u,2560u,1600u}) {
        Fixture f;
        const unsigned height=w==1280?720:w==1920?1080:w==2560?1600:w==1600?2560:256;
        f.init(codec);
        auto *s=&f.s;
        s->encoder=true;
        assert(!qcom_iris_session_open(s));
        const auto stride=(w+127u)&~127u,rows=(height+31u)&~31u;
        assert(qcom_iris_encoder_set_format(s,w,height,stride+128,rows,30)<0);
        assert(!qcom_iris_encoder_set_format(s,w,height,stride,rows,30));
        assert(!qcom_iris_encoder_set_color_range(s,false));
        assert(!qcom_iris_session_set_cap(s,QcomIrisCapGopSize,30));
        assert(qcom_iris_session_set_cap(s,QcomIrisCapBFrame,1)<0);
        assert(!qcom_iris_encoder_start_input(s) && f.count==3);
        assert(!qcom_iris_encoder_start_output(s));
        assert(s->g1.encRaw>=stride*rows*3/2 && s->g1.encCapacity>=4096);
        assert(!qcom_iris_encoder_request_sync_frame(s));
        assert(!qcom_iris_session_queue_output(s,0,0x40000000,s->g1.encCapacity));
        assert(qcom_iris_session_queue_input(s,0,0x42000000,s->g1.encRaw,0,1,99,0)<0);
        assert(!qcom_iris_session_queue_input(s,0,0x42000000,s->g1.encRaw,0,stride*rows*3/2,99,0));
        hfi_msg_session_empty_buffer_done_pkt in{};
        in.packet_buffer=0x42000000;
        uint32_t hdr[]={sizeof(in),HFI_MSG_SESSION_EMPTY_BUFFER,f.id};
        memcpy(&in,hdr,sizeof(hdr));
        assert(!gk_iris_reply(s,&in,sizeof(in)) && f.returned==1);
        hfi_msg_session_fbd_compressed_pkt out{};
        hdr[0]=sizeof(out);hdr[1]=HFI_MSG_SESSION_FILL_BUFFER;
        memcpy(&out,hdr,sizeof(hdr));
        out.packet_buffer=0x40000000;out.alloc_len=s->g1.encCapacity;
        out.filled_len=715;out.time_stamp_lo=99;out.flags=0x20;
        assert(!gk_iris_reply(s,&out,sizeof(out)) && f.pics==1);
        assert(f.last.timestamp==99 && f.last.data_size==715 && f.last.keyframe);
        assert(!qcom_iris_session_queue_output(s,2,0x44000000,s->g1.encCapacity));
        assert(!qcom_iris_encoder_drain(s));
        out.packet_buffer=0x44000000;out.output_tag=2;out.filled_len=0;out.flags=1;
        assert(!gk_iris_reply(s,&out,sizeof(out)) && f.last.last);
        assert(!qcom_iris_encoder_resume(s));
        const bool inputFirst=w==1920;
        assert(!qcom_iris_session_stop(s,inputFirst) && !qcom_iris_session_stop(s,!inputFirst));
        assert(s->state==QcomIrisInit);
        assert(!qcom_iris_session_close(s) && f.free==f.count && !gk_avc_stats[GkAvcSlots]);
    }
    Fixture bad;
    bad.init(QcomIrisCodecVp9);bad.s.encoder=true;
    assert(qcom_iris_session_open(&bad.s)<0);
    puts("PASS Gen1 AVC session, format, queue, drain, stop, ARP and HEVC Main, eight distinct ARP slots and VP9 refusal");
}
#endif
int main() {
#ifdef GK3_IRIS_AVC
    avcTest();
#endif

    auto &f=fixture;
    for (bool ten:{false,true}) {
        f={};f.exercise(ten);
    }
    // Seek before first CAPTURE streamon. Initial format programming is mandatory.
    f={};f.start();assert(!f.sequence());
    assert(!qcom_iris_session_stop(&f.s,true) && !qcom_iris_decoder_start_input(&f.s));
    assert(!qcom_iris_decoder_start_output(&f.s,384,256) && f.rebinds==2 && f.loads==1);
    // A client closing in the middle of an asynchronous DRC flush waits
    // for this exact ack, then shuts down. No spurious device quarantine.
    assert(!f.sequence(0,640) && f.s.g1.flushing);
    assert(!qcom_iris_session_close(&f.s) && f.stops==1 && f.count==f.free);
    assert(!retired);
    f={};f.start();assert(!f.sequence() && !qcom_iris_decoder_start_output(&f.s,384,256));
    assert(!f.sequence(0,640) && f.s.g1.flushing);
    f.timeout=true;
    assert(qcom_iris_session_close(&f.s) && retired);
    retired=0;
    puts("PASS Gen1 seek, first IPSC, in-flight DRC close and lost-ack quarantine");
    f={}; f.exercise(false,true);
    f={}; f.exercise(true,true);
    f={}; f.start(QcomIrisCodecVp9);
    assert(f.sequence(0x40004) && !f.changed);
    assert(!qcom_iris_session_close(&f.s) && f.count==f.free);
    f={}; f.init(QcomIrisCodecAv1);assert(qcom_iris_session_open(&f.s) && !f.sent);
#ifdef GK3_IRIS_AVC
    f={};f.init(QcomIrisCodecVp9);f.s.encoder=true;assert(qcom_iris_session_open(&f.s) && !f.sent);
#else
    f={}; f.init();f.s.encoder=true;assert(qcom_iris_session_open(&f.s) && !f.sent);
#endif
    f={}; f.start();
    assert(f.sequence(0,384,0) && !f.stream.supported);
    assert(!qcom_iris_session_close(&f.s) && f.count==f.free);
    f={}; f.start();assert(!f.sequence());f.stale=true;
    assert(qcom_iris_decoder_start_output(&f.s,384,256) && retired && f.error);
    assert(!qcom_iris_session_close(&f.s) && f.count==f.free);
    f={}; f.init();f.timeout=true;unsigned old=retired;
    assert(qcom_iris_session_open(&f.s) && retired>old && f.error==1);
    f={}; f.start();assert(!f.sequence());assert(!qcom_iris_decoder_start_output(&f.s,384,256));
    assert(!qcom_iris_session_queue_output(&f.s,1,0x48000000,f.stream.output_size));
    assert(f.fbd(f.stream.output_size+1) && f.error && !f.pics);
    assert(!qcom_iris_session_close(&f.s) && f.count==f.free);
    f={}; f.init(); assert(!qcom_iris_session_open(&f.s));f.fail=2;
    assert(qcom_iris_decoder_start_input(&f.s) && f.error);
    assert(!qcom_iris_session_close(&f.s) && f.free+1==f.count);
    puts("PASS Gen1 QcomIris session, resize, drain/resume, frame matching, unsupported/timeout and rollback");
}
