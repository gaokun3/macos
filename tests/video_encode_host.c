// SPDX-License-Identifier: GPL-2.0-only
// SC8280XP Gen1 H.264 encoder bring-up. No device, live SCM calls or MMIO.
#ifdef KERNEL
#error "Host fixture only"
#endif
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include "IrisEncoder.inc"

_Static_assert(QCOM_CPNP_CB_IDX == 15 && QCOM_CPNP_SID == 0x2a04 &&
               QCOM_CPNP_SID_MASK == 0x400, "check board routing");
_Static_assert(QCOM_VMID_CP_NON_PIXEL == IRIS_VMID_CP_NON_PIXEL &&
               IRIS_VMID_CP_NON_PIXEL == 0xb, "check CP domain");
_Static_assert(IRIS_ENC_ARP_CP_SLOTS == 8 && IRIS_ENC_ARP_CP_SLOT_SIZE == 262144 &&
               HFI_BUFFER_ARP_ENC == 204800, "check Gen1 ARP sizing");
_Static_assert(QCOM_CPNP_IOVA_START == 0x01000000 && QCOM_CPNP_IOVA_END == 0x25800000,
               "check firmware non-pixel window");

static u32 page;
#define PAGE_ALIGN(sz) ALIGN((size_t)(sz), page)
#define GFP_KERNEL 0
#define WARN_ON_ONCE(x) (x)
#define dev_dbg(...) ((void)0)
#define dev_err(...) ((void)0)
#define dev_warn_ratelimited(...) ((void)0)
#define QCOM_SCM_VMID_HLOS 3u
#define QCOM_SCM_PERM_RW 6u
#define QCOM_SCM_PERM_RWX 7u
typedef uint64_t phys_addr_t;
struct qcom_scm_vmperm { u32 vmid, perm; };
struct tz_cp_config { u32 cp_nonpixel_start; };
struct iommu_domain { unsigned id; };
static struct iommu_domain domain;
static struct iommu_domain *iommu_get_domain_for_dev(void *dev) {return dev;}
static phys_addr_t iommu_iova_to_phys(struct iommu_domain *d, u32 iova) {
    return d==&domain && iova ? 0x100000000ULL+iova : 0;
}

static unsigned iris_enc_arp_cp_slots, mapped, assigns;
static bool denyAssign, denyMap, denyReturn;
static int ida_alloc_max(unsigned *slots, unsigned top, int flags) {
    assert(top<32 && flags==GFP_KERNEL);
    for(unsigned n=0;n<=top;n++) if(!(*slots & BIT(n))) {
        *slots|=BIT(n);
        return (int)n;
    }
    return -ENOSPC;
}
static void ida_free(unsigned *slots, unsigned n) {
    assert(n<IRIS_ENC_ARP_CP_SLOTS && (*slots&BIT(n)) && !(mapped&BIT(n)));
    *slots&=~BIT(n);
}
static unsigned slot_at(unsigned long addr) {
    assert(addr>=QCOM_CPNP_IOVA_START && addr<QCOM_CPNP_IOVA_END);
    unsigned long offset=addr-QCOM_CPNP_IOVA_START;
    assert(!(offset%IRIS_ENC_ARP_CP_SLOT_SIZE));
    assert(offset/IRIS_ENC_ARP_CP_SLOT_SIZE<IRIS_ENC_ARP_CP_SLOTS);
    return (unsigned)(offset/IRIS_ENC_ARP_CP_SLOT_SIZE);
}
static int qcom_scm_assign_mem(phys_addr_t pa,size_t size,u64 *from,
                               const struct qcom_scm_vmperm *to,int count) {
    assert(count==1 && pa && !(pa%page) && size==PAGE_ALIGN(HFI_BUFFER_ARP_ENC));
    ++assigns;
    if(*from==BIT(QCOM_SCM_VMID_HLOS)) {
        assert(to->vmid==IRIS_VMID_CP_NON_PIXEL && to->perm==QCOM_SCM_PERM_RW);
        return denyAssign ? -EACCES : 0;
    }
    assert(*from==BIT(IRIS_VMID_CP_NON_PIXEL));
    assert(to->vmid==QCOM_SCM_VMID_HLOS && to->perm==QCOM_SCM_PERM_RWX);
    return denyReturn ? -EACCES : 0;
}
static int qcom_iommu_cp_nonpixel_map(unsigned long addr,phys_addr_t pa,size_t size) {
    const unsigned bit=BIT(slot_at(addr));
    assert((iris_enc_arp_cp_slots & bit) && !(mapped&bit) && pa);
    assert(size==PAGE_ALIGN(HFI_BUFFER_ARP_ENC) && size<IRIS_ENC_ARP_CP_SLOT_SIZE);
    if(denyMap) return -EIO;
    mapped|=bit;
    return 0;
}
static void qcom_iommu_cp_nonpixel_unmap(unsigned long addr,size_t size) {
    const unsigned bit=BIT(slot_at(addr));
    assert((mapped&bit) && size==PAGE_ALIGN(HFI_BUFFER_ARP_ENC));
    mapped&=~bit;
}
#include "IrisEncoderArp.inc"

