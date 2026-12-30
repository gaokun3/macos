// SPDX-License-Identifier: GPL-2.0-only
// The Linux IRIS2 Gen1 packet constructors and QcomIris calculator
// share one view of the session. No encoder, fd import or CPU addresses.
#include "GaokunVideoPackets.h"
#include "video-gen1/IrisBuffers.inc"
#include "video-gen1/iris_hfi_gen1_defines.h"
#ifdef KERNEL
#include <sys/errno.h>
#else
#include <errno.h>
#endif

#define upper_32_bits(v) ((u32)((v)>>32))
#define lower_32_bits(v) ((u32)(v))
#define struct_size(p, member, n) (sizeof(*(p)) + (n) * sizeof((p)->member[0]))

struct iris_buffer {
    enum iris_buffer_type type;
    u32 index, device_addr, buffer_size, data_offset, data_size;
    u64 timestamp;
};
static int iris_hfi_queue_cmd_write(struct iris_core *core, const void *packet, u32 size)
{
    const struct gk_gen1_channel *c = core->channel;
    if (!c || !c->send || !c->session_id || size < 12 || size > 512 || (size & 3)) return -EINVAL;
    const struct hfi_session_hdr_pkt *h = packet;
    if (h->hdr.size != size || h->session_id != c->session_id) return -EINVAL;
    return c->send(c->context, packet, size);
}

// All selected properties below have fixed wire structs. Preserve the
// driver's 256-byte P010 stride instead of hardcoding NV12 constraints.
static int hfi_gen1_set_property(struct iris_inst *inst, u32 type, const void *payload, u32 n)
{
    u32 packet[64] = {0};
    struct hfi_session_set_property_pkt *p = (void *)packet;
    if (!n || (n & 3) || n > sizeof(packet) - sizeof(*p) - 4) return -EINVAL;
    p->shdr.hdr.size = sizeof(*p) + 4 + n;
    p->shdr.hdr.pkt_type = HFI_CMD_SESSION_SET_PROPERTY;
    p->shdr.session_id = inst->session_id;
    p->num_properties = 1;
    p->data[0] = type;
    __builtin_memcpy(p->data + 1, payload, n);
    return iris_hfi_queue_cmd_write(inst->core, p, p->shdr.hdr.size);
}
#include "video-gen1/IrisCommands.inc"

int gk_gen1_configure(const struct gk_gen1_channel *c, const struct qcom_iris_buffer_query *q, bool changed)
{
    if (!c || !q || !c->send || !c->session_id || q->encoder ||
        (unsigned)q->codec > QcomIrisCodecVp9 || (q->ten_bit && q->codec == QcomIrisCodecH264) ||
        q->src_width < 128 || q->src_height < 128 ||
        q->src_width > q->dst_width || q->src_height > q->dst_height ||
        q->dst_width > 4096 || q->dst_height > 4096 ||
        q->num_vpp_pipe != 4 || !q->output_min_count || q->output_min_count>VIDEO_MAX_FRAME ||
        q->fw_min_count>VIDEO_MAX_FRAME) return -EINVAL;
    struct view v;
    view(&v, q);
    struct iris_inst *inst = &v.inst;
    inst->core->channel = c;
    inst->session_id = c->session_id;
    inst->source_changed = changed;
    inst->buffers[BUF_OUTPUT].size = (u32)iris_get_buffer_size(inst, BUF_OUTPUT);
    if (!inst->buffers[BUF_OUTPUT].size) return -EINVAL;
    // Match iris_hfi_gen1_session_set_config_params. Unset output
    // order uses the firmware's display default. No static buffer mode.
    for (unsigned i=0; i<ARRAY_SIZE(sm8250_vdec_input_config_param_default); ++i) {
        int rc;
        switch (sm8250_vdec_input_config_param_default[i]) {
        case HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER:
        case HFI_PROPERTY_PARAM_BUFFER_ALLOC_MODE:
            continue;
        case HFI_PROPERTY_CONFIG_VIDEOCORES_USAGE:
            if (changed) continue;
            rc=iris_hfi_gen1_decide_core(inst,0); break;
        case HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT:
            rc=iris_hfi_gen1_set_raw_format(inst,0); break;
        case HFI_PROPERTY_PARAM_UNCOMPRESSED_PLANE_ACTUAL_CONSTRAINTS_INFO:
            rc=iris_hfi_gen1_set_format_constraints(inst,0); break;
        case HFI_PROPERTY_PARAM_BUFFER_COUNT_ACTUAL:
            rc=iris_hfi_gen1_set_num_bufs(inst,0); break;
        case HFI_PROPERTY_PARAM_VDEC_MULTI_STREAM:
            rc=iris_hfi_gen1_set_multistream(inst,0); break;
        case HFI_PROPERTY_PARAM_FRAME_SIZE:
            rc=iris_hfi_gen1_set_resolution(inst,0); break;
        case HFI_PROPERTY_PARAM_BUFFER_SIZE_ACTUAL:
            rc=iris_hfi_gen1_set_bufsize(inst,0); break;
        default: return -EINVAL;
        }
        if (rc) return rc;
    }
    return changed ? 0 : gk_gen1_controls(c,q);
}

