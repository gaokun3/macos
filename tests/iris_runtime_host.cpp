// SPDX-License-Identifier: GPL-2.0-only
// Exercise the real worker, ring, shutdown and lease accounting. Only
// XNU/IOKit, the device MMIO and the SMMU itself are simulated.
#include <atomic>
#include <cassert>
#include <cstdio>
#define GK_IRIS_CUSTOM_PERF_HOOKS 1
#include "GaokunIrisRuntime.cpp"
#include "gaokun_vt_evidence.h"

task_t kernel_task=nullptr;
static unsigned attaches=0;
static std::atomic<unsigned> mediaBurstCalls{0}, mediaBurstLastMs{0}, gpuSubmitWakeCalls{0};
extern "C" {
volatile uint32_t iris_media_stats[14]={};
volatile uint32_t vt_host_frames_out=0, vt_host_errors=0;
volatile uint32_t vt_host_frames_dropped=0, vt_host_frames_skipped=0, vt_host_error_stage=0, vt_host_dbuf_cancelled=0;
volatile int32_t vt_host_error_value=0;
volatile uint32_t vt_paravirt_stage=0, vt_paravirt_opens=0, vt_paravirt_messages=0;
int vt_paravirt_attach() { ++attaches; vt_paravirt_stage=2; return 0; }
void observeIrisSleep() {}
void gaokun_perf_notify_media_burst(unsigned ms) {
    mediaBurstLastMs.store(ms);
    mediaBurstCalls.fetch_add(1u);
}
void gaokun_dcvs_notify_submit(void) {
    gpuSubmitWakeCalls.fetch_add(1u);
}
}

