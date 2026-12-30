// SPDX-License-Identifier: GPL-2.0-only
// HFI Gen1 NV12 -> Annex B using the pinned Linux VPU2 packet constructors.
#include "GaokunAvcLive.h"
#include "IrisEncoder.inc"
_Static_assert(HFI_BUFFER_ARP_ENC==gk_avc_arp_bytes && QCOM_CPNP_IOVA_START==gk_avc_arp,"ARP ABI");
_Static_assert(ARRAY_SIZE(sm8250_enc_ip_int_buf_tbl)==3,"review VPU2 work buffers");
_Static_assert(IRIS_ENC_ARP_CP_SLOTS==gk_enc_slots && IRIS_ENC_ARP_CP_SLOT_SIZE==gk_enc_stride &&
               gk_enc_base==QCOM_CPNP_IOVA_START && gk_enc_base+gk_enc_slots*gk_enc_stride<=QCOM_CPNP_IOVA_END &&
               gk_enc_backing>=HFI_BUFFER_ARP_ENC,"CP non-pixel slot layout");
uint32_t gk_avc_stats[GkAvcCount];

static bool setup(struct view *v,const struct qcom_iris_buffer_query *q)
{
    if (!q || !q->encoder || (q->codec!=QcomIrisCodecH264 && q->codec!=QcomIrisCodecHevc) || q->num_vpp_pipe!=4 || q->ten_bit ||
        q->crop_width<128 || q->crop_height<128 || q->crop_width>4096 || q->crop_height>4096 ||
        (q->crop_width|q->crop_height)&1u || q->src_width!=ALIGN(q->crop_width,128u) ||
        q->src_height!=ALIGN(q->crop_height,32u) || q->dst_width!=ALIGN(q->crop_width,(q->codec==QcomIrisCodecHevc ? 32u : 16u)) ||
        q->dst_height!=ALIGN(q->crop_height,(q->codec==QcomIrisCodecHevc ? 32u : 16u))) return false;
    struct qcom_iris_buffer_query fmt=*q;
    fmt.stage=1;
    fmt.max_mbpf=138240;
    fmt.frame_rc=1;
    fmt.bitrate_mode=V4L2_MPEG_VIDEO_BITRATE_MODE_CBR;
    view(v,&fmt);
    v->inst.enc_raw_width=v->inst.enc_scale_width=q->crop_width;
    v->inst.enc_raw_height=v->inst.enc_scale_height=q->crop_height;
    return true;
}

