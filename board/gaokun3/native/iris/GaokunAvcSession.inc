// SPDX-License-Identifier: GPL-2.0-only
// Included with the shared Gen1 response and lifecycle helpers. VtHost's
// frame number is an opaque correlation ID; guest PTS stays at the host.
namespace {
gk_avc_controls controls(const Session *s) {
    return {s->frame_rate,uint32_t(s->caps[QcomIrisCapBitrate].value),
        uint32_t(s->caps[QcomIrisCapGopSize].value),uint32_t(s->caps[s->codec==QcomIrisCodecHevc ? QcomIrisCapProfileHevc :
            QcomIrisCapProfileH264].value),bool(s->full_range),s->color_range_set,s->g1.arpAddress,
        uint32_t(s->caps[QcomIrisCapMaxFrameQpHevc].value)};
}
int encCap(Session *s,qcom_iris_cap id,int64_t value) {
    auto &g=s->g1;
    if (s->state==QcomIrisError || g.closing) return -EINVAL;
    switch (id) {
    case QcomIrisCapBitrate: if (value<10000 || value>160000000) return -EINVAL;break;
    case QcomIrisCapGopSize: if (value<1 || value>65535) return -EINVAL;break;
    case QcomIrisCapMaxFrameQpHevc:
        if (s->codec!=QcomIrisCodecHevc || g.streaming || g.loaded || value!=32) return -EINVAL;
        s->caps[id].value=value;
        return 0;
    case QcomIrisCapProfileHevc:
        if (s->codec!=QcomIrisCodecHevc || g.streaming || value!=0) return -EINVAL;
        s->caps[id].value=value;
        return 0;
    case QcomIrisCapProfileH264:
        if (s->codec!=QcomIrisCodecH264) return -EINVAL;
        if (g.streaming || (value!=0 && value!=2 && value!=4)) return -EINVAL;
        s->caps[id].value=value;
        return 0;
    case QcomIrisCapBFrame: return value==0 ? 0 : -ENOTSUP;
    default: return -ENOTSUP;
    }
    auto ctl=controls(s);
    if (id==QcomIrisCapBitrate) ctl.bitrate=uint32_t(value);
    else ctl.gop=uint32_t(value);
    if (g.streaming) {
        auto c=channel(s);
        if (const auto rc=gk_avc_adjust(&c,&ctl)) return rc;
    }
    s->caps[id].value=value;
    return 0;
}
int encSetup(Session *s) {
    auto &g=s->g1;
    if (!g.configured || g.loaded || g.streaming || g.arp) return -EINVAL;
    const auto q=gk_iris_query(s);
    const qcom_iris_buffer work[]={QcomIrisBufBin,QcomIrisBufScratch1,QcomIrisBufScratch2};
    for (unsigned j=0;j<3;++j) {
        auto &b=s->internal[j];
        const auto n=gk_avc_bytes(&q,work[j]);
        if (!n || n>128u<<20 || b.handle) return -EINVAL;
        const int rc=s->ops->allocate(s->ops->context,n,&b.device_addr,&b.handle);
        if (rc || !b.handle || b.device_addr>UINT32_MAX) return -ENOMEM;
        b.size=n;b.type=work[j];
    }
    if (auto rc=gk_avc_acquire(s->session_id,&g.arpAddress)) return rc==-EIO ? uncertain(s,0x40001) : rc;
    g.arp=true;
    gk_avc_add(GkAvcSlots,1);
    auto c=channel(s);
    const auto ctl=controls(s);
    if (auto rc=gk_avc_setup(&c,&q,&ctl)) return rc;
    for (unsigned j=0;j<3;++j) {
        auto &b=s->internal[j];
        gk_gen1_buffer w{work[j],0,uint32_t(b.device_addr),b.size,0,0,0};
        if (auto rc=gk_avc_buffer(&c,&w)) return rc;
        b.queued=true;
    }
    if (auto rc=command(s,HFI_CMD_SESSION_LOAD_RESOURCES,HFI_MSG_SESSION_LOAD_RESOURCES)) return rc;
    g.loaded=true;
    if (auto rc=command(s,HFI_CMD_SESSION_START,HFI_MSG_SESSION_START)) return rc;
    g.streaming=true;
    return 0;
}
int replyBitstream(Session *s,const uint32_t *p,uint32_t n) {
    hfi_msg_session_fbd_compressed_pkt b{};
    if (n<sizeof(b)) return -EINVAL;
    memcpy(&b,p,sizeof(b));
    const bool eos=b.flags&HFI_BUFFERFLAG_EOS;
    const bool shutting=s->g1.flushing || s->g1.closing || !s->g1.streaming;
    if (b.output_tag>=32) return -EINVAL;
    auto &slot=s->g1.output[b.output_tag];
    if (!slot.iova || b.packet_buffer!=slot.iova)
        return (shutting && !b.filled_len) ? 0 : -EINVAL;
    // Only offset zero is representable in IrisMedia's single-plane CAPTURE note.
    if (b.offset || b.filled_len>slot.bytes || b.alloc_len>slot.bytes ||
        (b.alloc_len && b.filled_len>b.alloc_len)) return -EOVERFLOW;
    qcom_iris_frame f{};
    f.index=b.output_tag;f.device_addr=slot.iova;f.data_size=b.filled_len;
    f.hfi_flags=b.flags;f.timestamp=(uint64_t(b.time_stamp_hi)<<32)|b.time_stamp_lo;
    f.picture_type=b.picture_type;
    f.keyframe=b.picture_type==HFI_GEN1_PICTURE_IDR || b.picture_type==HFI_GEN1_PICTURE_I || (b.flags&0x20u);
    f.last=eos;
    f.error=b.error_type || (b.flags&(HFI_BUFFERFLAG_DROP_FRAME|HFI_BUFFERFLAG_DATACORRUPT));
    if (f.error) {gk_avc_add(GkAvcErrors,1);f.data_size=0;}
    if (eos) s->sub_state|=QcomIrisSubDrainLast|QcomIrisSubOutputPause;
    if (f.data_size) {
        gk_avc_add((b.flags&0x80u) ? GkAvcHeader : GkAvcCoded,1);
        if (!(b.flags&0x80u)) gk_avc_add(s->codec==QcomIrisCodecHevc ? GkEncHevc : GkEncH264,1);
        gk_avc_add(GkAvcBytes,f.data_size);
    }
    slot={};
    if (!shutting && s->ops->output_done) s->ops->output_done(s->ops->context,s,&f);
    return f.error ? -EIO : 0;
}
int stopEncoder(Session *s,bool input) {
    auto &g=s->g1;
    if (g.streaming && !g.encFlushed) {
        if (auto rc=flush(s,HFI_FLUSH_ALL,false)) return uncertain(s,uint32_t(-rc));
        g.encFlushed=true;
        for(auto &slot:g.input) slot={};
        for(auto &slot:g.output) slot={};
    }
    if (!input) {
        s->state=g.streaming ? QcomIrisInputStreaming : QcomIrisInit;
        return 0;
    }
    if (auto rc=stopHardware(s)) return uncertain(s,uint32_t(-rc));
    s->state=QcomIrisInit;
    return 0;
}
}
extern "C" int qcom_iris_encoder_set_format(Session *s,uint32_t w,uint32_t h,uint32_t stride,
                                              uint32_t scanline,uint32_t fps) {
    if (!valid(s) || !s->encoder || s->state!=QcomIrisInit || s->g1.closing ||
        !gk_iris_dimensions(w,h) || ((w|h)&1u) || uint64_t(w)*h>4096u*2160u ||
        stride!=((w+127)&~127u) || scanline!=((h+31)&~31u) || !fps || fps>120) return -EINVAL;
    s->enc_raw_width=s->crop_width=w;s->enc_raw_height=s->crop_height=h;
    s->enc_stride=s->src_width=stride;s->enc_scanline=s->src_height=scanline;
    const unsigned mask=s->codec==QcomIrisCodecHevc ? 31u : 15u;
    s->dst_width=(w+mask)&~mask;s->dst_height=(h+mask)&~mask;
    s->frame_rate=fps;
    const auto q=gk_iris_query(s);
    s->g1.encRaw=gk_avc_bytes(&q,QcomIrisBufInput);
    s->g1.encCapacity=gk_avc_bytes(&q,QcomIrisBufOutput);
    s->g1.configured=s->g1.encRaw && s->g1.encCapacity && s->g1.encRaw>=stride*scanline*3/2;
    return s->g1.configured ? 0 : -EINVAL;
}
extern "C" int qcom_iris_encoder_set_color_range(Session *s,bool full) {
    if (!valid(s) || !s->encoder || s->state!=QcomIrisInit) return -EINVAL;
    s->color_range_set=true;s->full_range=full;return 0;
}
extern "C" int qcom_iris_encoder_start_input(Session *s) {
    if (!valid(s) || !s->encoder || s->state!=QcomIrisInit || s->g1.closing) return -EINVAL;
    if (int rc=encSetup(s)) return rc;
    s->state=QcomIrisInputStreaming;
    return 0;
}
extern "C" int qcom_iris_encoder_start_output(Session *s) {
    if (!valid(s) || !s->encoder || s->state!=QcomIrisInputStreaming ||
        s->g1.closing || !s->g1.streaming || s->g1.encFlushed) return -EINVAL;
    s->state=QcomIrisStreaming;
    return 0;
}
extern "C" int qcom_iris_encoder_request_sync_frame(Session *s) {
    if (!valid(s) || !s->encoder || !s->g1.streaming || s->g1.closing) return -EINVAL;
    const uint32_t packet[]={20,HFI_CMD_SESSION_SET_PROPERTY,s->session_id,1,
                             HFI_PROPERTY_CONFIG_VENC_REQUEST_SYNC_FRAME};
    const int rc=submit(s,packet,sizeof(packet));
    if (!rc) gk_avc_add(GkAvcSync,1);
    return rc;
}
extern "C" int qcom_iris_encoder_drain(Session *s) {
    if (!valid(s) || !s->encoder || s->state!=QcomIrisStreaming || s->g1.closing ||
        s->sub_state&QcomIrisSubDrain) return -EINVAL;
    const auto c=channel(s);
    const int rc=gk_avc_finish(&c);
    if (!rc) {s->sub_state|=QcomIrisSubDrain;gk_avc_add(GkAvcDrains,1);}
    return rc;
}
extern "C" int qcom_iris_encoder_resume(Session *s) {
    if (!valid(s) || !s->encoder || s->state!=QcomIrisStreaming || s->g1.closing ||
        !(s->sub_state&QcomIrisSubDrainLast)) return -EINVAL;
    if (auto rc=command(s,HFI_CMD_SESSION_CONTINUE)) return rc;
    s->sub_state=0;
    return 0;
}