static struct iris_buffer arp(unsigned i) {
    return (struct iris_buffer){.type=BUF_ARP,.device_addr=0x30000000u+i*0x40000u,
                                .buffer_size=HFI_BUFFER_ARP_ENC};
}
static void ownership(struct iris_core *core) {
    struct iris_buffer b[9];
    for(unsigned i=0;i<9;i++)b[i]=arp(i);
    assert(!mapped && !iris_enc_arp_cp_slots);
    for(unsigned i=0;i<8;i++) {
        assert(iris_enc_arp_to_cp_nonpixel(core,&b[i])==0);
        assert(b[i].cp_slot==i && b[i].device_addr==QCOM_CPNP_IOVA_START+i*IRIS_ENC_ARP_CP_SLOT_SIZE);
    }
    unsigned before=assigns;
    assert(iris_enc_arp_to_cp_nonpixel(core,&b[8])==-EBUSY && before==assigns);
    assert(!iris_enc_arp_from_cp_nonpixel(core,&b[3]));
    assert(!iris_enc_arp_to_cp_nonpixel(core,&b[8]) && b[8].cp_slot==3);
    for(unsigned i=0;i<9;i++) {
        if(i!=3)assert(!iris_enc_arp_from_cp_nonpixel(core,&b[i]));
        assert(!b[i].cp_dma && b[i].device_addr==arp(i).device_addr);
    }
    denyAssign=true;
    assert(iris_enc_arp_to_cp_nonpixel(core,&b[0])==-EACCES);
    denyAssign=false;denyMap=true;
    assert(iris_enc_arp_to_cp_nonpixel(core,&b[0])==-EIO && !b[0].cp_dma);
    denyReturn=true;
    assert(iris_enc_arp_to_cp_nonpixel(core,&b[1])==-EOWNERDEAD);
    denyMap=false;
    assert(!iris_enc_arp_to_cp_nonpixel(core,&b[2]));
    assert(iris_enc_arp_from_cp_nonpixel(core,&b[2])==-EOWNERDEAD && b[2].cp_dma);
    denyReturn=false;
    assert(!mapped && !iris_enc_arp_cp_slots);
    printf("PASS Linux ARP slots, late return quarantine, rollback page=%u\n",page);
}