uint32_t gk_avc_bytes(const struct qcom_iris_buffer_query *q,enum qcom_iris_buffer type)
{
    struct view v;
    if (!setup(&v,q)) return 0;
    if (type==QcomIrisBufInput || type==QcomIrisBufOutput) {
        int size=iris_get_buffer_size(&v.inst,(enum iris_buffer_type)type);
        if (size<=0 || size>64<<20) return 0;
        return ALIGN((uint32_t)size,4096u);
    }
    for (unsigned k=0;k<3;k++) {
        if ((unsigned)type!=sm8250_enc_ip_int_buf_tbl[k]) continue;
        if (iris_vpu_buf_count(&v.inst,(enum iris_buffer_type)type)!=1) return 0;
        return iris_vpu_buf_size(&v.inst,(enum iris_buffer_type)type);
    }
    return 0;
}
int gk_avc_adjust(const struct gk_gen1_channel *c,const struct gk_avc_controls *ctl)
{
    if (!c || !ctl || !ctl->gop || ctl->gop>65535 || !ctl->bitrate || ctl->bitrate>160000000) return -EINVAL;
    struct iris_core core={.channel=c};
    struct iris_inst s={.core=&core,.domain=ENCODER,.session_id=c->session_id};
    const struct hfi_intra_period period={.pframes=ctl->gop-1};
    const struct hfi_bitrate bitrate={.bitrate=ctl->bitrate,.layer_id=0};
    if (hfi_gen1_set_property(&s,HFI_PROPERTY_CONFIG_VENC_INTRA_PERIOD,&period,sizeof(period)) ||
        hfi_gen1_set_property(&s,HFI_PROPERTY_CONFIG_VENC_TARGET_BITRATE,&bitrate,sizeof(bitrate))) return -EIO;
    return 0;
}
int gk_avc_setup(const struct gk_gen1_channel *c,const struct qcom_iris_buffer_query *q,
                 const struct gk_avc_controls *ctl)
{
    struct view v;
    if (!c || !ctl || !setup(&v,q) || !ctl->fps || ctl->fps>120) return -EINVAL;
    struct iris_inst *s=&v.inst;
    s->session_id=c->session_id;
    s->core->channel=c;
    s->frame_rate=ctl->fps;
    if (iris_vpu_buf_size(s,BUF_ARP)!=HFI_BUFFER_ARP_ENC || iris_vpu_buf_count(s,BUF_ARP)!=1)
        return -EINVAL;
    if (ctl->address<gk_enc_base || (ctl->address-gk_enc_base)%gk_enc_stride ||
        ctl->address>=gk_enc_base+gk_enc_slots*gk_enc_stride) return -EINVAL;
    const bool hevc=q->codec==QcomIrisCodecHevc;
    if (hevc && ctl->profile!=0) return -EINVAL;
    if (ctl->max_qp && (!hevc || ctl->max_qp!=32 || !ctl->full || !ctl->range_set)) return -EINVAL;
    const uint32_t rate=HFI_RATE_CONTROL_CBR_CFR;
    // venus/venc.c: one means every I picture is a random access point.
    const uint32_t idrPeriod=1;
    const struct hfi_profile_level pl={.profile=hevc || ctl->profile==0 ? 1u : ctl->profile==2 ? 2u : 4u,
                                       .level=hevc ? iris_hevc_level_hfi(s,0) : iris_h264_level_hfi(s,0)};
    if (iris_hfi_gen1_set_frame_rate(s,0) || iris_hfi_gen1_set_stride(s,0) ||
        iris_hfi_gen1_set_resolution(s,0) || iris_hfi_gen1_set_raw_format(s,0) ||
        iris_hfi_gen1_set_num_bufs(s,0) ||
        hfi_gen1_set_property(s,HFI_PROPERTY_PARAM_PROFILE_LEVEL_CURRENT,&pl,sizeof(pl)) ||
        hfi_gen1_set_property(s,HFI_PROPERTY_PARAM_VENC_RATE_CONTROL,&rate,sizeof(rate)) ||
        gk_avc_adjust(c,ctl) ||
        hfi_gen1_set_property(s,HFI_PROPERTY_CONFIG_VENC_IDR_PERIOD,&idrPeriod,sizeof(idrPeriod))) return -EIO;
    if (ctl->max_qp) {
        // Linux iris_hfi_gen1_command.c packs the same QP for I/P/B.
        // Our property writer copies the wire struct directly. Only the
        // full-range HEVC display profile requests this bound before LOAD.
        _Static_assert(sizeof(struct hfi_quantization_range_v2)==64,"Gen1 QP ABI");
        const struct hfi_quantization_range_v2 range={
            .min_qp={.qp_packed=0x121212,.layer_id=0xff,.enable=7},
            .max_qp={.qp_packed=ctl->max_qp*0x010101u,.layer_id=0xff,.enable=7}
        };
        if (hfi_gen1_set_property(s,HFI_PROPERTY_PARAM_VENC_SESSION_QP_RANGE_V2,&range,sizeof(range)))
            return -EIO;
        gk_avc_add(GkRtQuality,1);
    }
    if (ctl->range_set) {
        const struct hfi_video_signal_metadata color={
            .enable=1,.video_format=HFI_VIDEO_FORMAT_UNSPECIFIED,.video_full_range=ctl->full};
        if (hfi_gen1_set_property(s,HFI_PROPERTY_PARAM_VENC_VIDEO_SIGNAL_INFO,&color,sizeof(color)))
            return -EIO;
    }
    struct iris_buffer arp={.type=BUF_ARP,.buffer_size=gk_avc_arp_bytes,.device_addr=ctl->address,.cp_dma=1};
    return iris_hfi_gen1_queue_internal_buffer(s,&arp);
}
int gk_avc_buffer(const struct gk_gen1_channel *c,const struct gk_gen1_buffer *b)
{
    if (!c || !b || !b->capacity || b->address<0x25c00000u || (b->address&4095) ||
        b->address>=0xe0000000u || b->capacity>0xe0000000u-b->address || b->offset ||
        b->bytes>b->capacity || b->timestamp>UINT64_MAX/1000u) return -EINVAL;
    struct iris_core core={.channel=c};
    struct iris_inst s={.core=&core,.domain=ENCODER,.session_id=c->session_id,.codec=V4L2_PIX_FMT_H264};
    struct v4l2_format dst={0};
    dst.fmt.pix_mp.pixelformat=V4L2_PIX_FMT_H264;
    s.fmt_dst=&dst;
    struct iris_buffer buf={.type=(enum iris_buffer_type)b->type,.index=b->index,
        .buffer_size=b->capacity,.device_addr=b->address,.data_size=b->bytes,.timestamp=b->timestamp*1000u};
    switch (b->type) {
    case QcomIrisBufInput:
        if (!b->bytes) return -EINVAL;
        return iris_hfi_gen1_queue_input_buffer(&s,&buf);
    case QcomIrisBufOutput: return iris_hfi_gen1_queue_output_buffer(&s,&buf);
    case QcomIrisBufBin: case QcomIrisBufScratch1: case QcomIrisBufScratch2:
        return iris_hfi_gen1_queue_internal_buffer(&s,&buf);
    default:return -EINVAL;
    }
}
int gk_avc_finish(const struct gk_gen1_channel *c)
{
    if (!c) return -EINVAL;
    struct iris_core core={.channel=c};
    struct iris_inst s={.core=&core,.domain=ENCODER,.session_id=c->session_id};
    return iris_hfi_gen1_session_drain(&s,0);
}