namespace {
using namespace gaokun::video;
alignas(4096) uint8_t bytes[0x400000];
BootReport report{};
gen1::iris_core chip{};
std::atomic<bool> irq{false};
unsigned mapped=0, unmaps=0, reclaimed=0;
bool failMap=false, failUnmap=false;
std::atomic<bool> useClockModel{false}, jamAckLatch{false}, jamPllLock{false}, faultPollMode{false};
std::atomic<unsigned> vccWritesAfterFault{0};
struct VccModel {
    uint32_t gcc[kGccVideoPageSize/4]{}, cc[kVideoccSize/4]{};
    bool latchSeen=false, faultInjected=false;
    VccModel() {
        gcc[kGccVideoAxi0Cbcr/4]=0x80000220;
        gcc[kGccVideoAhbCbcr/4]=0x80000008;
        gcc[kGccVideoXoCbcr/4]=kCbcrClkOff;
        cc[kVccMvs0cGdscr/4]=cc[kVccMvs0Gdscr/4]=kGdscSwCollapse;
        cc[kVccMvs0cDiv/4]=1;
        cc[kVccMvs0Div/4]=2;
    }
    static uint32_t rd(void *p, sm8550_video_cc_window w, uint32_t off) {
        auto &m=*static_cast<VccModel *>(p);
        uint32_t &r=(w==Sm8550VideoGcc) ? m.gcc[off/4] : m.cc[off/4];
        auto high=[&](bool set){ r=(r&0x7fffffffu)|(uint32_t(set)<<31); };
        if (w==Sm8550VideoCc) {
            if (off==kVccPll0Base) {
                if (faultPollMode.load() && (r&(1u<<14)) && !m.faultInjected) {
                    m.faultInjected=true;
                    return UINT32_MAX;
                }
                high(!(jamPllLock.load() && m.latchSeen) && (m.cc[(off+kVccPllOpmodeOff)/4]&1u));
                if ((r&(1u<<14)) && !jamAckLatch.load()) r|=(1u<<13);
                else r&=~(1u<<13);
            }
            if (off==kVccMvs0CmdRcgr) { r&=~1u; high(!(r&2u)); }
            if (off==kVccMvs0cGdscr || off==kVccMvs0Gdscr) high(!(r&kGdscSwCollapse));
        }
        if ((w==Sm8550VideoGcc && off!=0) || off==kVccMvs0cCbcr ||
            off==kVccMvs0Cbcr || off==kVccAhbCbcr || off==kVccXoCbcr)
            high(!(r&kCbcrEnable));
        return r;
    }
    static void wr(void *p, sm8550_video_cc_window w, uint32_t off, uint32_t val) {
        auto &m=*static_cast<VccModel *>(p);
        uint32_t &r=(w==Sm8550VideoGcc) ? m.gcc[off/4] : m.cc[off/4];
        if (w==Sm8550VideoCc && m.faultInjected &&
            (off==kVccPll0Base+kVccPllLValOff || off==kVccPll0Base+kVccPllAlphaOff ||
             (off==kVccPll0Base && (val&(1u<<14))==0 && (r&(1u<<14))!=0 && (val&1u)!=0)))
            vccWritesAfterFault.fetch_add(1u);
        if (w==Sm8550VideoCc && off==kVccPll0Base && (val&(1u<<14))) m.latchSeen=true;
        r=val;
    }
    static void vccDelay(void *, unsigned) {}
};
uint32_t fakeRead(void *,uint32_t) {return 0;}
void fakeWrite(void *,uint32_t reg,uint32_t value) {assert(value==1 && reg==0xa001c);}
void delay(void *,unsigned) {}
bool wait(unsigned ms) {
    assert(ms<=100);
    IOSleep(2);
    return irq.exchange(false);
}
void inject(unsigned count,bool edge) {
    auto *t=reinterpret_cast<qcom_iris_queue_table *>(bytes);
    auto &h=t->q_hdr[QcomIrisMsgQ];
    auto *base=reinterpret_cast<uint32_t *>(bytes+sizeof(*t)+QCOM_IRIS_IFACEQ_QUEUE_SIZE*QcomIrisMsgQ);
    for (unsigned i=0;i<count;++i) {
        auto *data=base+h.write_idx;
        assert(h.write_idx+4<h.q_size);
        data[0]=16;data[1]=HFI_MSG_SYS_SESSION_END;data[2]=0x12345;data[3]=0;
        h.write_idx+=4;
    }
    irq.store(edge);
}
template<class F> void until(F done) {
    const uint64_t end=deadline(4000);
    while (!done()) {
        assert(mach_absolute_time()<end);
        IOLockUnlock(owner.lock);
        IOSleep(5);
        IOLockLock(owner.lock);
    }
}
}
namespace gaokun::video::runtime {
static std::atomic<int> nextStart{0};
static bool proveShutdown=false;
static std::atomic<unsigned> starts{0};
int cycle(bool &thermalHold) {
    ++starts;
    const int refused=nextStart.exchange(0);
    thermalHold=refused==1 || refused==3;
    if (refused==3) return kVideoBudgetHold;
    if (refused) return kVideoThermalHold;
    qcom_iris_vpu_io io{nullptr,fakeRead,fakeWrite,delay};
    memset(bytes,0,sizeof(bytes));
    chip.io=&io;chip.report=&report;chip.q={bytes,0x25800000};
    chip.waitIrq=wait;
    qcom_iris_queues_init(&chip.q,nullptr);
    int result=0;
    if (useClockModel.load()) {
        VccModel vcc;
        sm8550_video_cc_io vio{&vcc,VccModel::rd,VccModel::wr,VccModel::vccDelay};
        ClockRun run{};
        assert(run.prepare(vio) && run.inspect(vio) && run.start(vio));
        const VideoShutdown sh{run,vio};
        assert(sh.hardwareMode(true));
        result=pump(chip,&sh);
        assert(sh.hardwareMode(false) && sh.stopHardware() && run.finish(vio) && run.restored);
    } else {
        result=pump(chip);
    }
    assert(reclaim());
    if (proveShutdown) confirmColdShutdown();
    ++reclaimed;
    return result;
}
int map(IOMemoryDescriptor *m,uint64_t first,uint64_t end,uint32_t *iova) {
    assert(m->prepared==1 && first<end && end<=m->getLength());
    if (failMap) return -ENOMEM;
    *iova=0x25c00000+mapped++*65536;
    return 0;
}
int unmap(uint32_t iova,uint64_t length) {
    assert(iova>=0x25c00000 && length && !(length%4096));
    if (failUnmap) return -EIO;
    ++unmaps;
    return 0;
}
}

