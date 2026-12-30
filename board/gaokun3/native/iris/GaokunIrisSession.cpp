// SPDX-License-Identifier: GPL-2.0-only
// QcomIrisSession callbacks over the same Gen1 commands as the board's
// hardware probes. State transitions follow gaokun3/linux iris_vdec.c,
// iris_hfi_gen1_command.c and iris_hfi_gen1_response.c.
#include "GaokunIrisLive.h"
#include "GaokunVideoDecode.h"
#ifdef GK3_IRIS_AVC
#include "GaokunAvcLive.h"
#endif
#include <sys/errno.h>

extern "C" __attribute__((weak)) void gk_iris_notify_media_burst(void) {}

namespace {
using Session = qcom_iris_session;
using namespace gaokun::video;
using namespace gaokun::video::gen1;
constexpr uint32_t Depth8 = 0x80008, Depth10 = 0xa000a;
constexpr unsigned timeoutMs = 1000;
constexpr qcom_iris_buffer inputTypes[]={QcomIrisBufPersist,QcomIrisBufBin,QcomIrisBufScratch1};

bool valid(const Session *s) {
    return s && s->ops && s->ops->send && s->ops->allocate && s->ops->release &&
           s->ops->wait && s->ops->signal && s->session_id &&
#ifdef GK3_IRIS_AVC
           (!s->encoder || s->codec==QcomIrisCodecH264 || s->codec==QcomIrisCodecHevc) &&
#else
           !s->encoder &&
#endif
           (s->codec==QcomIrisCodecH264 || s->codec==QcomIrisCodecHevc ||
            s->codec==QcomIrisCodecVp9) && s->num_vpp_pipe==4;
}
int fail(Session *s,uint32_t error) {
    qcom_iris_session_fail(s,error);
    return -EIO;
}
int uncertain(Session *s,uint32_t reason) {
    // A lost acknowledgement is not a DMA release. Make the board
    // retain the leases before waking a client that may drop a slot.
    gk_iris_quarantine(s,reason);
    return fail(s,reason);
}
gk_gen1_channel channel(Session *s) {return {s->ops->context,s->ops->send,s->session_id};}
int waitAck(Session *s,uint32_t expected) {
    auto &g=s->g1;
    const bool ok=s->responded || s->ops->wait(s->ops->context,s,timeoutMs);
    g.expected=0;
    if (!ok || !s->responded) return uncertain(s,expected);
    if (g.ack_error) return fail(s,g.ack_error);
    return 0;
}
// The asynchronous picture flush for DRC may still own the buffers
// when a client closes. Adopt the outstanding reply rather than sending
// a second FLUSH or treating a normal close as a transport failure.
int settleFlush(Session *s) {
    auto &g=s->g1;
    if (g.expected) return -EBUSY;
    if (!g.flushing) return 0;
    if (!g.changing || g.sent_flush!=HFI_FLUSH_OUTPUT) return -EBUSY;
    g.expected=HFI_MSG_SESSION_FLUSH;
    g.ack_error=0;
    s->responded=false;
    if (const int rc=waitAck(s,g.expected)) return rc;
    s->sub_state|=QcomIrisSubDrcLast;
    return 0;
}
int submit(Session *s,const void *bytes,uint32_t size,uint32_t expected=0) {
    auto &g=s->g1;
    if (g.expected) return -EBUSY;
    g.expected=expected;
    g.ack_error=0;
    s->responded=false;
    const int rc=s->ops->send(s->ops->context,bytes,size);
    if (rc) {g.expected=0;return rc;}
    if (!expected) return 0;
    return waitAck(s,expected);
}
int command(Session *s,uint32_t op,uint32_t expected=0) {
    iris_inst inst{s->session_id,DECODER};
    hfi_session_pkt packet{};
    iris_hfi_gen1_packet_session_cmd(&inst,&packet,op);
    return submit(s,&packet,sizeof(packet),expected);
}
int flush(Session *s,uint32_t type,bool async) {
    if (s->g1.flushing) return -EBUSY;
    hfi_session_flush_pkt p{{{sizeof(p),HFI_CMD_SESSION_FLUSH},s->session_id},type};
    s->g1.sent_flush=type;
    s->g1.flushing=true;
    const int rc=submit(s,&p,sizeof(p),async ? 0 : HFI_MSG_SESSION_FLUSH);
    if (rc) s->g1.flushing=false;
    return rc;
}
void release(Session *s,unsigned type=0) {
    for (auto &b:s->internal) {
        if (b.handle && (!type || b.type==type)) gk_iris_free(s,&b);
    }
}
int queueInternal(Session *s,qcom_iris_internal &b) {
    if (!b.handle || b.queued || b.device_addr>UINT32_MAX || !b.size) return -EINVAL;
    auto c=channel(s);
    gk_gen1_buffer buffer{qcom_iris_buffer(b.type),b.index,uint32_t(b.device_addr),b.size,0,0,0};
    const int rc=gk_gen1_queue(&c,&buffer);
    if (!rc) b.queued=true;
    return rc;
}
int alloc(Session *s,qcom_iris_buffer type) {
    if (const int rc=gk_iris_allocate(s,type)) return rc;
    unsigned found=0;
    for (auto &b:s->internal) if (b.type==unsigned(type) && b.handle) {
        if (const int rc=queueInternal(s,b)) return rc;
        ++found;
    }
    return found ? 0 : -ENOMEM;
}
int configure(Session *s,bool changed) {
    auto c=channel(s);
    if (!changed && s->g1.order_selected) {
        const auto order=s->caps[QcomIrisCapOutputOrder].value!=0 ?
            HFI_OUTPUT_ORDER_DECODE : HFI_OUTPUT_ORDER_DISPLAY;
        const uint32_t packet[]={24,HFI_CMD_SESSION_SET_PROPERTY,s->session_id,1,
                                HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER,uint32_t(order)};
        if (const int rc=submit(s,packet,sizeof(packet))) return rc;
    }
    const auto q=gk_iris_query(s);
    return gk_gen1_configure(&c,&q,changed);
}
int startHardware(Session *s) {
    if (s->g1.loaded || s->g1.streaming) return -EBUSY;
    if (int rc=configure(s,false)) return rc;
    for (const auto type : inputTypes) {
        if (const int rc=alloc(s,type)) return rc;
    }
    if (const int rc=command(s,HFI_CMD_SESSION_LOAD_RESOURCES,HFI_MSG_SESSION_LOAD_RESOURCES)) return rc;
    s->g1.loaded=true;
    if (const int rc=command(s,HFI_CMD_SESSION_START,HFI_MSG_SESSION_START)) return rc;
    s->g1.streaming=true;
    return 0;
}
int stopHardware(Session *s) {
    if (s->g1.streaming) {
        if (const int rc=command(s,HFI_CMD_SESSION_STOP,HFI_MSG_SESSION_STOP)) return rc;
        s->g1.streaming=false;
    }
    if (s->g1.loaded) {
        if (const int rc=command(s,HFI_CMD_SESSION_RELEASE_RESOURCES,HFI_MSG_SESSION_RELEASE_RESOURCES)) return rc;
        s->g1.loaded=false;
    }
    return 0;
}
int change(Session *s,const uint32_t *p,uint32_t size) {
    auto &g=s->g1;
    if (!g.streaming || g.closing || g.changing) return -EINVAL;
    DecodeReport d{};
    StreamFields fields{};
    const int rc=sourceChange(d,p,size,&fields);
    if (rc) return rc;
    g.depth=d.bitDepth;
    g.crop_left=fields.left;g.crop_top=fields.top;
    g.crop_width=fields.width;g.crop_height=fields.height;
    g.profile=fields.profile;g.level=fields.level;g.color=fields.color;g.progressive=fields.progressive;
    g.next_width=d.width;g.next_height=d.height;g.next_count=d.fwMin;
    g.changing=true;
    s->sub_state|=QcomIrisSubInputPause;
    if (s->state==QcomIrisStreaming) {
        s->sub_state|=QcomIrisSubDrc|QcomIrisSubOutputPause;
        return flush(s,HFI_FLUSH_OUTPUT,true);
    }
    s->sub_state|=QcomIrisSubFirstIpsc;
    return 0;
}
int notify(Session *s) {
    auto &g=s->g1;
    if (!g.changing || !g.next_width || !g.next_height || g.next_count>32) return -EINVAL;
    const uint32_t alignment=s->codec==QcomIrisCodecH264 ? 16 : 32;
    s->src_width=(g.next_width+alignment-1)&~(alignment-1);
    s->src_height=(g.next_height+alignment-1)&~(alignment-1);
    s->dst_width=(g.next_width+127)&~127u;
    s->dst_height=(g.next_height+31)&~31u;
    const bool ten=g.depth==HFI_BITDEPTH_10;
    s->caps[QcomIrisCapBitDepth].value=ten ? Depth10 : Depth8;
    s->fw_min_count=g.next_count;
    if (g.crop_width && g.crop_height) {
        if (g.crop_left>=g.next_width || g.crop_top>=g.next_height ||
            g.crop_width>g.next_width-g.crop_left || g.crop_height>g.next_height-g.crop_top) return -ERANGE;
        s->crop_width=g.crop_width; s->crop_height=g.crop_height;
        s->crop_left=g.crop_left; s->crop_top=g.crop_top;
    } else {
        if (!s->crop_width || s->crop_width>g.next_width || (s->sub_state&QcomIrisSubDrc))
            s->crop_width=g.next_width;
        if (!s->crop_height || s->crop_height>g.next_height || (s->sub_state&QcomIrisSubDrc))
            s->crop_height=g.next_height;
        s->crop_left=0;s->crop_top=0;
    }
    auto q=gk_iris_query(s);
    s->output_min_count=qcom_iris_buffer_count(&q,QcomIrisBufOutput);
    q.output_min_count=s->output_min_count;
    qcom_iris_stream_info info{};
    info.coded_width=s->src_width; info.coded_height=s->src_height;
    info.crop_left=s->crop_left;info.crop_top=s->crop_top;
    info.crop_width=s->crop_width;info.crop_height=s->crop_height;
    info.output_width=s->dst_width;info.output_height=s->dst_height;
    info.output_size=qcom_iris_buffer_size(&q,QcomIrisBufOutput);
    info.output_min_count=s->output_min_count;
    info.bit_depth=ten ? Depth10 : Depth8;
    info.profile=g.profile;info.level=g.level;info.color_info=g.color;
    info.supported=g.progressive && (!ten || s->codec!=QcomIrisCodecH264) && info.output_size &&
                   info.output_min_count && info.output_min_count<=32;
    if (s->ops->settings_change) s->ops->settings_change(s->ops->context,s,&info);
    return info.supported ? 0 : -ENOTSUP;
}
int queue(Session *s,bool in,uint32_t index,uint64_t addr,uint32_t size,uint32_t offset,
          uint32_t bytes,uint64_t timestamp) {
    if (!valid(s) || !s->g1.streaming || s->g1.closing || s->g1.flushing ||
        (s->state!=QcomIrisInputStreaming && s->state!=QcomIrisStreaming) ||
        addr>UINT32_MAX || index>=(in ? 8U : 32U)) return -EINVAL;
    auto &slot=in ? s->g1.input[index] : s->g1.output[index];
    if (slot.iova || (in && (s->sub_state&QcomIrisSubDrain)) ||
        (!in && (s->state!=QcomIrisStreaming || s->g1.changing))) return -EBUSY;
    if (!in) {
        auto q=gk_iris_query(s);
        if (size<qcom_iris_buffer_size(&q,QcomIrisBufOutput)) return -EINVAL;
    }
    auto c=channel(s);
    gk_gen1_buffer b{in ? QcomIrisBufInput : QcomIrisBufOutput,index,uint32_t(addr),size,offset,bytes,timestamp};
#ifdef GK3_IRIS_AVC
    if (s->encoder && (s->g1.encFlushed || !s->g1.arp || !size ||
        (in ? (size<s->g1.encRaw || bytes!=s->src_width*s->src_height*3/2) : size<s->g1.encCapacity))) return -EINVAL;
    const int rc=s->encoder ? gk_avc_buffer(&c,&b) : gk_gen1_queue(&c,&b);
    if (s->encoder && in && !rc) gk_avc_add(GkAvcSubmitted,1);
#else
    const int rc=gk_gen1_queue(&c,&b);
#endif
    if (!rc) {
        slot={b.address,size,timestamp};
        if (in) {
            ++s->g1.queued_frames;
            const uint32_t avail=UINT32_MAX-s->g1.queued_bytes;
            s->g1.queued_bytes+=bytes<avail ? bytes : avail;
            if (bytes>s->g1.queued_peak_bytes) s->g1.queued_peak_bytes=bytes;
        }
    }
    return rc;
}
} // namespace

