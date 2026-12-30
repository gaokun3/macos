// SPDX-License-Identifier: GPL-2.0-only
// Gen1 short sequence diagnostic only. Only the firmware-owned ARP PERSIST
// buffer is reachable from CB15. No caller-provided content or addresses.
#pragma once
#include "GaokunVideoHfi.h"
#include "GaokunAvcPackets.h"
#include <string.h>
namespace gaokun::video::gen1 {
struct AccessUnit {
    // Only this fixed, low-detail test pattern. Refuse oversize output.
    static constexpr unsigned limit=16*1024;
    unsigned size=0, types=0;
    uint8_t bytes[limit]{};
    bool append(const uint8_t *data,unsigned length,bool &image) {
        if (!data || !length || length>limit-size) return false;
        bool start=false;
        image=false;
        for (unsigned i=0;i+3<length;i++) {
            if (data[i] || data[i+1] || data[i+2]!=1) continue;
            const uint8_t type=data[i+3]&31;
            if (data[i+3]&128 || !type || type>23) return false;
            start=true;
            types|=1u<<type;
            image|=type==1||type==5;
            i+=2;
        }
        if (!start) return false;
        memcpy(bytes+size,data,length);
        size+=length;
        return true;
    }
    bool complete() const {
        constexpr unsigned required=(1u<<7)|(1u<<8)|(1u<<5);
        return size && (types&required)==required;
    }
};

struct AvcFrame {
    iris_core &core;
    FrameArena &memory;
    BootReport &r;
    DecodeReport &d;
    AccessUnit &out;
    gk_avc_plan plan{};
    static_assert(gkAvcPictures<32 && gkAvcOutputs>=gkAvcPictures+2);
    static constexpr uint32_t all=(1u<<gkAvcPictures)-1u;
    uint32_t returned=0, consumed=0, stamps=0;
    bool eosInput=false;
    static constexpr unsigned done=0xff000001;
    iris_inst inst{gkAvcSid,H264_ENCODER};
    static int send(void *ctx,const void *p,uint32_t size) {
        if (size<12 || size>512 || (size&3)) return -300;
        const auto *w=static_cast<const uint32_t *>(p);
        if (w[0]!=size || w[2]!=gkAvcSid) return -301;
        return iris_hfi_queue_cmd_write_locked(static_cast<iris_core *>(ctx),p,size);
    }
    bool prepare(){
        static_assert(FrameArena::limit==gkAvcLimit);
        if (!memory.cpu || !memory.sync || memory.used || out.size || out.types ||
            gk_avc_layout(&plan,memory.iova) || plan.used>FrameArena::limit) return false;
        // Eight vertical luma bars and neutral chroma, no screen access.
        for (unsigned frame=0;frame<gkAvcPictures;frame++) {
            auto *base=memory.cpu+(plan.raw[frame]-plan.first);
            for (unsigned y=0;y<gkAvcHeight;y++)
                for (unsigned x=0;x<gkAvcWidth;x++)
                    base[y*gkAvcWidth+x]=uint8_t(24+28*((x/64+frame)%8));
            memset(base+gkAvcWidth*gkAvcHeight,128,gkAvcWidth*gkAvcHeight/2);
        }
        memory.used=plan.used;
        d.allocated=plan.used;
        memory.sync(memory.cpu,plan.used);
        return true;
    }
    int filled(const hfi_msg_session_fbd_compressed_pkt &b) {
        d.tag=b.output_tag;
        d.flags|=b.flags;
        if (b.error_type) {r.error=d.code=b.error_type;return -302;}
        if (b.flags&(HFI_BUFFERFLAG_DATACORRUPT|HFI_BUFFERFLAG_DROP_FRAME)) return -303;
        if (b.flags&HFI_BUFFERFLAG_EOS) {
            if (d.eos) return -304;
            ++d.eos;
        }
        if (!b.filled_len && (d.eos || r.phase>=19)) return 0;
        if (!b.filled_len || d.tag>=gkAvcOutputs || b.packet_buffer!=plan.output[d.tag] ||
            (returned&(1u<<d.tag)) || b.alloc_len>plan.capacity ||
            b.offset>plan.capacity || b.filled_len>plan.capacity-b.offset ||
            (b.alloc_len && (b.offset>b.alloc_len || b.filled_len>b.alloc_len-b.offset))) return -305;
        const uint32_t start=b.packet_buffer-memory.iova+b.offset;
        if (start>=memory.used || b.filled_len>memory.used-start) return -306;
        returned|=1u<<d.tag;
        ++d.out;
        d.filled+=b.filled_len;
        bool image=false;
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (!out.append(memory.cpu+start,b.filled_len,image)) return -307;
        d.digest=out.types;
        if (image) {
            d.pts=(uint64_t(b.time_stamp_hi)<<32)|b.time_stamp_lo;
            if (d.pts<gkAvcStampUs || (b.flags&HFI_BUFFERFLAG_TIMESTAMPINVALID)) return -308;
            const auto delta=d.pts-gkAvcStampUs;
            const auto idx=delta/gkAvcPeriodUs;
            if (delta%gkAvcPeriodUs || idx>=gkAvcPictures || (stamps&(1u<<idx))) return -308;
            stamps|=1u<<idx;
            d.matches=stamps;
            ++d.pic;
        }
        return 0;
    }
    int wait(uint32_t expected) {
        for (unsigned i=0;i<128;++i) {
            if (const int rc=waitMessage(core)) return rc;
            if (const int rc=inspectDebug(core,8)) return rc;
            auto *p=core.packet;
            const int n=qcom_iris_queue_read(&core.q,QcomIrisMsgQ,p,sizeof(core.packet));
            if (!n) continue;
            if (n<16 || (n&3) || p[0]!=unsigned(n)) return -309;
            ++r.replies;
            d.last=r.msg=p[1];
            if (p[1]==HFI_MSG_EVENT_NOTIFY) {
                if (n<int(sizeof(hfi_msg_event_notify_pkt))) return -310;
                if (p[3]==HFI_EVENT_SYS_ERROR || p[3]==HFI_EVENT_SESSION_ERROR) {
                    d.code=r.error=p[4];return -311;
                }
                if (p[2]!=gkAvcSid) return -312;
                continue;
            }
            if (p[2]!=gkAvcSid) return -312;
            if (p[1]==HFI_MSG_SESSION_EMPTY_BUFFER) {
                hfi_msg_session_empty_buffer_done_pkt b{};
                if (n<int(sizeof(b))) return -313;
                memcpy(&b,p,sizeof(b));
                if (p[3]) {r.error=d.code=p[3];return -314;}
                if (b.packet_buffer==0xdeadb000u && !eosInput) eosInput=true;
                else if (b.input_tag<gkAvcPictures && b.packet_buffer==plan.raw[b.input_tag] &&
                         !(consumed&(1u<<b.input_tag))) {
                    consumed|=1u<<b.input_tag;
                    ++d.in;
                } else return -315;
            } else if (p[1]==HFI_MSG_SESSION_FILL_BUFFER) {
                hfi_msg_session_fbd_compressed_pkt b{};
                if (n<int(sizeof(b))) return -316;
                memcpy(&b,p,sizeof(b));
                if (const int rc=filled(b)) return rc;
            } else if (p[1]==expected && expected!=done) {
                if (p[3]) {r.error=d.code=p[3];return -317;}
                return 0;
            } else return -318;
            if (expected==done && d.eos && consumed==all)
                return stamps==all && out.complete()?0:-319;
        }
        return -320;
    }
    int cmd(uint32_t type,uint32_t ack) {
        hfi_session_pkt packet{};
        iris_hfi_gen1_packet_session_cmd(&inst,&packet,type);
        if (int rc=send(&core,&packet,sizeof(packet))) return rc;
        return wait(ack);
    }
    int run(bool armed) {
        if (!armed || !r.separate || !r.live || !prepare()) return -321;
        const gk_gen1_channel sink{&core,send,gkAvcSid};
        r.phase=11;
        const auto open=session_open_packet(&inst,HFI_VIDEO_CODEC_H264);
        if (open.session_domain!=HFI_SESSION_TYPE_ENC) return -322;
        if (int rc=send(&core,&open,sizeof(open))) return rc;
        if (int rc=receive(core,HFI_MSG_SYS_SESSION_INIT,gkAvcSid)) return rc;
        ++r.encoderOpened;
        r.phase=12;
        if (gk_avc_submit(&sink,&plan,gkAvcConfigure)) return -323;
        if (gk_avc_submit(&sink,&plan,gkAvcBuffers)) return -324;
        r.phase=13;
        if (int rc=cmd(HFI_CMD_SESSION_LOAD_RESOURCES,HFI_MSG_SESSION_LOAD_RESOURCES)) return rc;
        r.phase=14;
        if (int rc=cmd(HFI_CMD_SESSION_START,HFI_MSG_SESSION_START)) return rc;
        r.phase=15;
        if (gk_avc_submit(&sink,&plan,gkAvcFrames)) return -325;
        if (int rc=wait(done)) return rc;
        r.phase=19;
        hfi_session_flush_pkt flush{{{sizeof(flush),HFI_CMD_SESSION_FLUSH},gkAvcSid},HFI_FLUSH_ALL};
        if (int rc=send(&core,&flush,sizeof(flush))) return rc;
        if (int rc=wait(HFI_MSG_SESSION_FLUSH)) return rc;
        r.phase=20;
        if (int rc=cmd(HFI_CMD_SESSION_STOP,HFI_MSG_SESSION_STOP)) return rc;
        if (int rc=cmd(HFI_CMD_SESSION_RELEASE_RESOURCES,HFI_MSG_SESSION_RELEASE_RESOURCES)) return rc;
        if (int rc=cmd(HFI_CMD_SYS_SESSION_END,HFI_MSG_SYS_SESSION_END)) return rc;
        ++r.encoderClosed;
        if (d.pic!=gkAvcPictures || d.in!=gkAvcPictures || !d.eos || !out.complete()) return -326;
        return 0;
    }
};
}