int main(int argc, char **argv) {
    using namespace gaokun::video::runtime;
    using namespace gaokun::video;
    assert(!published() && !QcomIrisDeviceReady());
    if (argc>1 && (!strcmp(argv[1],"flush") || !strcmp(argv[1],"no-proof"))) {
        proveShutdown=!strcmp(argv[1],"flush");
        assert(!publishAtBoot(false));
        auto *lock=QcomIrisDeviceLock();
        auto *core=QcomIrisDeviceCore();
        IOLockLock(lock);
        assert(!qcom_iris_core_get(core));
        gk_iris_quarantine(nullptr,HFI_MSG_SESSION_FLUSH);
        assert(!QcomIrisDeviceReady());
        until([]{return !owner.running && !owner.winding;});
        assert(owner.fault==HFI_MSG_SESSION_FLUSH);
        if (proveShutdown) {
            assert(QcomIrisDeviceReady() && qcom_iris_core_get(core)==-EAGAIN);
            owner.retryAt=0;
            assert(qcom_iris_core_get(core)==-EAGAIN); // existing usage
            qcom_iris_core_put(core);
            qcom_iris_session prev{};
            core->sessions[0]=&prev;
            assert(qcom_iris_core_get(core)==-EAGAIN);
            core->sessions[0]=nullptr;
            assert(!qcom_iris_core_get(core) && !owner.fault && owner.flushRestarts==1);
            qcom_iris_core_put(core);
            until([]{return !owner.running && !owner.winding;});
        } else {
            qcom_iris_core_put(core);
            assert(!QcomIrisDeviceReady() && qcom_iris_core_get(core)==-ENODEV);
        }
        IOLockUnlock(lock);
        puts("PASS lost FLUSH rearm only after cold teardown, no clients and no leases");
        return 0;
    }
    if (argc>1 && !strcmp(argv[1],"thermal")) {
        constexpr int missing=gaokun::thermal::kInvalidDeciC;
        static_assert(!canStartVideo(0xfe,500,true,490,0) && !canStartVideo(0xff,0,true,490,0));
        static_assert(canStartVideo(0xff,550,false,missing,UINT32_MAX));
        static_assert(!canStartVideo(0xff,551,false,510,0));
        static_assert(canStartVideo(0xff,628,true,611,2));
        static_assert(canStartVideo(0xff,649,true,649,2));
        static_assert(canStartVideo(0xff,650,true,610,0));
        static_assert(canStartVideo(0xff,749,true,749,2));
        static_assert(!canStartVideo(0xff,750,true,610,0));
        static_assert(!canStartVideo(0xff,540,true,750,0));
        static_assert(!canStartVideo(0xff,540,true,0,UINT32_MAX));
        static_assert(!canStartVideo(0xff,540,true,650,UINT32_MAX));
        static_assert(!canStartVideo(0xff,628,true,611,3));
        static_assert(!canStartVideo(0xff,628,true,missing,2));
        static_assert(!canStartVideo(0xff,628,true,611,UINT32_MAX));
        static_assert(canStartVideo(0xff,550,true,missing,UINT32_MAX));
        assert(!publishAtBoot());
        auto *core=QcomIrisDeviceCore();
        auto *lock=QcomIrisDeviceLock();
        IOLockLock(lock);
        nextStart.store(1);
        assert(qcom_iris_core_get(core)==-EAGAIN);
        assert(owner.result==kVideoThermalHold && !owner.starting && !owner.running);
        assert(!owner.fault && !owner.maps && !owner.bytes && !core->usage);
        assert(QcomIrisDeviceReady() && gaokun_iris_hevc_enabled());
        for(unsigned n=0;n<12;++n)assert(qcom_iris_core_get(core)==-EAGAIN);
        assert(starts==1 && owner.cycles==0);
        until([]{return mach_absolute_time()>=owner.retryAt;});
        nextStart.store(3);
        assert(qcom_iris_core_get(core)==-EAGAIN);
        assert(owner.result==kVideoBudgetHold && !owner.running && !owner.starting);
        assert(QcomIrisDeviceReady() && !owner.fault && !owner.maps && !owner.bytes);
        for(unsigned n=0;n<12;++n) assert(qcom_iris_core_get(core)==-EAGAIN);
        until([]{return mach_absolute_time()>=owner.retryAt;});
        assert(starts==2 && !qcom_iris_core_get(core));
        assert(starts==3 && owner.cycles==1 && !owner.result && !owner.retryAt);
        qcom_iris_core_put(core);
        until([]{return !owner.running && !owner.winding;});
        assert(!owner.fault && reclaimed==1 && !owner.maps && !core->usage);
        // An unrelated return with the same number must still quarantine.
        nextStart.store(2);
        assert(qcom_iris_core_get(core)==-EIO);
        assert(!QcomIrisDeviceReady() && owner.fault==102 && starts==4);
        IOLockUnlock(lock);
        puts("PASS pre-power thermal refusal, bounded re-open and unrelated fault quarantine");
        return 0;
    }
    if (argc>1 && !strcmp(argv[1],"boot")) {
        assert(publish()==-ENXIO && !qualified());
        assert(!publishAtBoot() && published() && QcomIrisDeviceReady());
        assert(!qualified() && gaokun_iris_hevc_enabled());
        assert(publishAtBoot()==-EALREADY && publish()==-EALREADY && attaches==1);
        char text[512]{};
        GkVtStats stats{};
        assert(gaokun_vt_info_read(text,sizeof(text)) && gk_stats_parse(text,&stats));
        assert(stats.mask==7 && !stats.runs && gk_stats_idle(&stats));
        puts("PASS automatic VT registration independent of diagnostic bits");
        return 0;
    }
    if (argc>1 && (!strcmp(argv[1],"rate-fault") || !strcmp(argv[1],"pll-lock"))) {
        const bool isRateFault=!strcmp(argv[1],"rate-fault");
        assert(!publishAtBoot() && published() && QcomIrisDeviceReady());
        auto *core=QcomIrisDeviceCore();
        auto *lock=QcomIrisDeviceLock();
        IOLockLock(lock);
        useClockModel.store(true);
        if (isRateFault) faultPollMode.store(true);
        else jamPllLock.store(true);
        assert(!qcom_iris_core_get(core));
        uint32_t sessionErr=0;
        qcom_iris_session_ops ops{};
        ops.context=&sessionErr;
        ops.failed=[](void *ctx, qcom_iris_session *, uint32_t err) {
            *static_cast<uint32_t *>(ctx)=err;
        };
        qcom_iris_session s4k{};
        s4k.ops=&ops;
        s4k.state=QcomIrisStreaming;
        s4k.src_width=3840u; s4k.src_height=2160u;
        s4k.g1.rate_measured=true; s4k.g1.measured_fps=60u;
        core->sessions[0]=&s4k;
        until([]{return !owner.running && !owner.winding;});
        assert(owner.fault==0x30007u && sessionErr==0x30007u && !QcomIrisDeviceReady());
        assert(__atomic_load_n(&dvfs.errors,__ATOMIC_RELAXED)==1u);
        assert(__atomic_load_n(&dvfs.coreMHz,__ATOMIC_ACQUIRE)==0u);
        if (isRateFault) assert(vccWritesAfterFault.load()==0u);
        core->sessions[0]=nullptr;
        qcom_iris_core_put(core);
        assert(reclaimed==1 && qcom_iris_core_get(core)==-ENODEV);
        IOLockUnlock(lock);
        printf("PASS iris runtime fail-closed abort on %s (fault=0x%x)\n", argv[1], owner.fault);
        return 0;
    }
    for (unsigned n=7;n<13;++n) record(n,0,4);
    assert(publish()==-ENXIO && attaches==0);
    record(13,0,12);
    record(13,0,11);
    assert(publish()==-ENXIO);
    record(13,0,12);
    record(7,-225,0);
    assert(publish()==-ENXIO);
    record(13,0,12);
    record(14,0,12);
    assert(!gaokun_iris_hevc_enabled());
    record(15,0,12);
    assert(!publish() && published() && QcomIrisDeviceReady());
    assert(gaokun_iris_hevc_enabled() && attaches==1);
    assert(publish()==-EALREADY && attaches==1);
    char info[512]{};
    GkVtStats before{},after{};
    assert(!gk_stats_parse("GK3VT off, verified mask=7",&before));
    assert(gaokun_vt_info_read(info,sizeof(info)) && gk_stats_parse(info,&before) && gk_stats_idle(&before));
    after=before;
    after.in=after.out=after.pic=4;
    after.queued=12;after.created=after.closed=after.runs=1;
    after.rx=10;
    assert(!gk_stats_match(&before,&after,4,true)); // simulated, no client
    after.opens=1;after.messages=8;
    assert(gk_stats_match(&before,&after,4,true));
    before.result=-102;
    assert(gk_stats_match(&before,&after,4,true));
    after.result=-102;
    assert(!gk_stats_match(&before,&after,4,true));
    after.result=0;before.fault=102;
    assert(!gk_stats_match(&before,&after,4,true));
    before.fault=0;before.result=0;
    ++after.dropped;assert(!gk_stats_match(&before,&after,4,true));--after.dropped;
    ++after.skipped;assert(!gk_stats_match(&before,&after,4,true));--after.skipped;
    ++after.hosterr;assert(!gk_stats_match(&before,&after,4,true));--after.hosterr;
    ++after.maps;assert(!gk_stats_match(&before,&after,4,true));--after.maps;
    after.state=3;assert(!gk_stats_match(&before,&after,4,true));
    auto *core=QcomIrisDeviceCore();
    auto *lock=QcomIrisDeviceLock();
    IOLockLock(lock);
    useClockModel.store(true);
    const unsigned burstsBefore=mediaBurstCalls.load();
    const unsigned gpuBefore=gpuSubmitWakeCalls.load();
    assert(!qcom_iris_core_get(core) && !qcom_iris_core_get(core));
    assert(owner.running && core->usage==2 && owner.cycles==1);
    assert(mediaBurstCalls.load()==burstsBefore+1u && mediaBurstLastMs.load()==180u);
    assert(gpuSubmitWakeCalls.load()==gpuBefore+1u);
    {
        // Attach a 1080p60 session -> must stay at 240 MHz (0 switches).
        qcom_iris_session s1080{};
        s1080.state=QcomIrisStreaming;
        s1080.src_width=1920u; s1080.src_height=1088u;
        s1080.g1.rate_measured=true; s1080.g1.measured_fps=60u;
        core->sessions[0]=&s1080;
        IOLockUnlock(lock);
        IOSleep(15);
        IOLockLock(lock);
        assert(__atomic_load_n(&dvfs.coreMHz,__ATOMIC_ACQUIRE)==240u);
        assert(__atomic_load_n(&dvfs.switches,__ATOMIC_RELAXED)==0u);
        // Upgrade to 4K60 HEVC Main10 -> must dynamically scale up to 444 MHz (1332 MHz PLL0)!
        s1080.src_width=3840u; s1080.src_height=2160u;
        s1080.caps[QcomIrisCapBitDepth].value=0xa000au;
        until([]{return __atomic_load_n(&dvfs.coreMHz,__ATOMIC_ACQUIRE)==444u;});
        assert(__atomic_load_n(&dvfs.sourceMHz,__ATOMIC_ACQUIRE)==1332u);
        assert(__atomic_load_n(&dvfs.switches,__ATOMIC_RELAXED)>=1u);
        char dvfsRow[256]{};
        assert(gaokun_video_dvfs_read(dvfsRow,sizeof(dvfsRow))>0 &&
               strstr(dvfsRow,"GK3VDVFS en=1 burst=1 mhz=444 src=1332")!=nullptr);
        // Idle paused session advances its rate_window_ms without reporting demand so resume gets a fresh 500ms window.
        s1080.g1.measured_fps=0u; s1080.g1.queued_frames=0u; s1080.g1.rate_window_ms=1ULL;
        assert(computeVideoDemandLocked(5000ULL)==0u && s1080.g1.rate_window_ms==5000ULL);
        core->sessions[0]=nullptr;
    }
    // Verify gk-media-burst=0 suppresses bursts cleanly.
    __atomic_store_n(&gMediaBurstCached,0,__ATOMIC_RELEASE);
    const unsigned suppressedBefore=mediaBurstCalls.load();
    gk_iris_notify_media_burst();
    assert(mediaBurstCalls.load()==suppressedBefore);
    __atomic_store_n(&gMediaBurstCached,1,__ATOMIC_RELEASE);
    // A single IRQ for more than a full batch, followed by a lost edge.
    inject(515,true);
    until([]{return owner.late==515 || owner.fault;});
    assert(!owner.fault && owner.replies==515);
    inject(1,false);
    until([]{return owner.late==516 || owner.fault;});
    assert(!owner.fault);
    auto *m=IOBufferMemoryDescriptor::inTaskWithOptions(kernel_task,0,32768,16384);
    QcomIrisBuffer a{},b{};
    assert(QcomIrisDeviceMap(m,32767,2,&a)==-EINVAL);
    failMap=true;
    assert(QcomIrisDeviceMap(m,0,4096,&a)==-ENOMEM && !m->prepared && m->refs==1);
    failMap=false;
    assert(!QcomIrisDeviceMap(m,4101,4096,&a) && a.offset==4096 && a.bytes==8192);
    assert(!QcomIrisDeviceAllocate(1024,&b) && b.bytes==PAGE_SIZE);
    assert(owner.maps==2 && owner.bytes==8192+PAGE_SIZE && m->prepared && m->refs==2);
    QcomIrisDeviceRelease(&a);
    QcomIrisDeviceRelease(&b);
    assert(!owner.maps && !owner.bytes && !m->prepared && m->refs==1 && !owner.fault);
    qcom_iris_core_put(core); qcom_iris_core_put(core);
    until([]{return !owner.running && !owner.winding;});
    assert(!owner.fault && reclaimed==1 && mapped==unmaps);
    assert(!qcom_iris_core_get(core) && owner.cycles==2);
    // ACK_LATCH timeout during 4K scale-up freezes DVFS cleanly (err=1) without faulting core!
    {
        jamAckLatch.store(true);
        qcom_iris_session s4k{};
        s4k.state=QcomIrisStreaming;
        s4k.src_width=3840u; s4k.src_height=2160u;
        s4k.g1.rate_measured=true; s4k.g1.measured_fps=60u;
        core->sessions[0]=&s4k;
        until([]{return __atomic_load_n(&dvfs.errors,__ATOMIC_RELAXED)>=1u;});
        assert(!owner.fault && owner.running && __atomic_load_n(&dvfs.coreMHz,__ATOMIC_ACQUIRE)==240u);
        core->sessions[0]=nullptr;
        jamAckLatch.store(false);
    }
    assert(!QcomIrisDeviceMap(m,0,8192,&a));
    assert(!QcomIrisDeviceAllocate(4096,&b));
    // Quarantine after an unmap failure. A racing close may drop the
    // caller's handles but must leave the actual descriptors pinned.
    failUnmap=true;
    QcomIrisDeviceRelease(&a);
    QcomIrisDeviceRelease(&b);
    assert(owner.maps==2 && owner.fault && !QcomIrisDeviceReady() && m->prepared && m->refs==2);
    assert(qcom_iris_core_get(core)==-ENODEV);
    failUnmap=false;
    qcom_iris_core_put(core);
    until([]{return !owner.running && !owner.winding;});
    assert(reclaimed==2 && !owner.maps && !owner.bytes && mapped==unmaps && !m->prepared && m->refs==1);
    m->release();
    IOLockUnlock(lock);
    char text[384]={};
    assert(gaokun_vt_info_read(text,sizeof(text))>0 && strstr(text,"maps=0 bytes=0") && strstr(text,"up=0"));
    puts("PASS VT publication, IRQ batching, lost edge, autosuspend, restart and DMA quarantine");
}