int gk_gen1_controls(const struct gk_gen1_channel *c, const struct qcom_iris_buffer_query *q)
{
    if (!c || !q || q->encoder || q->num_vpp_pipe!=4 || q->src_width>4096 || q->src_height>4096)
        return -EINVAL;
    struct iris_core core={.channel=c};
    struct iris_inst obj={.session_id=c->session_id,.core=&core,.domain=DECODER};
    struct iris_inst *inst=&obj;
    // iris_set_properties runs these two controls after the table,
    // iris_process_streamon_output reapplies them on the first IPSC.
    const u32 mode=iris_res_is_less_than(q->src_width,q->src_height,1280,720) ? 1 : 2;
    const u32 pipes=q->num_vpp_pipe;
    const int rc=hfi_gen1_set_property(inst,HFI_PROPERTY_PARAM_WORK_MODE,&mode,sizeof(mode));
    if (rc) return rc;
    return hfi_gen1_set_property(inst,HFI_PROPERTY_PARAM_WORK_ROUTE,&pipes,sizeof(pipes));
}

int gk_gen1_queue(const struct gk_gen1_channel *c, const struct gk_gen1_buffer *v)
{
    if (!c || !v || !v->capacity || v->address<0x25c00000u || (v->address & 4095) ||
        v->capacity>UINT32_MAX-v->address || v->offset>v->capacity || v->bytes>v->capacity-v->offset ||
        (v->type!=QcomIrisBufInput && (v->bytes || v->offset))) return -EINVAL;
    struct iris_core core = {.channel=c};
    struct iris_inst inst = {.session_id=c->session_id, .core=&core, .domain=DECODER};
    struct iris_buffer buf = {(enum iris_buffer_type)v->type, v->index, v->address, v->capacity,
                               v->offset, v->bytes, v->timestamp};
    switch (v->type) {
    case QcomIrisBufPersist:
    case QcomIrisBufBin:
    case QcomIrisBufScratch1:
        return iris_hfi_gen1_queue_internal_buffer(&inst,&buf);
    case QcomIrisBufInput:
        if (!v->bytes) return -EINVAL;
        return iris_hfi_gen1_queue_input_buffer(&inst,&buf);
    case QcomIrisBufDpb:
    case QcomIrisBufOutput: {
        // Linear output on stream 1, compressed reference pictures on 0.
        struct v4l2_format dst={0};
        dst.fmt.pix_mp.pixelformat=V4L2_PIX_FMT_NV12;
        inst.fmt_dst=&dst;
        return iris_hfi_gen1_queue_output_buffer(&inst,&buf);
    }
    default: return -EINVAL;
    }
}

int gk_gen1_eos(const struct gk_gen1_channel *c)
{
    if (!c || !c->send || !c->session_id) return -EINVAL;
    struct iris_core core={.channel=c};
    struct iris_inst inst={.session_id=c->session_id, .core=&core, .domain=DECODER};
    return iris_hfi_gen1_session_drain(&inst,0);
}

int gk_gen1_unset(const struct gk_gen1_channel *c, const struct gk_gen1_buffer *b)
{
    if (!c || !b || (b->type!=QcomIrisBufBin && b->type!=QcomIrisBufScratch1) ||
        b->address<0x25c00000u || (b->address&4095) || !b->capacity ||
        b->capacity>UINT32_MAX-b->address) return -EINVAL;
    struct iris_core core={.channel=c};
    struct iris_inst inst={.session_id=c->session_id,.core=&core,.domain=DECODER};
    struct iris_buffer buf={.type=(enum iris_buffer_type)b->type,.index=b->index,
                             .device_addr=b->address,.buffer_size=b->capacity};
    return iris_hfi_gen1_session_unset_buffers(&inst,&buf);
}