#ifdef GK3_IRIS_AVC
#include "GaokunAvcSession.inc"
#endif
namespace {
int unset(void *ctx,const void *packet,uint32_t length) {
    return submit(static_cast<Session *>(ctx),packet,length,HFI_MSG_SESSION_RELEASE_BUFFERS);
}
int replaceWorkBuffers(Session *s) {
    const gk_gen1_channel request{s,unset,s->session_id};
    for (auto &b:s->internal) {
        if (!b.handle || (b.type!=QcomIrisBufBin && b.type!=QcomIrisBufScratch1)) continue;
        if (!b.queued || b.device_addr>UINT32_MAX) return -EINVAL;
        s->g1.release_iova=uint32_t(b.device_addr);
        const gk_gen1_buffer data{qcom_iris_buffer(b.type),b.index,uint32_t(b.device_addr),b.size,0,0,0};
        if (int rc=gk_gen1_unset(&request,&data)) return rc;
        s->g1.release_iova=0;
        gk_iris_free(s,&b);
    }
    if (int rc=alloc(s,QcomIrisBufBin)) return rc;
    if (int rc=alloc(s,QcomIrisBufScratch1)) return rc;
    const auto c=channel(s);
    const auto q=gk_iris_query(s);
    return gk_gen1_controls(&c,&q);
}
int replyInput(Session *s,const uint32_t *p,uint32_t size) {
    if (size<sizeof(hfi_msg_session_empty_buffer_done_pkt)) return -EINVAL;
    hfi_msg_session_empty_buffer_done_pkt b{};
    memcpy(&b,p,sizeof(b));
    if (b.packet_buffer==0xdeadb000u) return 0; // drain marker
    if (b.input_tag>=8) return -EINVAL;
    auto &slot=s->g1.input[b.input_tag];
    if (!slot.iova || slot.iova!=b.packet_buffer) {
        if (s->g1.closing || s->g1.flushing || !s->g1.streaming) return 0;
        return -EINVAL;
    }
    qcom_iris_frame f{};
    f.index=b.input_tag;
    f.device_addr=slot.iova;
    f.timestamp=slot.timestamp;
    f.error=b.shdr.error_type!=0;
#ifdef GK3_IRIS_AVC
    if (s->encoder && !f.error && !s->g1.flushing && !s->g1.closing) gk_avc_add(GkAvcConsumed,1);
#endif
    slot={};
    if (s->ops->input_done) s->ops->input_done(s->ops->context,s,&f);
    return f.error ? -EIO : 0;
}
int replyPicture(Session *s,const uint32_t *p,uint32_t size) {
    if (size<sizeof(hfi_msg_session_fbd_uncompressed_plane0_pkt)) return -EINVAL;
    hfi_msg_session_fbd_uncompressed_plane0_pkt b{};
    memcpy(&b,p,sizeof(b));
    const bool shutting=s->g1.flushing || s->g1.closing || !s->g1.streaming;
    const bool eos=(b.flags&HFI_BUFFERFLAG_EOS)!=0;
    if (b.stream_id>1 || b.output_tag>=32) return -EINVAL;
    if (!b.stream_id) {
        for (auto &buf:s->internal) {
            if (buf.type!=QcomIrisBufDpb || !buf.queued || b.output_tag!=buf.index ||
                b.packet_buffer!=buf.device_addr) continue;
            buf.queued=false;
            if (b.error_type) return -EIO;
            if (shutting || s->g1.changing || (s->sub_state&QcomIrisSubDrain)) return 0;
            return queueInternal(s,buf);
        }
        return shutting ? 0 : -EINVAL;
    }
    auto &slot=s->g1.output[b.output_tag];
    if (!slot.iova || slot.iova!=b.packet_buffer) return shutting ? 0 : -EINVAL;
    if (b.offset>slot.bytes || b.filled_len>slot.bytes-b.offset) return -EOVERFLOW;
    qcom_iris_frame f{};
    f.index=b.output_tag;
    f.device_addr=slot.iova;
    f.data_offset=b.offset;
    f.data_size=b.filled_len;
    f.hfi_flags=b.flags;
    f.timestamp=(uint64_t(b.time_stamp_hi)<<32)|b.time_stamp_lo;
    f.picture_type=b.picture_type;
    f.keyframe=b.picture_type==HFI_GEN1_PICTURE_IDR || b.picture_type==HFI_GEN1_PICTURE_I;
    f.noshow=!!(b.flags&HFI_BUFFERFLAG_DROP_FRAME);
    f.error=b.error_type || (b.flags&HFI_BUFFERFLAG_DATACORRUPT);
    if (f.error) f.data_size=0;
    f.last=eos;
    if (eos) s->sub_state|=QcomIrisSubDrainLast|QcomIrisSubOutputPause;
    slot={};
    if (s->ops->output_done) s->ops->output_done(s->ops->context,s,&f);
    return f.error ? -EIO : 0;
}
int complete(Session *s,const uint32_t *p,uint32_t size) {
    auto &g=s->g1;
    if (size<16 || p[1]!=g.expected) return -EINVAL;
    if (p[1]==HFI_MSG_SYS_SESSION_INIT && size<sizeof(hfi_msg_session_init_done_pkt)) return -EINVAL;
    if (p[1]==HFI_MSG_SESSION_RELEASE_BUFFERS &&
        (size<sizeof(hfi_msg_session_release_buffers_done_pkt) || p[4]!=1 ||
         (size>=24 && p[5]!=g.release_iova))) return -EINVAL;
    g.ack_error=p[3];
    s->responded=true;
    s->ops->signal(s->ops->context,s);
    return 0;
}
int dispatch(Session *s,const uint32_t *p,uint32_t size) {
    auto &g=s->g1;
    switch (p[1]) {
    case HFI_MSG_EVENT_NOTIFY:
        if (size<sizeof(hfi_msg_event_notify_pkt)) return -EINVAL;
        if (p[3]==HFI_EVENT_SYS_ERROR || p[3]==HFI_EVENT_SESSION_ERROR) return fail(s,p[4]);
        if (p[3]!=HFI_EVENT_SESSION_SEQUENCE_CHANGED || g.closing || s->encoder) return 0;
        if (const auto rc=change(s,p,size)) return rc;
        return g.flushing ? 0 : notify(s);
    case HFI_MSG_SESSION_EMPTY_BUFFER: return replyInput(s,p,size);
    case HFI_MSG_SESSION_FILL_BUFFER:
#ifdef GK3_IRIS_AVC
        if (s->encoder) return replyBitstream(s,p,size);
#endif
        return replyPicture(s,p,size);
    case HFI_MSG_SESSION_FLUSH:
        if (!g.flushing || size<sizeof(hfi_msg_session_flush_done_pkt) || p[4]!=g.sent_flush) return -EINVAL;
        g.flushing=false;
        if (g.changing && !g.expected) {
            s->sub_state|=QcomIrisSubDrcLast;
            return p[3] ? fail(s,p[3]) : notify(s);
        }
        return complete(s,p,size);
    case HFI_MSG_SYS_SESSION_INIT:
    case HFI_MSG_SYS_SESSION_END:
    case HFI_MSG_SESSION_LOAD_RESOURCES:
    case HFI_MSG_SESSION_RELEASE_RESOURCES:
    case HFI_MSG_SESSION_START:
    case HFI_MSG_SESSION_STOP:
    case HFI_MSG_SESSION_RELEASE_BUFFERS:
        return complete(s,p,size);
    default: return 0;
    }
}
} // namespace