// Use the real Linux packet constructors, with a bounded in-memory sink.
struct trace { unsigned n; uint32_t packet[16][64]; };
static int send(void *ctx,const void *data,uint32_t bytes) {
    struct trace *t=ctx;
    assert(bytes<=sizeof(t->packet[0]) && t->n<ARRAY_SIZE(t->packet));
    const u32 *w=data;
    assert(w[0]==bytes && w[2]==77);
    memcpy(t->packet[t->n++],data,bytes);
    return 0;
}
static void packets(u32 width,u32 height) {
    struct trace log={0};
    struct gk_gen1_channel sink={&log,send,77};
    const u32 stride=ALIGN(width,128),lines=ALIGN(height,32);
    const struct qcom_iris_buffer_query q={
        .codec=QcomIrisCodecH264,.encoder=true,.num_vpp_pipe=4,
        .crop_width=width,.crop_height=height,.src_width=stride,.src_height=lines,
        .dst_width=ALIGN(width,16),.dst_height=ALIGN(height,16),.max_mbpf=138240,
        .stage=1,.frame_rc=1,.bitrate_mode=V4L2_MPEG_VIDEO_BITRATE_MODE_CBR
    };
    // The actual decoder API must still reject an encoder query.
    assert(qcom_iris_buffer_size(&q,QcomIrisBufArp)==0);
    struct view v;
    view(&v,&q);
    struct iris_inst *s=&v.inst;
    s->session_id=sink.session_id;
    s->core->channel=&sink;
    s->enc_raw_width=s->enc_scale_width=width;
    s->enc_raw_height=s->enc_scale_height=height;
    s->frame_rate=30;
    struct tz_cp_config cp={QCOM_CPNP_IOVA_START};
    v.platform.tz_cp_config_data=&cp;
    v.core.dev=&domain;
    const int raw=iris_get_buffer_size(s,BUF_INPUT);
    const int coded=iris_get_buffer_size(s,BUF_OUTPUT);
    assert(raw>0 && (u32)raw==ALIGN(stride*lines*3/2,4096) && coded>0);
    assert(iris_vpu_buf_size(s,BUF_ARP)==HFI_BUFFER_ARP_ENC);
    assert(iris_vpu_buf_count(s,BUF_ARP)==1);
    assert(ARRAY_SIZE(sm8250_enc_ip_int_buf_tbl)==3);
    assert(!iris_hfi_gen1_set_frame_rate(s,0));
    assert(!iris_hfi_gen1_set_stride(s,0));
    assert(!iris_hfi_gen1_set_resolution(s,0));
    assert(!iris_hfi_gen1_set_raw_format(s,0));
    assert(!iris_hfi_gen1_set_num_bufs(s,0));
    assert(log.n==7);
    for(unsigned i=0;i<log.n;i++)assert(log.packet[i][1]==HFI_CMD_SESSION_SET_PROPERTY && log.packet[i][3]==1);
    const u32 (*w)[64]=log.packet;
    assert(w[0][4]==HFI_PROPERTY_CONFIG_FRAME_RATE && w[0][6]==30u<<16);
    assert(w[1][4]==HFI_PROPERTY_PARAM_UNCOMPRESSED_PLANE_ACTUAL_INFO && w[1][6]==2);
    assert(w[1][7]==stride && w[1][8]==lines && w[1][9]==stride && w[1][10]==lines/2);
    for(unsigned i=2;i<=3;i++){
        assert(w[i][4]==HFI_PROPERTY_PARAM_FRAME_SIZE && w[i][5]==(i==2?HFI_BUFFER_INPUT:HFI_BUFFER_OUTPUT));
        assert(w[i][6]==width && w[i][7]==height);
    }
    assert(w[4][4]==HFI_PROPERTY_PARAM_UNCOMPRESSED_FORMAT_SELECT && w[4][6]==HFI_COLOR_FORMAT_NV12);
    assert(w[5][5]==HFI_BUFFER_INPUT && w[6][5]==HFI_BUFFER_OUTPUT);
    struct iris_buffer persist=arp(0);
    assert(!iris_enc_arp_to_cp_nonpixel(&v.core,&persist));
    assert(!iris_hfi_gen1_queue_internal_buffer(s,&persist));
    assert(w[7][3]==HFI_BUFFER_INTERNAL_PERSIST && w[7][4]==HFI_BUFFER_ARP_ENC && w[7][8]==QCOM_CPNP_IOVA_START);
    for(unsigned i=0;i<ARRAY_SIZE(sm8250_enc_ip_int_buf_tbl);i++){
        enum iris_buffer_type type=sm8250_enc_ip_int_buf_tbl[i];
        const u32 bytes=iris_vpu_buf_size(s,type);
        assert(bytes && iris_vpu_buf_count(s,type)==1);
        struct iris_buffer work={.type=type,.buffer_size=bytes,.device_addr=0x40000000u+i*0x04000000u};
        assert(!iris_hfi_gen1_queue_internal_buffer(s,&work));
        assert(w[8+i][3]==(u32)iris_hfi_gen1_buf_type_from_driver(type) && w[8+i][4]==bytes);
    }
    const uint64_t stamp=UINT64_C(4294967333999);
    struct iris_buffer in={.type=BUF_INPUT,.index=2,.device_addr=0x50000000u,
                           .buffer_size=raw,.data_size=raw,.timestamp=stamp};
    struct iris_buffer out={.type=BUF_OUTPUT,.index=1,.device_addr=0x54000000u,.buffer_size=coded};
    assert(!iris_hfi_gen1_queue_input_buffer(s,&in) && !iris_hfi_gen1_queue_output_buffer(s,&out));
    assert(log.n==13 && w[11][1]==HFI_CMD_SESSION_EMPTY_BUFFER && w[12][1]==HFI_CMD_SESSION_FILL_BUFFER);
    struct hfi_session_empty_buffer_uncompressed_pkt etb;
    struct hfi_session_fill_buffer_pkt ftb;
    assert(w[11][0]==sizeof(etb) && w[12][0]==sizeof(ftb));
    memcpy(&etb,w[11],sizeof(etb));memcpy(&ftb,w[12],sizeof(ftb));
    assert((((uint64_t)etb.time_stamp_hi<<32)|etb.time_stamp_lo)==stamp/1000);
    assert(etb.input_tag==in.index && etb.packet_buffer==in.device_addr && etb.filled_len==in.data_size);
    assert(!etb.extradata_buffer && !etb.data && !etb.flags);
    assert(ftb.output_tag==out.index && ftb.packet_buffer==out.device_addr && !ftb.stream_id && !ftb.filled_len);
    assert(!iris_enc_arp_from_cp_nonpixel(&v.core,&persist) && !mapped && !iris_enc_arp_cp_slots);
    printf("PASS Gen1 H264 NV12 %ux%u stride=%u lines=%u raw=%d coded=%d bin=%u scratch=%u/%u us=%llu\n",
           width,height,stride,lines,raw,coded,w[8][4],w[9][4],w[10][4],(unsigned long long)(stamp/1000));
}
int main(void) {
    struct tz_cp_config cp={QCOM_CPNP_IOVA_START};
    struct iris_platform_data profile={.tz_cp_config_data=&cp};
    struct iris_core core={.dev=&domain,.iris_platform_data=&profile};
    page=4096;ownership(&core);
    page=16384;ownership(&core);
    packets(1280,720);
    packets(1920,1080);
    packets(854,480);
    return 0;
}
