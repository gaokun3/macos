// The guest uses the same worker, command/message rings, descriptor
// leases and IRQ drain as the board. Only the hardware side is simulated.
#include "GaokunIrisRuntime.h"
#include "GaokunIrisCache.h"
#include "GaokunVideoHfi.h"
extern "C" {
volatile uint32_t vt_paravirt_stage=0,vt_paravirt_opens=0,vt_paravirt_messages=0;
int vt_paravirt_attach(){vt_paravirt_stage=2;return 0;}
int gaokun_vt_info_read(char *,size_t);
bool gaokun_iris_hevc_enabled();
}
static void fwHandleCmd(const void *,uint32_t);
static gaokun::video::gen1::iris_core chip{};
alignas(4096) static uint8_t shared[0x400000];
static auto *queueHeader=reinterpret_cast<qcom_iris_queue_table *>(shared);
static uint32_t *ringWords(unsigned id) {
    return reinterpret_cast<uint32_t *>(shared+sizeof(*queueHeader)+QCOM_IRIS_IFACEQ_QUEUE_SIZE*id);
}
static int deliver(qcom_iris_session *s,const void *packet,uint32_t n) {
    auto &h=queueHeader->q_hdr[QcomIrisMsgQ];
    auto *words=static_cast<const uint32_t *>(packet);
    CHECK(n>=12 && !(n&3) && n==words[0] && s->session_id==words[2]);
    CHECK(h.write_idx+n/4<h.q_size);
    memcpy(ringWords(QcomIrisMsgQ)+h.write_idx,packet,n);
    h.write_idx+=n/4;
    return 0;
}
static uint32_t readReg(void *,uint32_t off){CHECK(off==0xb000c);return 4;}
static void writeReg(void *,uint32_t off,uint32_t value) {
    CHECK((off==0xa0150 || off==0xa001c) && value==1);
    if (off==0xa0150) IOLockWakeup(&gDeviceLock,queueHeader,false);
}
static bool waitIrq(unsigned ms) {
    IOLockLock(&gDeviceLock);
    auto &cmd=queueHeader->q_hdr[0];
    auto &msg=queueHeader->q_hdr[QcomIrisMsgQ];
    if (cmd.read_idx==cmd.write_idx && msg.read_idx==msg.write_idx) {
        uint64_t end=0;
        clock_interval_to_deadline(ms,kMillisecondScale,&end);
        IOLockSleepDeadline(&gDeviceLock,queueHeader,end,THREAD_UNINT);
    }
    // Simulate one command at a time. Each reply travels through
    // IrisQueues.c and the production session-id routing in pump().
    if (cmd.read_idx!=cmd.write_idx) {
        const auto *p=ringWords(0)+cmd.read_idx;
        CHECK(p[0]>=12 && !(p[0]&3) && cmd.read_idx+p[0]/4<=cmd.write_idx);
        cmd.read_idx+=p[0]/4;
        fwHandleCmd(p,p[0]);
    }
    const bool signalled=msg.read_idx!=msg.write_idx;
    IOLockUnlock(&gDeviceLock);
    return signalled;
}
namespace gaokun::video::runtime {
int cycle(bool &thermalHold) {
    thermalHold=false;
    qcom_iris_vpu_io io{nullptr,readReg,writeReg,[](void*,unsigned){CHECK(false);}};
    BootReport report{};
    chip.io=&io;chip.report=&report;chip.q={shared,0x25800000};chip.waitIrq=waitIrq;
    qcom_iris_queues_init(&chip.q,nullptr);
    const int rc=pump(chip);
    CHECK(!rc && report.dec.wakeups && reclaim());
    return rc;
}
int map(IOMemoryDescriptor *memory,uint64_t first,uint64_t end,uint32_t *iova) {
    CHECK(memory->prepared && end>first && end<=memory->getLength());
    const uint64_t n=((end+4095)&~uint64_t(4095))-first;
    CHECK(n+first<=memory->getLength() && gNextIova+n<=0xe0000000);
    *iova=gNextIova;
    gNextIova+=uint32_t(n+4096);
    gIovaMap[*iova]={*iova,memory->backing+first,uint32_t(n),memory};
    return 0;
}
int unmap(uint32_t iova,uint64_t n) {
    auto it=gIovaMap.find(iova);
    CHECK(it!=gIovaMap.end() && it->second.bytes==n && it->second.desc->prepared);
    gIovaMap.erase(it);
    return 0;
}
}
static void waitForRelease(unsigned formats) {
    char stats[512]{};
    for (unsigned i=0;i<500;++i) {
        CHECK(gaokun_vt_info_read(stats,sizeof(stats))>0 && strstr(stats,"up=1") && strstr(stats,"fault=0 "));
        if (strstr(stats,"state=0 ")) break;
        IOSleep(10);
    }
    CHECK(strstr(stats,"state=0 ") && strstr(stats,"maps=0 bytes=0") && strstr(stats,"late=0 "));
    CHECK(iris_media_stats[0]==iris_media_stats[1] && iris_media_stats[9]==4*formats &&
          iris_media_stats[11]==4*formats && !iris_media_stats[12]);
    CHECK(__atomic_load_n(&vt_host_frames_out,__ATOMIC_RELAXED)==4*formats);
    CHECK(strstr(stats,"errors=0 hosterr=0 sessionerr=0"));
    puts(stats);
}
// Force close to enter while S_FMT has dropped the device lock to wait
// for the SESSION_INIT ack. The waiting thread cannot unmap this entry.
static std::mutex gate;
static std::condition_variable changed;
static bool pauseInit=false, initWaiting=false, closeWaiting=false;
static thread_local bool observingClose=false;
extern "C" void observeIrisSleep() {
    if (observingClose) {
        std::lock_guard<std::mutex> guard(gate);
        closeWaiting=true;
        changed.notify_all();
    }
}
static void pauseInitAck() {
    std::unique_lock<std::mutex> guard(gate);
    if (!pauseInit) return;
    IOLockUnlock(&gDeviceLock);
    initWaiting=true;
    changed.notify_all();
    CHECK(changed.wait_for(guard,std::chrono::seconds(2),[]{return !pauseInit;}));
    guard.unlock();
    IOLockLock(&gDeviceLock);
}
// Exercise the actual descriptor range helper including a short tail
// and a mid-buffer failure. No frame is deliverable after a partial sync.
static void testLargeCapture() {
    struct Memory {
        uint64_t bytes=0;
        unsigned calls=0, fail=0;
        uint64_t getLength() const { return (24u<<20)+4096; }
        int performOperation(int op,uint64_t at,uint64_t n) {
            CHECK(op==kIOMemoryIncoherentIOFlush && at==bytes && n && n<(8u<<20));
            CHECK(at+n<=getLength());
            if (++calls==fail) return -1;
            bytes+=n;
            return 0;
        }
    } m;
    CHECK(!gk_iris_cache_sync(&m,0) && !gk_iris_cache_sync(&m,m.getLength()+1) && !m.calls);
    CHECK(gk_iris_cache_sync(&m,m.getLength()) && m.bytes==m.getLength());
    m={};m.fail=2;
    CHECK(!gk_iris_cache_sync(&m,m.getLength()) && m.calls==2 && m.bytes<m.getLength());
}

