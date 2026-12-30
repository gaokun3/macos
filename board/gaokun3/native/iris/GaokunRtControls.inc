// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by the encoder-enabled VtHost.cpp only. All guest control
// messages run on the user client's serialized request path.
static int encoderProperty(Session *s,const char *name,const gkrt::BplistView &bp,uint64_t node) {
    int64_t iv=0;
    if (!strcmp(name,"ProfileLevel")) {
        gkrt::ProfileLevelSpec spec{};
        char profile[80]{};
        if (!bp.readString(node,profile,sizeof profile)) return -12902;
        if (!gkrt::parseProfileLevel(profile,hevcSession(s),spec)) {
            gk_avc_add(GkRtProfileRefused,1);
            return -12902;
        }
        if (s->open && s->outputStreaming && int32_t(spec.profile)!=s->encProfile) return -12902;
        if (s->open && !s->outputStreaming &&
            setEncoderCtrl(s,hevcSession(s)?CidHevcProfile:CidH264Profile,spec.profile)) return -12902;
        s->encProfile=int32_t(spec.profile);
        s->rtProfile=spec.canonical;
    } else if (!strcmp(name,"DPBRequirements")) {
        uint32_t max=4;
        bool valid=true;
        if (!bp.forEachDict(node,[&](const char *k,uint64_t v){
            if (!strcmp(k,"NumberOfFrames")) {
                int64_t count=0;
                if (!bp.readInt64(v,count) || count<0 || count>gkrt::DpbState::MaxEntries) valid=false;
                else if (count) max=uint32_t(count);
            }
        }) || !valid) return -12902;
        s->rtLimit=max;
        gk_avc_add(GkRtRequirements,1);
    } else if (!strcmp(name,"EnableLowLatencyRateControl")) {
        if (!bp.readBool(node,s->rtLow)) return -12902;
    } else if (!strcmp(name,"AllowTemporalCompression")) {
        if (!bp.readBool(node,s->rtTemporal)) return -12902;
        if (s->open) applyGop(s);
    } else if (!strcmp(name,"OutputBitDepth")) {
        if (!bp.readInt64(node,iv) || (iv && iv!=8)) return -12902;
    } else if (!strcmp(name,"AverageBitRate") || !strcmp(name,"ConstantBitRate")) {
        if (!bp.readInt64(node,iv) || iv<=0) return -12902;
        const uint32_t rate=iv>160000000 ? 160000000u : iv<10000 ? 10000u : uint32_t(iv);
        if (s->open && setEncoderCtrl(s,CidBitrate,rate)) return -12911;
        s->encBitrate=rate;
    } else if (!strcmp(name,"MaxKeyFrameInterval") && bp.readInt64(node,iv) && iv>0) {
        s->encGopSize=iv>65535 ? 65535u : uint32_t(iv);
        if (s->open) applyGop(s);
    } else if (!strcmp(name,"MaxKeyFrameIntervalDuration") && bp.readInt64(node,iv) && iv>=0 && iv<=300) {
        s->encSeconds=uint32_t(iv);
        if (s->open) applyGop(s);
    } else if (!strcmp(name,"ExpectedFrameRate") && bp.readInt64(node,iv) && iv>0) {
        s->encFrameRate=iv>120 ? 120u : uint32_t(iv);
        if (s->open && !s->outputStreaming) {
            uint32_t parm[51]{};
            parm[0]=TypeOutputMplane;parm[3]=1;parm[4]=s->encFrameRate;
            if (ioctl(s,IocSParm,parm,sizeof parm,sizeof parm)) return -12902;
        }
        if (s->open) applyGop(s);
    }
    return 0;
}

static int setEncoderProperty(Session *s,const uint8_t *m,uint32_t n,bool multi) {
    if (!s || !s->encoder) return -12903;
    Param key,val;
    gkrt::BplistView bp{};
    if (!param(m,n,multi?cc(",pro"):cc(",val"),val) || !bp.init(val.value,val.size)) return -12902;
    if (!multi) {
        char name[96]{};
        if (!param(m,n,cc(",key"),key) || !plistString(key.value,key.size,name,sizeof name)) return -12902;
        return encoderProperty(s,name,bp,bp.top);
    }
    int error=0;
    if (!bp.forEachDict(bp.top,[&](const char *k,uint64_t v) {
        if (!error) error=encoderProperty(s,k,bp,v);
    })) return -12902;
    return error;
}

static void encoderReply(Client *c,const Header &h,const Session *s,const char *key) {
    Plist *p=new Plist();
    if (!p) { replyStatus(c,h,-12904);return; }
    uint8_t payload[512];
    const bool hevc=s && hevcSession(s);
    const uint32_t fps=s && s->encFrameRate ? s->encFrameRate : 30;
    const uint32_t rate=s && s->encBitrate ? s->encBitrate : 4000000;
    const uint32_t gop=s && s->encGopSize ? s->encGopSize : 30;
    int top=-1;
    if (!key) {
        const int keys[]={p->string("AverageBitRate"),p->string("ExpectedFrameRate"),
                          p->string("MaxKeyFrameInterval"),p->string("MaxKeyFrameIntervalDuration")};
        const int values[]={p->integer(rate),p->integer(fps),p->integer(gop),p->integer(s?s->encSeconds:0)};
        top=p->dict(keys,values,4);
    } else if (!strcmp(key,"ProfileLevel"))
        top=p->string(s && s->rtProfile ? s->rtProfile : hevc?"HEVC_Main_AutoLevel":"H264_High_AutoLevel");
    else if (!strcmp(key,"UsingHardwareAcceleratedVideoEncoder") || !strcmp(key,"RealTime"))
        top=p->boolean(true);
    else if (!strcmp(key,"AllowTemporalCompression")) top=p->boolean(!s || s->rtTemporal);
    else if (!strcmp(key,"AllowFrameReordering") || !strcmp(key,"AllowOpenGOP")) top=p->boolean(false);
    else if (!strcmp(key,"EnableLowLatencyRateControl")) top=p->boolean(s && s->rtLow);
    else if (!strcmp(key,"AverageBitRate") || !strcmp(key,"ConstantBitRate")) top=p->integer(rate);
    else if (!strcmp(key,"ExpectedFrameRate")) top=p->integer(fps);
    else if (!strcmp(key,"MaxKeyFrameInterval")) top=p->integer(gop);
    else if (!strcmp(key,"MaxKeyFrameIntervalDuration")) top=p->integer(s?s->encSeconds:0);
    else if (!strcmp(key,"NumberOfCores")) top=p->integer(1);
    else if (!strcmp(key,"MaxEncoderPixelRate")) top=p->integer(3840*2160*60);
    else if (!strcmp(key,"FieldCount")) top=p->integer(1);
    else if (!strcmp(key,"OutputBitDepth")) top=p->integer(8);
    if (top<0) replyStatus(c,h,-12900);
    else {
        Writer w(payload,sizeof payload);
        w.header(h.type,FlagReply,h.uuid,h.request);
        w.s32(cc(",err"),0);
        w.plist(key?cc(",val"):cc(",pro"),*p,top);
        sendToGuest(c,w,payload);
    }
    delete p;
}
