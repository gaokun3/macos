// SPDX-License-Identifier: GPL-2.0-only
// Based on UniXNU-sheng/package/VideoProbe.cpp loadFirmwareImage and
// gaokun3/linux iris_firmware.c. This board has a monolithic signed MDT.
#include "GaokunPinnedDma.h"
#include <kern/task.h>
#include <mach/vm_param.h>
#include "GaokunUsb.h"
#include "GaokunFirmwareFile.h"
#include "GaokunVideoFirmware.h"
#include "GaokunVideoDecode.h"
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
#include "iris/GaokunAvcFrame.h"
#endif
#include <kern/thread.h>
#include <kern/clock.h>
extern "C" int armcpu_spi_attach(uint32_t,bool,void (*)(void *),void *,uint32_t *,uint64_t *);
extern "C" int armcpu_spi_mask(uint32_t,bool);
extern "C" __attribute__((weak)) int gaokun_scm_pas_acquire(void) { return 0; }
extern "C" __attribute__((weak)) int gaokun_scm_pas_release(void) { return 0; }
#include "GaokunVideoDomain.h"
#include "GaokunVideoPower.h"
#include "QcomScm.h"
#include "IrisInfo.h"
#include "QcomIrisIova.h"

#if GK3_IRIS_VT
#include "iris/GaokunIrisRuntime.h"
#endif
namespace gaokun::video {
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
// Single writer under gVideoBusy, immutable after a successful shutdown.
static gen1::AccessUnit fixture[cp::maxJobs]{};
static unsigned visible=0;
extern "C" unsigned gaokun_avc_fixture(const uint8_t **out);
extern "C" unsigned gaokun_avc_fixture(const uint8_t **out) {
    const unsigned ticket=__atomic_load_n(&visible,__ATOMIC_ACQUIRE);
    if (!ticket || ticket>cp::maxJobs || !out) return 0;
    const auto &v=fixture[ticket-1];
    if (!v.size || v.size>sizeof(v.bytes)) return 0;
    *out=v.bytes;
    return v.size;
}
// A read already holding a pointer remains valid even across a second run.
void withdrawFixture();
void withdrawFixture() {__atomic_store_n(&visible,0u,__ATOMIC_RELEASE);}
bool publishFixture(unsigned index);
bool publishFixture(unsigned index) {
    if (index>=cp::maxJobs || !fixture[index].complete()) return false;
    __atomic_store_n(&visible,index+1,__ATOMIC_RELEASE);
    return true;
}
#endif

namespace {
#include "IrisCache.inc"
#include "IrisScm.inc"
#include "IrisFirmware.inc"

static_assert(kPasId == QCOM_IRIS_PAS_ID && kIrisBasePa == QCOM_IRIS_BASE);
static_assert(QCOM_IRIS_IOVA_BASE == 0x25800000u && QCOM_IRIS_QUEUE_BYTES + QCOM_IRIS_SFR_SIZE <= 0x400000);
QcomMdtImage image;
gen1::iris_core core;

bool copySegments(FirmwareView &file) {
    auto *memory = IODeviceMemory::withRange(kFwRegionPa,kFwRegionSize);
    if (!memory) return false;
    auto *region = memory->map(kIOMapAnywhere|kIOMapWriteCombineCache);
    memory->release();
    if (!region) return false;
    auto *base = reinterpret_cast<uint8_t *>(region->getVirtualAddress());
    bool ok = base && region->getLength()==kFwRegionSize && region->getPhysicalAddress()==kFwRegionPa &&
              (region->getMapOptions()&kIOMapCacheMask)==kIOMapWriteCombineCache;
    for (unsigned i=0; ok && i<image.count; ++i) {
        const auto &s = image.segment[i];
        if (!s.load) continue;
        uint64_t offset = 0;
        ok = !qcom_mdt_place(&image,i,kFwRegionPa,kFwRegionSize,&offset) &&
             !FirmwareView::read(&file,s.file_offset,base+offset,s.file_size);
        if (ok && s.memory_size > s.file_size)
            bzero(base+offset+s.file_size,s.memory_size-s.file_size);
    }
    barrier();
    region->release();
    return ok;
}

// Stages 5/6 retain their polling proof. Frame probes enable the two
// wrapper sources only after the controller and the IRQ owner are ready.
constexpr uint32_t kMask = kIrisWrapperBase+0x10;
uint32_t rd(void *ctx, uint32_t off) {
    return static_cast<gkusb::Window *>(ctx)->read(off);
}
void wr(void *ctx, uint32_t off, uint32_t val) {
    auto &dev = *static_cast<gkusb::Window *>(ctx);
    if (off == kMask) val |= 0xc;
    dev.ptr[off/4] = val;
    barrier();
}
struct Wrapper {
    gkusb::Window &dev;
    uint32_t read(uint32_t off) const { return dev.read(off); }
    void write(uint32_t off, uint32_t val) { wr(&dev,off,val); }
};
void delay(void *, unsigned us) {
    if (us >= 1000) IOSleep((us+999)/1000);
    else IODelay(us);
}
// UniXNU-sheng VideoProbe.cpp (primary/irqThread). This bounded client
// drains the queue on its waiting kernel thread. The primary never
// touches the VPU, the trial's mapping or the caller's stack.
struct VideoIrq {
    bool attached=false;
    uint32_t pending=0, count=0;
};
VideoIrq interrupt{};
void primary(void *) {
    (void)armcpu_spi_mask(kIrqIntId,true);
    __atomic_add_fetch(&interrupt.count,1u,__ATOMIC_RELAXED);
    __atomic_store_n(&interrupt.pending,1u,__ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&interrupt.pending));
}
bool waitIrq(unsigned ms) {
    if (__atomic_exchange_n(&interrupt.pending,0u,__ATOMIC_ACQ_REL)) return true;
    if (armcpu_spi_mask(kIrqIntId,false)) return false;
    assert_wait_timeout(reinterpret_cast<event_t>(&interrupt.pending),THREAD_UNINT,ms,kMillisecondScale);
    if (__atomic_load_n(&interrupt.pending,__ATOMIC_ACQUIRE)) clear_wait(current_thread(),THREAD_AWAKENED);
    else thread_block(THREAD_CONTINUE_NULL);
    if (armcpu_spi_mask(kIrqIntId,true)) return false;
    return __atomic_exchange_n(&interrupt.pending,0u,__ATOMIC_ACQ_REL)!=0;
}
bool verifyPicture(const uint8_t *bytes,uint32_t n,const uint8_t *reference,uint32_t &word) {
    uint8_t digest[32];
    SHA256_CTX hash;
    SHA256_Init(&hash);
    SHA256_Update(&hash,bytes,n);
    SHA256_Final(digest,&hash);
    word=uint32_t(digest[0])<<24 | uint32_t(digest[1])<<16 | uint32_t(digest[2])<<8 | digest[3];
    return !memcmp(digest,reference,sizeof(digest));
}
// iris_vpu_prepare_pc checks the processor is idle and in WFI before
// asking firmware to quiesce. A busy VPU falls back to cold shutdown.
// This operation affects the video processor only.
unsigned prepareIdle() {
    for (unsigned i=0;i<40;++i) {
        const auto state=qcom_iris_vpu_pc_state(core.io);
        if (state==QcomIrisPcReady) return 1;
        if (state==QcomIrisPcPrepare) {
            if (gen1::iris_hfi_gen1_sys_pc_prep(&core)) return 2;
            return qcom_iris_vpu_pc_wait(core.io) ? 3 : 4;
        }
        IODelay(100);
    }
    return 5;
}
__attribute__((noinline)) int decodeFrame(gkusb::Window &dev, unsigned stage, FrameArena *mem, BootReport &r, const gen1::Clip &clip, const VideoShutdown *clocks = nullptr) {
    if (stage<7 || !r.separate || (stage<=15 && !mem)) return -226;
#if GK3_IRIS_VT
    if (stage>15 && stage!=runtime::serviceStage) return -226;
#else
    if (stage>15) return -226;
#endif
    if (!interrupt.attached) {
        if (armcpu_spi_attach(kIrqIntId,false,primary,nullptr,nullptr,nullptr)) return -227;
        interrupt.attached=true;
    }
    if (armcpu_spi_mask(kIrqIntId,true)) return -228;
    __atomic_store_n(&interrupt.pending,0u,__ATOMIC_RELEASE);
    const auto first=__atomic_load_n(&interrupt.count,__ATOMIC_ACQUIRE);
    const auto prior=dev.read(kMask);
    if (prior==UINT32_MAX || (prior&0xc)!=0xc) return -229;
    core.waitIrq=waitIrq;
    dev.ptr[kMask/4]=prior&~0xcu;
    barrier();
    int rc=-229;
    if (!(dev.read(kMask)&0xc) && !armcpu_spi_mask(kIrqIntId,false)) {
        rc=gen1::probe(core,5);
        if (!rc) {
#if GK3_IRIS_VT
            if (stage==runtime::serviceStage) rc=runtime::pump(core,clocks);
            else
#else
            (void)clocks;
#endif
            {
                rc=gen1::selectErrors(core);
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
                if (!rc && r.picture) {
                    gen1::AvcFrame enc{core,*mem,r,r.dec,fixture[r.picture->index]};
                    rc=enc.run(r.picture->ready && !r.picture->bank.held &&
                               r.picture->bank.attached==2 && r.picture->bank.seen==52);
                } else
#endif
                if (!rc) rc=gen1::decodeRuns(core,*mem,clip,verifyPicture,7+(stage-7)%3,stage>=13 ? 3 : 1);
                // The debug queue need not signal an IRQ. Collect late
                // hints even on timeout, before removing the mappings.
                const auto debugRc=gen1::inspectDebug(core,64);
                if (!rc) rc=debugRc;
                gen1::inspectSfr(core);
            }
            r.dec.ctl=dev.read(kIrisRegSciacmdArg0);
            r.dec.line=dev.read(kIrisRegIntrStatus);
            // The live owner returns only when all clients have closed.
            // It uses no diagnostic frame arena or session counter.
            if (!rc && (r.sessions || !mem
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
                        || r.encoderClosed
#endif
                        )) r.dec.pc=prepareIdle();
        }
    }
    dev.ptr[kMask/4]=prior;
    barrier();
    core.waitIrq=nullptr;
    if (armcpu_spi_mask(kIrqIntId,true) || dev.read(kMask)!=prior) return -228;
    r.dec.irqs=__atomic_load_n(&interrupt.count,__ATOMIC_ACQUIRE)-first;
    if (!rc && (!r.dec.irqs || !r.dec.wakeups)) return -230;
    return rc;
}

bool record(BootReport &r, ScmResult result) {
    r.scm0 = uint32_t(result.x0);
    r.scm1 = uint32_t(result.x1);
    return scmOk(result);
}
} // namespace