extern bool testVp9Description(const uint8_t *,uint32_t);
static void testVp9Config(bool allowed) {
    uint8_t atom[]={0,0,0,20,'v','p','c','C',1,0,0,0,0,41,0x82,1,1,1,0,0};
    const auto ok=[&]{ return testVp9Description(atom,sizeof atom); };
    CHECK(ok()==allowed);
    for (unsigned n=0;n<sizeof atom;++n) CHECK(!testVp9Description(atom,n));
    atom[12]=2;CHECK(!ok());
    atom[14]=0xa2;CHECK(ok()==allowed);
    atom[12]=3;CHECK(!ok());
    atom[12]=2;atom[14]=0xa4;CHECK(!ok());
    atom[14]=0xc2;CHECK(!ok());
    atom[14]=0xa2;atom[19]=1;CHECK(!ok());
    atom[19]=0;atom[8]=0;CHECK(!ok());
}

static bool offerHevc=false,offerVp9=false;
extern "C" volatile uint32_t vt_host_error_stage;
static void waitForFailedSession() {
    char stats[512]{};
    for (unsigned i=0;i<400;i++) {
        CHECK(gaokun_vt_info_read(stats,sizeof(stats))>0 && strstr(stats,"up=1") && strstr(stats,"fault=0 "));
        if (strstr(stats,"state=0 ")) break;
        IOSleep(5);
    }
    fprintf(stderr,"%s\n",stats);
    CHECK(strstr(stats,"state=0 ") && strstr(stats,"maps=0 bytes=0") && strstr(stats,"hosterr=1 "));
    CHECK(testFailure && vt_host_error_stage==(testFault==1 ? 8u : testFault==3 ? 54u : 84u));
    CHECK(iris_media_stats[0]==iris_media_stats[1]);
}
static unsigned changeSize=0;
static std::atomic<bool> resizeNext{false};
static std::atomic<unsigned> reconfigured{0}, resizedPools{0};
static void testCloseAndCapabilities() {
    constexpr uint32_t h264=0x34363248, hevc=0x43564548;
    uint32_t id=0;
#ifdef GK3_IRIS_AVC
    CHECK(iris_media_devices()==2 && iris_media_is_up(1) && !iris_media_is_up(2));
    uint32_t avc=0;
    CHECK(iris_media_open(1,&avc)==0 && avc);
    uint32_t unsupported[52]={9,0,1280,720,0x30395056}; // VP9 encoder
    CHECK(iris_media_ioctl(1,avc,5,unsupported,sizeof(unsupported),sizeof(unsupported))==22);
    CHECK(iris_media_close(1,avc)==0);
#else
    CHECK(iris_media_devices()==1 && !iris_media_is_up(1));
#endif
    CHECK(iris_media_open(0,&id)==0 && id);
    auto sizes=[&](uint32_t format,bool supported) {
        uint32_t v[11]={0,format};
        const int r=iris_media_ioctl(0,id,74,v,sizeof(v),sizeof(v));
        if (supported) {
            CHECK(!r && v[3]==128 && v[4]==4096 && v[6]==128 && v[7]==4096);
        } else CHECK(r==22);
    };
    sizes(h264,true);
    sizes(hevc,offerHevc);
    testLargeCapture();
    testVp9Config(offerVp9);
    sizes(0x30395056,offerVp9); // VP9
    sizes(0x31305641,false); // AV1
    auto configure=[](uint32_t sid,uint32_t format,uint32_t width,uint32_t height) {
        uint32_t data[52]={10,0,width,height,format};
        return iris_media_ioctl(0,sid,5,data,sizeof(data),sizeof(data));
    };
    if (!offerHevc) CHECK(configure(id,hevc,1920,1080)==22);
    CHECK(configure(id,h264,96,128)==22 && configure(id,h264,1920,4097)==22);
    CHECK(gFwSessions.empty());
    CHECK(gaokun_iris_hevc_enabled()==offerHevc);
    pauseInit=true;
    std::thread setter([&]{CHECK(!configure(id,h264,1920,1080));});
    {
        std::unique_lock<std::mutex> guard(gate);
        CHECK(changed.wait_for(guard,std::chrono::seconds(2),[]{return initWaiting;}));
    }
    CHECK(configure(id,hevc,1920,1080)==16);
    std::thread closer([&]{observingClose=true; CHECK(!iris_media_close(0,id));});
    {
        std::unique_lock<std::mutex> guard(gate);
        CHECK(changed.wait_for(guard,std::chrono::seconds(2),[]{return closeWaiting;}));
    }
    CHECK(iris_media_close(0,id)==16);
    uint32_t second=0;
    CHECK(!iris_media_open(0,&second) && second!=id);
    {
        std::lock_guard<std::mutex> guard(gate);
        pauseInit=false;
        changed.notify_all();
    }
    setter.join();
    closer.join();
    CHECK(iris_media_close(0,id)==2);
    CHECK(!configure(second,offerHevc ? hevc : h264,384,256));
    uint32_t third=0;
    CHECK(!iris_media_open(0,&third) && !configure(third,h264,384,256));
    IOLockLock(&gDeviceLock);
    CHECK(gFwSessions.size()==2);
    IOLockUnlock(&gDeviceLock);
    std::thread first([&]{CHECK(!iris_media_close(0,second));});
    CHECK(!iris_media_close(0,third));
    first.join();
    IOLockLock(&gDeviceLock);
    CHECK(gFwSessions.empty() && gIovaMap.empty());
    for (auto *s:gCore.sessions) CHECK(!s);
    IOLockUnlock(&gDeviceLock);
    puts("PASS Gen1 format gates, close during INIT and two concurrent decoders");
}
static void reply(qcom_iris_session *s,uint32_t type,uint32_t a=0,uint32_t b=0) {
    uint32_t msg[]={24,type,s->session_id,0,a,b};
    CHECK(!deliver(s,msg,sizeof(msg)));
}
static void emitPicture(qcom_iris_session *s,FwBuf b,uint64_t stamp,bool last,bool first) {
    hfi_msg_session_fbd_uncompressed_plane0_pkt m{};
    m.shdr.hdr={sizeof(m),HFI_MSG_SESSION_FILL_BUFFER};
    m.shdr.session_id=s->session_id;
    m.stream_id=1; m.output_tag=b.index;
    m.packet_buffer=uint32_t(b.addr);
    m.time_stamp_hi=uint32_t(stamp>>32);
    m.time_stamp_lo=uint32_t(stamp);
    m.flags=last ? HFI_BUFFERFLAG_EOS : 0;
    m.picture_type=first ? HFI_GEN1_PICTURE_IDR : HFI_GEN1_PICTURE_P;
    m.alloc_len=b.size;
    if (!last) {
        uint32_t n=0;
        uint8_t *cpu=iovaToCpu(b.addr,&n);
        CHECK(cpu && b.size<=n);
        for (uint32_t i=0;i<b.size;++i) cpu[i]=uint8_t(i%2 || !s->g1.depth ? 0x5a : 0);
        m.filled_len=b.size;
    }
    CHECK(!deliver(s,&m,sizeof(m)));
}
static void fwProcess(qcom_iris_session *s,FwSession &fw) {
    while (!fw.pendingInputs.empty() && !fw.freeOutputs.empty()) {
        auto b=fw.pendingInputs.front(); fw.pendingInputs.erase(fw.pendingInputs.begin());
        auto out=fw.freeOutputs.front(); fw.freeOutputs.erase(fw.freeOutputs.begin());
        if (b.data_size) {
            uint32_t msg[]={36,HFI_MSG_SESSION_EMPTY_BUFFER,s->session_id,0,0,0,b.index,uint32_t(b.addr),0};
            CHECK(!deliver(s,msg,sizeof(msg)));
        }
        emitPicture(s,out,b.timestamp,!b.data_size,fw.decodedFrames++==0);
    }
}
#ifdef GK3_IRIS_AVC
#include "iris_vt_encoder_mock.inc"
#endif
static void fwHandleCmd(const void *msg,uint32_t n) {
    const uint32_t *p=(const uint32_t *)msg;
    CHECK(n>=12 && n==p[0] && !(n&3));
    auto *s=findCoreSession(p[2]);CHECK(s);
    FwSession &fw=gFwSessions[p[2]];
#ifdef GK3_IRIS_AVC
    if (s->encoder) { fwAvc(s,fw,p,n);return; }
#endif
    switch(p[1]) {
        case HFI_CMD_SYS_SESSION_INIT:
            CHECK(p[3]==HFI_SESSION_TYPE_DEC);
            pauseInitAck();
            fw.codec=p[4];
            CHECK(fw.codec==(s->codec==QcomIrisCodecH264 ? HFI_VIDEO_CODEC_H264 :
                            s->codec==QcomIrisCodecVp9 ? HFI_VIDEO_CODEC_VP9 : HFI_VIDEO_CODEC_HEVC));
            fw.id=p[2];
            fw.bitDepth=gNextDecBitDepth;
            reply(s,HFI_MSG_SYS_SESSION_INIT);break;
        case HFI_CMD_SESSION_SET_PROPERTY:
            if(p[4]==HFI_PROPERTY_PARAM_VDEC_OUTPUT_ORDER)fw.decodeOrder=p[5]==HFI_OUTPUT_ORDER_DECODE;
            break;
        case HFI_CMD_SESSION_SET_BUFFERS: CHECK(p[3]==5 || p[3]==6 || p[3]==7);break;
        case HFI_CMD_SESSION_LOAD_RESOURCES:reply(s,HFI_MSG_SESSION_LOAD_RESOURCES);break;
        case HFI_CMD_SESSION_START:reply(s,HFI_MSG_SESSION_START);break;
        case HFI_CMD_SESSION_CONTINUE:break;
        case HFI_CMD_SESSION_EMPTY_BUFFER:{
            CHECK(n==sizeof(hfi_session_empty_buffer_compressed_pkt));
            if (p[10]) {
                const uint8_t *start=iovaToCpu(p[12]);
                if (fw.codec==HFI_VIDEO_CODEC_VP9) CHECK(start && (start[0]>>6)==2);
                else CHECK(start && p[10]>=4 && !start[0] && !start[1] &&
                      (start[2]==1 || (!start[2] && start[3]==1)));
            } else CHECK(p[5]&HFI_BUFFERFLAG_EOS);
            fw.pendingInputs.push_back({p[11],p[12],p[9],p[10],(uint64_t(p[3])<<32)|p[4]});
            if (p[10] && fw.sentSettingsChange && resizeNext.exchange(false)) {
                uint32_t seq[]={0,HFI_MSG_EVENT_NOTIFY,s->session_id,HFI_EVENT_SESSION_SEQUENCE_CHANGED,
                    HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT_BUF_RESOURCES,5,
                    HFI_PROPERTY_PARAM_FRAME_SIZE,1,1280,736,
                    HFI_PROPERTY_PARAM_VDEC_PIXEL_BITDEPTH,2,
                    uint32_t(fw.bitDepth==0xa000au ? HFI_BITDEPTH_10 : HFI_BITDEPTH_8),
                    HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS,8,8,8,0,6,
                    HFI_PROPERTY_PARAM_VDEC_PIC_STRUCT,1,
                    HFI_INDEX_EXTRADATA_INPUT_CROP,28,1,0,0,0,1280,720};
                seq[0]=sizeof(seq);
                CHECK(!deliver(s,seq,sizeof(seq)));
                break;
            }
            if (!fw.sentSettingsChange) {
                uint32_t seq[]={0,HFI_MSG_EVENT_NOTIFY,s->session_id,HFI_EVENT_SESSION_SEQUENCE_CHANGED,
                    HFI_EVENT_DATA_SEQUENCE_CHANGED_INSUFFICIENT_BUF_RESOURCES,4,
                    HFI_PROPERTY_PARAM_FRAME_SIZE,1,s->src_width,s->src_height,
                    HFI_PROPERTY_PARAM_VDEC_PIXEL_BITDEPTH,2,
                    uint32_t(fw.bitDepth==0xa000au ? HFI_BITDEPTH_10 : HFI_BITDEPTH_8),
                    HFI_PROPERTY_PARAM_VDEC_DPB_COUNTS,8,8,8,0,5,
                    HFI_PROPERTY_PARAM_VDEC_PIC_STRUCT,1};
                seq[0]=sizeof(seq);
                CHECK(!deliver(s,seq,sizeof(seq)));
                fw.sentSettingsChange=true;
            }
            fwProcess(s,fw);break;
        }
        case HFI_CMD_SESSION_FILL_BUFFER:
            CHECK(n==sizeof(hfi_session_fill_buffer_pkt));
            if (p[3]) fw.freeOutputs.push_back({p[7],p[8],p[5],0,0});
            fwProcess(s,fw);break;
        case HFI_CMD_SESSION_RELEASE_BUFFERS:
            CHECK(p[6]==1 && p[7]==1);
            reply(s,HFI_MSG_SESSION_RELEASE_BUFFERS,1,p[8]);break;
        case HFI_CMD_SESSION_FLUSH:
            fw.freeOutputs.clear();
            if (p[3]==HFI_FLUSH_OUTPUT) {
                CHECK(fw.pendingInputs.size()==1);
                ++reconfigured;
            } else fw.pendingInputs.clear();
            reply(s,HFI_MSG_SESSION_FLUSH,p[3]);break;
        case HFI_CMD_SESSION_STOP:reply(s,HFI_MSG_SESSION_STOP);break;
        case HFI_CMD_SESSION_RELEASE_RESOURCES:reply(s,HFI_MSG_SESSION_RELEASE_RESOURCES);break;
        case HFI_CMD_SYS_SESSION_END:
            reply(s,HFI_MSG_SYS_SESSION_END);gFwSessions.erase(p[2]);break;
        default:CHECK(false);
    }
}
