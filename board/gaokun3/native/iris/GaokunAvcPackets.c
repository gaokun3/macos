// SPDX-License-Identifier: GPL-2.0-only
// Compiled only in the isolated diagnostic kernel, next to the pinned
// Gen1 encoder packet staging tree. No public client accepts these buffers.
#include "GaokunAvcPackets.h"
#include "IrisEncoder.inc"
_Static_assert(HFI_BUFFER_ARP_ENC==204800 && QCOM_CPNP_IOVA_START==gkAvcArp,"review PERSIST");
_Static_assert(ARRAY_SIZE(sm8250_enc_ip_int_buf_tbl)==3,"review VPU2 scratch layout");

static void avc_view(struct view *v,const struct gk_gen1_channel *channel)
{
    const struct qcom_iris_buffer_query query={
        .codec=QcomIrisCodecH264,.encoder=true,.num_vpp_pipe=4,
        .src_width=gkAvcWidth,.src_height=gkAvcHeight,
        .crop_width=gkAvcWidth,.crop_height=gkAvcHeight,
        .dst_width=gkAvcWidth,.dst_height=gkAvcHeight,.max_mbpf=138240,
        .stage=1,.frame_rc=1,.bitrate_mode=V4L2_MPEG_VIDEO_BITRATE_MODE_CBR,
    };
    view(v,&query);
    struct iris_inst *s=&v->inst;
    s->core->channel=channel;
    s->session_id=gkAvcSid;
    s->enc_raw_width=s->enc_scale_width=gkAvcWidth;
    s->enc_raw_height=s->enc_scale_height=gkAvcHeight;
    s->frame_rate=30;
}
static uint32_t reserve(struct gk_avc_plan *plan,uint32_t n)
{
    if (!n || n>gkAvcLimit) return 0;
    const uint32_t size=ALIGN(n,16384U);
    if (plan->used>gkAvcLimit-size) return 0;
    const uint32_t addr=plan->first+plan->used;
    plan->used+=size;
    return addr;
}
int gk_avc_layout(struct gk_avc_plan *p,uint32_t first)
{
    if (!p || first<0x25c00000u || first>0xe0000000u-gkAvcLimit || (first&16383u)) return -1;
    struct view v;
    avc_view(&v,NULL);
    struct iris_inst *s=&v.inst;
    *p=(struct gk_avc_plan){.first=first};
    if (iris_vpu_buf_count(s,BUF_ARP)!=1 || iris_vpu_buf_size(s,BUF_ARP)!=HFI_BUFFER_ARP_ENC)
        return -2;
    for (unsigned i=0;i<3;i++) {
        const enum iris_buffer_type type=sm8250_enc_ip_int_buf_tbl[i];
        if (type==BUF_ARP || iris_vpu_buf_count(s,type)!=1) return -3;
        p->sizes[i]=iris_vpu_buf_size(s,type);
        p->work[i]=reserve(p,p->sizes[i]);
        if (!p->work[i]) return -4;
    }
    p->rawBytes=iris_get_buffer_size(s,BUF_INPUT);
    p->capacity=iris_get_buffer_size(s,BUF_OUTPUT);
    if (p->rawBytes!=gkAvcWidth*gkAvcHeight*3/2 || p->capacity<4096) return -5;
    for (unsigned i=0;i<gkAvcPictures;i++) {
        p->raw[i]=reserve(p,p->rawBytes);
        if (!p->raw[i]) return -6;
    }
    for (unsigned i=0;i<gkAvcOutputs;i++) {
        p->output[i]=reserve(p,p->capacity);
        if (!p->output[i]) return -7;
    }
    return 0;
}
int gk_avc_submit(const struct gk_gen1_channel *c,const struct gk_avc_plan *p,enum gk_avc_op op)
{
    struct gk_avc_plan expected;
    if (!c || !c->send || c->session_id!=gkAvcSid || !p || gk_avc_layout(&expected,p->first) ||
        __builtin_memcmp(p,&expected,sizeof(expected))) return -8;
    struct view v;
    avc_view(&v,c);
    struct iris_inst *s=&v.inst;
    if (op==gkAvcConfigure) {
        // Linux sm8250_enc GOP_SIZE=30. Without an explicit intra period
        // this firmware produces only I pictures. No B-frame reordering.
        const struct hfi_intra_period period={.pframes=(30u-1u)/(0u+1u),.bframes=0};
        if (iris_hfi_gen1_set_frame_rate(s,0) || iris_hfi_gen1_set_stride(s,0) ||
            iris_hfi_gen1_set_resolution(s,0) || iris_hfi_gen1_set_raw_format(s,0) ||
            iris_hfi_gen1_set_num_bufs(s,0) ||
            hfi_gen1_set_property(s,HFI_PROPERTY_CONFIG_VENC_INTRA_PERIOD,&period,sizeof(period)))
            return -9;
        return 0;
    }
    if (op==gkAvcBuffers) {
        struct iris_buffer arp={.type=BUF_ARP,.buffer_size=HFI_BUFFER_ARP_ENC,
                                .device_addr=gkAvcArp,.cp_dma=1};
        if (iris_hfi_gen1_queue_internal_buffer(s,&arp)) return -10;
        for (unsigned i=0;i<3;i++) {
            struct iris_buffer work={.type=sm8250_enc_ip_int_buf_tbl[i],.buffer_size=p->sizes[i],
                                     .device_addr=p->work[i]};
            if (iris_hfi_gen1_queue_internal_buffer(s,&work)) return -11;
        }
        return 0;
    }
    if (op!=gkAvcFrames) return -12;
    for (unsigned i=0;i<gkAvcOutputs;i++) {
        struct iris_buffer out={.type=BUF_OUTPUT,.index=i,.buffer_size=p->capacity,.device_addr=p->output[i]};
        if (iris_hfi_gen1_queue_output_buffer(s,&out)) return -13;
    }
    for (unsigned i=0;i<gkAvcPictures;i++) {
        struct iris_buffer in={.type=BUF_INPUT,.index=i,.device_addr=p->raw[i],.buffer_size=p->rawBytes,
                               .data_size=p->rawBytes,.timestamp=(u64)(gkAvcStampUs+i*gkAvcPeriodUs)*1000u};
        if (iris_hfi_gen1_queue_input_buffer(s,&in)) return -14;
    }
    return iris_hfi_gen1_session_drain(s,0);
}