// __qcom_scm_is_call_available() takes owner + function ID as its
// argument, without the SMC64 bit. This never invokes the queried
// operations or takes ownership of an existing shared memory bridge.
static int serviceAvailable(uint32_t service,uint32_t command) {
    const auto id=qcom_scm_fn(service,command) & ~(1u<<30);
    const auto reply=scm(GK_SCM_SVC_INFO,GK_SCM_INFO_IS_CALL_AVAIL,1,id,0,0,0);
    return availability(reply.x0,reply.x1);
}
int queryAssignSupport() {
    return serviceAvailable(kSvcMp,GK_SCM_MP_ASSIGN);
}

void queryBootServices(BootReport &r) {
    constexpr uint8_t items[][2] = {
        {QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_IS_SUPPORTED},
        {QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_INIT_IMAGE},
        {QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_MEM_SETUP},
        {QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_AUTH_AND_RESET},
        {QCOM_SCM_SVC_PIL, QCOM_SCM_PAS_SHUTDOWN},
        {kSvcMp, kMpVideoVar},
        {QCOM_SCM_SVC_PIL, GK_SCM_PIL_PAS_GET_RSCTABLE},
        {kSvcMp, GK_SCM_MP_SHM_BRIDGE_ENABLE},
        {kSvcMp, GK_SCM_MP_SHM_BRIDGE_CREATE},
        {kSvcMp, GK_SCM_MP_SHM_BRIDGE_DELETE}
    };
    uint32_t bit = 1;
    for (auto &item : items) {
        const int supported=serviceAvailable(item[0],item[1]);
        if (supported<0) r.queryErrors |= bit;
        else if (supported) r.caps |= bit;
        bit <<= 1;
    }
}

