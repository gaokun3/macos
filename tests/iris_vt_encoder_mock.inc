// SPDX-License-Identifier: GPL-2.0-only
// Gen1 firmware side of a real VtHost efrm exchange. Only the device DMA,
// status words and frame contents are modelled. No real surface identifiers.
#include "GaokunAvcLive.h"
static void codedResponse(qcom_iris_session *s,FwSession &fw,uint64_t stamp,bool eos) {
    CHECK(!fw.freeOutputs.empty());
    const auto b=fw.freeOutputs.front();
    fw.freeOutputs.erase(fw.freeOutputs.begin());
    hfi_msg_session_fbd_compressed_pkt msg{};
    msg.shdr.hdr={sizeof(msg),HFI_MSG_SESSION_FILL_BUFFER};
    msg.shdr.session_id=s->session_id;
    msg.packet_buffer=uint32_t(b.addr);msg.output_tag=b.index;
    msg.alloc_len=b.size;
    msg.time_stamp_hi=uint32_t(stamp>>32);msg.time_stamp_lo=uint32_t(stamp);
    if(eos)msg.flags=HFI_BUFFERFLAG_EOS;
    else {
        auto *out=iovaToCpu(b.addr);
        CHECK(out && b.size>128);
        unsigned used=0;
        auto add=[&](const uint8_t *bytes,size_t n) {
            const uint8_t start[]={0,0,0,1};
            memcpy(out+used,start,4);used+=4;
            memcpy(out+used,bytes,n);used+=unsigned(n);
        };
        const bool hevc=s->codec==QcomIrisCodecHevc;
        if(!fw.encodedFrames && hevc) {
            add(kHevcVps,sizeof kHevcVps);add(kHevcSpsEpb,sizeof kHevcSpsEpb);add(kHevcPps,sizeof kHevcPps);
        } else if(!fw.encodedFrames) {
            add(kH264Sps,sizeof(kH264Sps));add(kH264Pps,sizeof(kH264Pps));
        }
        if(fw.nextFrameKey) {
            if (hevc) add(kHevcIdr,sizeof kHevcIdr); else add(kH264Idr,sizeof kH264Idr);
            msg.flags=0x20;
            msg.picture_type=HFI_GEN1_PICTURE_IDR;
        } else {
            if (hevc) add(kHevcTrail,sizeof kHevcTrail); else add(kH264NonIdr,sizeof kH264NonIdr);
            msg.picture_type=HFI_GEN1_PICTURE_P;
        }
        msg.filled_len=used;
        ++fw.encodedFrames;fw.nextFrameKey=false;
    }
    CHECK(!deliver(s,&msg,sizeof(msg)));
}
static void fwAvc(qcom_iris_session *s,FwSession &fw,const uint32_t *p,uint32_t n) {
    switch(p[1]){
    case HFI_CMD_SYS_SESSION_INIT:
        CHECK(p[3]==HFI_SESSION_TYPE_ENC && p[4]==(s->codec==QcomIrisCodecHevc ? HFI_VIDEO_CODEC_HEVC : HFI_VIDEO_CODEC_H264));
        fw.encoder=true;fw.id=p[2];fw.codec=p[4];
        reply(s,HFI_MSG_SYS_SESSION_INIT);break;
    case HFI_CMD_SESSION_SET_PROPERTY:
        if(p[4]==HFI_PROPERTY_CONFIG_VENC_REQUEST_SYNC_FRAME){++fw.syncFrameRequests;fw.nextFrameKey=true;}
        if(p[4]==HFI_PROPERTY_PARAM_VENC_VIDEO_SIGNAL_INFO){++fw.signalColorInfoCount;fw.sawSignalColorInfo=p[7];}
        if(p[4]==HFI_PROPERTY_PARAM_VENC_SESSION_QP_RANGE_V2) {
            CHECK(s->codec==QcomIrisCodecHevc && p[0]==84);
            CHECK(p[5]==0x121212 && p[6]==255 && p[7]==7);
            CHECK(p[11]==0x202020 && p[12]==255 && p[13]==7);
            for (auto j:{8,9,10,14,15,16,17,18,19,20}) CHECK(!p[j]);
        }
        if(p[4]==HFI_PROPERTY_CONFIG_VENC_INTRA_PERIOD){fw.sawGop=p[5]+1;CHECK(!p[6]);}
        if(p[4]==HFI_PROPERTY_CONFIG_VENC_TARGET_BITRATE)fw.sawBitrate=p[5];
        break;
    case HFI_CMD_SESSION_SET_BUFFERS:
        if(p[3]==4) CHECK(p[4]==204800 && p[8]==0x01000000);
        else CHECK(p[8]>=0x25c00000);
        break;
    case HFI_CMD_SESSION_LOAD_RESOURCES:reply(s,HFI_MSG_SESSION_LOAD_RESOURCES);break;
    case HFI_CMD_SESSION_START:reply(s,HFI_MSG_SESSION_START);break;
    case HFI_CMD_SESSION_FILL_BUFFER:{
        hfi_session_fill_buffer_pkt b{};
        CHECK(n==sizeof(b));memcpy(&b,p,n);
        CHECK(!b.stream_id && b.packet_buffer);
        fw.freeOutputs.push_back({b.output_tag,b.packet_buffer,b.alloc_len,0,0});break;
    }
    case HFI_CMD_SESSION_EMPTY_BUFFER:{
        hfi_session_empty_buffer_uncompressed_pkt b{};
        CHECK(n==sizeof(b));memcpy(&b,p,n);
        if (b.flags&HFI_BUFFERFLAG_EOS) {
            codedResponse(s,fw,0,true);break;
        }
        const auto *src=iovaToCpu(b.packet_buffer);
        CHECK(src && src[0]==0x33 && src[s->enc_stride*s->enc_scanline]==0xcc);
        hfi_msg_session_empty_buffer_done_pkt m{};
        uint32_t hdr[]={sizeof(m),HFI_MSG_SESSION_EMPTY_BUFFER,s->session_id};
        memcpy(&m,hdr,sizeof(hdr));m.input_tag=b.input_tag;m.packet_buffer=b.packet_buffer;
        CHECK(!deliver(s,&m,sizeof(m)));
        codedResponse(s,fw,(uint64_t(b.time_stamp_hi)<<32)|b.time_stamp_lo,false);
        break;
    }
    case HFI_CMD_SESSION_CONTINUE:break;
    case HFI_CMD_SESSION_FLUSH:fw.freeOutputs.clear();reply(s,HFI_MSG_SESSION_FLUSH,p[3]);break;
    case HFI_CMD_SESSION_STOP:reply(s,HFI_MSG_SESSION_STOP);break;
    case HFI_CMD_SESSION_RELEASE_RESOURCES:reply(s,HFI_MSG_SESSION_RELEASE_RESOURCES);break;
    case HFI_CMD_SYS_SESSION_END:reply(s,HFI_MSG_SYS_SESSION_END);gFwSessions.erase(p[2]);break;
    default:CHECK(false);
    }
}