extern "C" int gk_iris_reply(Session *s,const void *data,uint32_t size) {
    if (!valid(s) || !data || (uintptr_t(data)&3) || size<12 || (size&3) ||
        size>QCOM_IRIS_CORE_PKT_SIZE) return -EINVAL;
    const auto *p=static_cast<const uint32_t *>(data);
    if (p[0]!=size || p[2]!=s->session_id) return -EINVAL;
    const int rc=dispatch(s,p,size);
    if (rc && s->state!=QcomIrisError) return fail(s,0x80000000u|uint32_t(-rc));
    return rc;
}
extern "C" void qcom_iris_session_handle(Session *s,const void *data) {
    // The caller has read this complete, bounded packet from the HFI queue.
    if (data && !(uintptr_t(data)&3)) (void)gk_iris_reply(s,data,*static_cast<const uint32_t *>(data));
}
extern "C" int qcom_iris_session_open(Session *s) {
    if (!valid(s) || s->state!=QcomIrisDeinit) return -EINVAL;
    iris_inst inst{s->session_id,DECODER};
    const uint32_t codec=s->codec==QcomIrisCodecH264 ? HFI_VIDEO_CODEC_H264 :
                         s->codec==QcomIrisCodecVp9 ? HFI_VIDEO_CODEC_VP9 : HFI_VIDEO_CODEC_HEVC;
#ifdef GK3_IRIS_AVC
    if (s->encoder) {
        inst.domain=H264_ENCODER;
        s->caps[QcomIrisCapProfileH264].value=4;
        s->caps[QcomIrisCapProfileHevc].value=0;
        s->caps[QcomIrisCapMaxFrameQpHevc].value=0;
        s->caps[QcomIrisCapBitrate].value=4000000;
        s->caps[QcomIrisCapGopSize].value=30;
        s->caps[QcomIrisCapFrameRcEnable].value=1;
        s->caps[QcomIrisCapBitrateMode].value=QcomIrisBitrateModeCbr;
        s->caps[QcomIrisCapBitrate].flags=s->caps[QcomIrisCapGopSize].flags=QcomIrisCapDynamic;
    }
#endif
    const auto pkt=session_open_packet(&inst,codec);
    const int rc=submit(s,&pkt,sizeof(pkt),HFI_MSG_SYS_SESSION_INIT);
    if (!rc) {
        s->state=QcomIrisInit;
#ifdef GK3_IRIS_AVC
        if (s->encoder) gk_avc_add(GkAvcOpened,1);
#endif
        gk_iris_notify_media_burst();
    }
    return rc;
}
extern "C" int qcom_iris_session_set_cap(Session *s,qcom_iris_cap id,int64_t value) {
#ifdef GK3_IRIS_AVC
    if (valid(s) && s->encoder) return encCap(s,id,value);
#endif
    if (!valid(s) || id!=QcomIrisCapOutputOrder || (value!=0 && value!=1) ||
        s->g1.streaming || s->state==QcomIrisError) return -EINVAL;
    s->caps[id].value=value;
    s->g1.order_selected=true;
    return 0;
}
extern "C" int qcom_iris_decoder_start_input(Session *s) {
    if (!valid(s) || s->state!=QcomIrisInit || s->g1.closing) return -EINVAL;
    if (s->g1.seeking) {
        if (!s->g1.loaded || !s->g1.streaming) return -EINVAL;
        s->state=QcomIrisInputStreaming;
        return 0;
    }
    if (const auto rc=startHardware(s)) {
        if (s->state!=QcomIrisError) fail(s,uint32_t(-rc));
        return rc;
    }
    s->state=QcomIrisInputStreaming;
    return 0;
}
extern "C" int qcom_iris_decoder_start_output(Session *s,uint32_t width,uint32_t height) {
    if (!valid(s) || s->state!=QcomIrisInputStreaming || s->g1.flushing || !s->g1.streaming ||
        width!=s->dst_width || height!=s->dst_height) return -EINVAL;
    // gaokun3/linux 0004 + 0007: seek retains the programmed port,
    // except when the first sequence or a new size still needs setup.
    auto &g=s->g1;
    if (g.changing) {
        if (int rc=configure(s,true)) return fail(s,uint32_t(-rc));
        if (int rc=replaceWorkBuffers(s)) return fail(s,uint32_t(-rc));
        if (int rc=command(s,HFI_CMD_SESSION_CONTINUE)) return fail(s,uint32_t(-rc));
    } else if (!g.seeking || !g.configured) return -EINVAL;
    if (int rc=alloc(s,QcomIrisBufDpb)) return fail(s,uint32_t(-rc));
    g.configured=true;
    g.seeking=g.changing=false;
    s->sub_state=0;
    s->state=QcomIrisStreaming;
    gk_iris_notify_media_burst();
    return 0;
}
extern "C" int qcom_iris_session_queue_input(Session *s,uint32_t index,uint64_t addr,uint32_t bytes,
        uint32_t off,uint32_t size,uint64_t pts,uint32_t flags) {
    if (flags || !size) return -EINVAL;
    return queue(s,true,index,addr,bytes,off,size,pts);
}
extern "C" int qcom_iris_session_queue_output(Session *s,uint32_t index,uint64_t addr,uint32_t bytes) {
    return queue(s,false,index,addr,bytes,0,0,0);
}
extern "C" int qcom_iris_decoder_drain(Session *s) {
    if (!valid(s) || s->state!=QcomIrisStreaming || s->g1.flushing || s->g1.changing ||
        (s->sub_state&QcomIrisSubDrain)) return -EINVAL;
    const auto ch=channel(s);
    const auto rc=gk_gen1_eos(&ch);
    if (!rc) s->sub_state|=QcomIrisSubDrain;
    return rc;
}
extern "C" int qcom_iris_decoder_resume(Session *s) {
    if (!valid(s) || s->state!=QcomIrisStreaming ||
        !(s->sub_state&QcomIrisSubDrainLast) || s->g1.flushing || s->g1.changing) return -EINVAL;
    if (int rc=command(s,HFI_CMD_SESSION_CONTINUE)) return fail(s,uint32_t(-rc));
    for (auto &b:s->internal) if (b.type==QcomIrisBufDpb && b.handle && !b.queued)
        if (int rc=queueInternal(s,b)) return fail(s,uint32_t(-rc));
    s->sub_state=0;
    return 0;
}
extern "C" int qcom_iris_session_stop(Session *s,bool input) {
    if (!valid(s) || s->g1.closing) return -EINVAL;
    auto &g=s->g1;
#ifdef GK3_IRIS_AVC
    if (s->encoder) return stopEncoder(s,input);
#endif
    if (settleFlush(s)) return uncertain(s,0x10001);
    if (!g.streaming) return s->state==QcomIrisInit ? 0 : -EINVAL;
    const bool drc=g.changing && (s->sub_state&QcomIrisSubDrcLast);
    if (input || !drc) {
        if (const int rc=flush(s,HFI_FLUSH_ALL,false)) return uncertain(s,uint32_t(-rc));
        for (auto &b:g.input) b={};
    }
    for (auto &b:g.output) b={};
    if (!input) {
        release(s,QcomIrisBufDpb);
        g.seeking=!drc;
        s->state=QcomIrisInputStreaming;
        return 0;
    }
    if (s->state==QcomIrisInputStreaming && g.loaded) {
        // Keep the Gen1 session alive across a two-port seek. A final
        // close still performs STOP + RELEASE before freeing workspaces.
        s->sub_state &= QcomIrisSubFirstIpsc|QcomIrisSubInputPause|QcomIrisSubDrc|QcomIrisSubDrcLast;
        g.rate_window_ms=0;
        g.queued_frames=g.queued_bytes=g.queued_peak_bytes=0;
        g.measured_fps=g.measured_bps=g.measured_peak_bytes=0;
        g.rate_measured=false;
        g.seeking=true;
        s->state=QcomIrisInit;
        return 0;
    }
    if (const int rc=stopHardware(s)) return uncertain(s,uint32_t(-rc));
    release(s);
    s->state=QcomIrisInit;
    s->sub_state=0;
    s->g1={};
    return 0;
}
extern "C" int qcom_iris_session_close(Session *s) {
    if (!valid(s) || s->g1.closing || s->state==QcomIrisDeinit) return -EINVAL;
    auto &g=s->g1;
    g.closing=true;
    int rc=settleFlush(s);
    if (!rc) rc=stopHardware(s);
    if (!rc) rc=command(s,HFI_CMD_SYS_SESSION_END,HFI_MSG_SYS_SESSION_END);
#ifdef GK3_IRIS_AVC
    if (s->encoder && !rc) {
        if (g.arp) {
            if (!gk_avc_release(s->session_id)) rc=-EIO;
            else {g.arp=false;gk_avc_add(GkAvcSlots,UINT32_MAX);}
        }
        if (!rc) gk_avc_add(GkAvcClosed,1);
    }
#endif
    if (rc) uncertain(s,uint32_t(-rc));
    release(s); // unsafe handles transfer to the board quarantine
    s->state=QcomIrisDeinit;
    return rc;
}