int testBoot(unsigned stage, void *uc, uint32_t iova, BootReport &r, FirmwareDomain *child,
             const VideoShutdown &shutdown, FrameArena *frames) {
    if (r.separate!=(child!=nullptr) || (!child && !r.canBoot())) return -159;
    r.phase = 1;
    gkusb::Window dev;
    if (!uc || iova!=QCOM_IRIS_IOVA_BASE || !dev.open(kIrisBasePa,kIrisSize)) return -141;
    const qcom_iris_vpu_io io{&dev,rd,wr,delay};
    const auto mask = dev.read(kMask);
    if (mask == UINT32_MAX || dev.read(kIrisRegIntrStatus) || dev.read(kIrisRegSciacmdArg0) ||
        dev.read(kIrisRegCtrlInit)) return -142;
    FirmwareFile bytes;
    if (!bytes.load("/private/var/db/gaokun-video/qcvss8280.mbn",kIrisBytes,kIrisSha256)) return -156;
    struct Vector {
        const char *path;
        uint32_t size, count, lengths[4];
        uint8_t hash[32], reference[128];
    };
    #include "IrisVectors.inc"
    FirmwareFile sample;
    gen1::Clip clip{};
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
    if (r.picture) {
        if (stage!=7 || !child || !frames || !r.picture->cpu || r.picture->index>=cp::maxJobs || r.encoderProbe) return -335;
    } else
#endif
    if (stage>=7 && stage<=15) {
        if (!frames || !child) return -226;
        const auto &vec=vectors[stage>=13 ? stage-10 : stage-7];
        if (!sample.load(vec.path,vec.size,vec.hash)) return -258;
        clip={sample.data,sample.size,vec.reference,vec.lengths,vec.count};
    }
    FirmwareView file{bytes.data,bytes.size};
    auto info = validateElf32(file.data,file.size,image);
    if (!info.valid || info.isGen2 || info.memSpan!=kFwRegionSize ||
        !info.metaSize || info.metaSize>PAGE_SIZE) return -143;
    PinnedDma meta;
    bool preset = false;
    Wrapper hw{dev};
    struct ScmPasGuard {
        bool held = false;
        int acquire() {
            const int rc = gaokun_scm_pas_acquire();
            if (!rc) held = true;
            return rc;
        }
        ~ScmPasGuard() {
            if (held) (void)gaokun_scm_pas_release();
        }
    };
    const auto startPas = [&]() -> int {
        // Match the authenticated A690 cold boot and Linux DMA-coherent
        // metadata lifetime. Do not map the same page as both WB and WC.
        if ((r.caps & 0x3f)!=0x3f) return -159;
        ScmPasGuard pasGuard;
        if (pasGuard.acquire()) return -149;
        const auto support = scm(QCOM_SCM_SVC_PIL,QCOM_SCM_PAS_IS_SUPPORTED,1,kPasId,0,0,0);
        r.support0 = uint32_t(support.x0);
        r.support1 = uint32_t(support.x1);
        if (support.x0 || support.x1 != 1) return -157;
        struct { void *cpu; uint64_t pa; size_t bytes; } page{};
        // XNU IOKernelAllocateWithPhysicalRestrict turns a single page with
        // page alignment and a 32-bit limit into KMA_LOMEM. On arm64 there
        // is no vm_lopage_needed pool, so that can return any physical page.
        // Greater-than-page alignment keeps the explicit max_pnum in the
        // kmem_alloc_contig path without exposing a second page to firmware.
        const uint64_t physMask = pasMetadataMask() & ~(2ULL * PAGE_SIZE - 1);
        if (!meta.take(page,PAGE_SIZE,true,physMask)) return -144;
        if (!meta.verify(page,true)) return -145;
        const uint64_t pa = page.pa;
        if (pa & ~physMask) return -146;
        r.dma32 = pa < (1ull<<32);
        auto *buf = static_cast<uint8_t *>(page.cpu);
        bzero(buf,PAGE_SIZE);
        if (qcom_mdt_metadata(&image,FirmwareView::read,&file,buf,info.metaSize)) return -147;
        barrier();
        // Check the actual DMA mapping before passing it to PAS, as in
        // GaokunPas.inc. Linux packs the ELF headers and the hash segment
        // adjacently, omitting the padding in a monolithic .mbn.
        const auto &hash = image.segment[image.hash];
        if (memcmp(buf,file.data,image.header_size) ||
            memcmp(buf+image.header_size,file.data+hash.file_offset,hash.file_size))
            return -158;
        qcom_iris_vpu_preset(&io);
        preset = true;
        if ((dev.read(kMask)&0xc)!=0xc) return -148;
        r.phase = 2;
        if (!record(r,scm(QCOM_SCM_SVC_PIL,QCOM_SCM_PAS_INIT_IMAGE,2,kPasId,pa,0,0,1))) return -149;
        r.live = true;
        r.phase = 3;
        if (!record(r,scm(QCOM_SCM_SVC_PIL,QCOM_SCM_PAS_MEM_SETUP,3,kPasId,kFwRegionPa,info.memSpan,0)))
            return -150;
        if (!copySegments(file)) return -151;
        r.phase = 4;
        if (!record(r,scm(QCOM_SCM_SVC_PIL,QCOM_SCM_PAS_AUTH_AND_RESET,1,kPasId,0,0,0))) return -152;
        r.phase = 5;
        // Linux iris_platform_vpu2.c tz_cp_config_vpu2. The UC mapping
        // starts just above the reserved video region.
        if (!record(r,scm(kSvcMp,kMpVideoVar,4,0,0x25800000,0x01000000,0x24800000))) return -153;
        return 0;
    };
    const auto startChild = [&]() -> int {
        if (!child || !child->reset(hw)) return -199;
        r.phase=2;
        if (const auto rc=child->prepare()) return rc;
        if (const auto rc=child->connect(hw)) return rc;
        r.phase=3;
        if (!child->reset(hw) || !copySegments(file)) return -151;
        qcom_iris_vpu_preset(&io);
        preset=true;
        if ((dev.read(kMask)&0xc)!=0xc) return -148;
        r.phase=5;
        return child->start(hw);
    };
    int rc=child ? startChild() : startPas();
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
    auto bootAndStop=[&](bool mapped)->int {
        if (!rc && r.picture && !mapped) rc=-336;
#endif
    if (!rc) {
        r.phase = 6;
        core.io = &io;
        core.q = {static_cast<volatile uint8_t *>(uc),iova};
        core.report = &r;
        int err = qcom_iris_vpu_boot(&io,iova,qcom_iris_uc_region_size(),iova+QCOM_IRIS_QUEUE_BYTES,&r.status);
        if (err || (r.status&0xff)!=1) rc=-154;
        else if (stage>=7) {
            // Linux iris_core_init: reset the AHB bridge, hand the MVS0
            // island to the firmware and enable inter-frame gating.
            // This never enables CPU cluster suspend.
            if (!gk_iris_reset_bridge(&io)) rc=-264;
            else {
                r.dec.mode=1;
                if (!shutdown.hardwareMode(true)) rc=-265;
                else {
                    r.dec.mode|=2;
                    rc=decodeFrame(dev,stage,frames,r,clip,&shutdown);
                }
            }
        }
        else rc=gen1::probe(core,stage);
    }
    const auto *table = static_cast<const volatile qcom_iris_queue_table *>(uc);
    r.read = table->q_hdr[QcomIrisCmdQ].read_idx;
    r.written = table->q_hdr[QcomIrisCmdQ].write_idx;
    core.io = nullptr;
    core.report = nullptr;
    core.q = {};
    if (r.live) {
        if (child) {
            if (!child->stop(hw)) r.retained=true;
        } else {
            ScmPasGuard stopPas;
            if (stopPas.acquire()) {
                meta.retainForReboot();
                return rc ? rc : -155;
            }
            const auto stop = scm(QCOM_SCM_SVC_PIL,QCOM_SCM_PAS_SHUTDOWN,1,kPasId,0,0,0);
            r.stop0 = uint32_t(stop.x0);
            r.stop1 = uint32_t(stop.x1);
            r.live = !scmOk(stop);
        }
        // Never recycle a buffer or stop a clock on an unconfirmed shutdown.
        if (r.live) {meta.retainForReboot(); return rc ? rc : -155;}
        if (r.phase >= 5) {
            r.irq |= qcom_iris_vpu_clear(&io);
            // iris_vpu_clear_boot_handshake: avoid a stale CTRL_INIT on reuse.
            wr(&dev,kIrisRegCtrlInit,0);
            wr(&dev,kIrisRegSciacmdArg0,0);
            // iris_core_teardown unloads first, then powers down the
            // controller. Do not release DMA on an unconfirmed NoC drain.
            // Bring MVS0 back to verified software control even if the
            // transition partially failed. Do not gate an unowned island.
            if (r.dec.mode) {
                if (!shutdown.hardwareMode(false)) {r.retained=true;return rc ? rc : -266;}
                r.dec.mode|=8;
            }
            r.noc = qcom_iris_vpu_power_off_controller(&io);
            r.aonLpi=dev.read(0xe0004);
            r.cpuLpi=dev.read(kIrisWrapperBase+0x60); // diagnostic only on IRIS2
            r.debugLpi=dev.read(kIrisWrapperBase+0x58);
            if (!r.noc) {
                r.hwOff=shutdown.stopHardware();
                if (!r.hwOff) r.noc=-1;
            }
            if (r.noc && !rc) rc = -156;
        }
    }
#if defined(GK3_IRIS_ARP_TRIAL) && GK3_IRIS_VT
        if (r.picture) r.picture->drained=r.canRelease() && r.hwOff && child && child->reset(hw);
        return rc;
    };
    if (!rc && r.picture) {
        rc=cp::duringBoot(*r.picture,&bootAndStop,
            [](void *fn,bool ready){return (*static_cast<decltype(bootAndStop) *>(fn))(ready);});
        if (r.picture->bank.held) r.retained=true;
    } else rc=bootAndStop(false);
#endif
#ifdef GK3_IRIS_AVC
    // A lost END reply leaves the protected allocation with the hardware.
    // Only after reset and a full NoC drain may the worker reclaim it.
    if (stage==runtime::serviceStage && !runtime::closeEncoderAfterReset(
            child && r.canRelease() && r.hwOff && child->reset(hw))) {
        r.retained=true;
        if (!rc) rc=-339;
    }
#endif
    if (child && !child->finish(hw)) {
        r.retained=true;
        if (!rc) rc=-212;
    }
    if (preset && r.canRelease()) {dev.ptr[kMask/4]=mask; barrier();}
    return rc;
}
} // namespace gaokun::video
