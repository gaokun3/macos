// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gaokun3 (SC8280XP) ADSP Attach-Only SMEM + GLINK (`adsp_apps`) + GPR Probe.
// gk-spk=1 + EFI handoff attach CoreAudio. gk-mic=1 optionally publishes
// input to coreaudiod. Only a live input client can start capture.
// Offline bring-up (no published service) via root-only kern.gaokun_adsp_probe:
//   1 = Strictly read-only SMEM (0x80900000) + SMP2P (item 443) + GLINK item
//       (478/479/480) survey. Zero MMIO/SMEM/TCSR/IPCC writes.
//   2 = Attach-only GLINK bring-up to the UEFI-booted ADSP (qcom,broken-reset):
//       zero PAS/SCM calls, zero ADSP reset! Attaches IPCC SPI 229 (INTID 261),
//       opens GLINK channel "adsp_apps", sends GPR APM_CMD_GET_SPF_STATE
//       (0x01001021), and records APM_CMD_RSP_GET_SPF_STATE + remote channels.
//   3 = request and release the two hardware and four clock votes through Q6PRM.
//   4 = while those votes are held, read the VA core ID and clock registers.
//   5 = restore the WSA clock gates after a read-only SoundWire survey.
//   6 = configure and close a stereo AudioReach graph, without starting it.
//   7 = read GR0/GR1 twice for the Q6APM route. No power or CB changes.
//   8 = map/unmap zeroed playback slots only after the graph and route checks.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <libkern/c++/OSMetaClass.h>
#include <kern/task.h>
#include <mach/kmod.h>
#include "ShengAudioAbi.h"
#include "GaokunAdspSafe.h"
#include <IOKit/IODeviceMemory.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <sys/errno.h>
#include <pexpert/pexpert.h>

#include "GaokunAdspBoard.h"
#include "GaokunAdspClocks.h"
#include "GaokunAdspGraph.h"
#include "GaokunAdspSwr.h"
#include "GaokunAdspPcm.h"
#include "GaokunAdspCapture.h"
#include "GaokunVaMic.h"
#include "GaokunMicBias.h"
#include "GaokunAdspDma.h"
#include "GaokunIpcc.h"
#include "GaokunMediaRoutes.h"
#include "GaokunReadBus.h"
#include "GaokunUsb.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
extern volatile int32_t native_audio_service[8];
void gaokun_audio_service_static_init(void) __asm__("__GLOBAL__sub_I_ShengAudioService.cpp");
void sheng_audio_service_start(void);
IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t);
int sheng_audio_request(uint32_t);
IOBufferMemoryDescriptor *gaokun_input_memory(uint32_t);
#include "QcomGlink.h"
#include "QcomScm.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"
int gaokun_adsp_probe_now(unsigned stage);
void gaokun_speaker_start(void);
int gaokun_adsp_info_read(char *out, size_t cap);
}

namespace {

using namespace gaokun::adsp_board;

static_assert(gaokun::ipcc::kRegSend == QCOM_IPCC_SEND &&
              gaokun::ipcc::kRegRecvId == QCOM_IPCC_RECV_ID &&
              gaokun::ipcc::kRegRecvEnable == QCOM_IPCC_RECV_ENABLE &&
              gaokun::ipcc::kRegRecvDisable == QCOM_IPCC_RECV_DISABLE &&
              gaokun::ipcc::kRegRecvClear == QCOM_IPCC_RECV_CLEAR &&
              gaokun::ipcc::kNoPendingIrq == QCOM_IPCC_NONE &&
              gaokun::ipcc::kClientAop == QCOM_IPCC_CLIENT_AOP &&
              gaokun::ipcc::kClientLpass == QCOM_IPCC_CLIENT_LPASS &&
              gaokun::ipcc::kSignalGlinkQmp == QCOM_IPCC_SIGNAL_GLINK_QMP &&
              gaokun::ipcc::kSignalSmp2p == QCOM_IPCC_SIGNAL_SMP2P &&
              gaokun::ipcc::makeId(QCOM_IPCC_CLIENT_LPASS, QCOM_IPCC_SIGNAL_SMP2P) ==
                  ((uint32_t(QCOM_IPCC_CLIENT_LPASS) << 16) | QCOM_IPCC_SIGNAL_SMP2P));

struct Window {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;
};

bool mapWin(Window &w, uint64_t pa, uint64_t len) {
    if (w.va) return true;
    IODeviceMemory *mem = IODeviceMemory::withRange(pa, len);
    w.map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    if (mem) mem->release();
    if (!w.map || !w.map->getVirtualAddress() || w.map->getLength()!=len ||
        w.map->getPhysicalAddress()!=pa || (w.map->getMapOptions()&kIOMapCacheMask)!=kIOMapInhibitCache) {
        OSSafeReleaseNULL(w.map);
        return false;
    }
    w.va = reinterpret_cast<volatile uint8_t *>(w.map->getVirtualAddress());
    return true;
}

Window gSmemW{};
QcomSmem gSmem{};
QcomSmemPartition gPart{};
QcomSmp2p gP2p{};
SlaveSnapshot gSlave{};
QcomGlink gGlink{};
QcomGlinkChannel *gAudioCh = nullptr;

// Receive intent buffers for adsp_apps (8 x 512 B = 4 KiB, kept off stack).
constexpr uint32_t kIntentSize  = 512U;
constexpr uint32_t kIntentCount = 8U;
uint8_t gIntentStorage[kIntentSize * kIntentCount]{};

bool gBusy = false;
bool gIrqAttached = false;
bool gGlinkStarted = false;
uint32_t gPending = 0;

struct AdspState {
    uint32_t stage = 0, token = 0x100, rejected = 0;
    int pre = -1;
    int      error = 0;
    uint32_t itemMask = 0; // bit0=443, 1=429, 2=478, 3=479, 4=480, 8=part(0,2), 9=global
    int32_t  slaveBits = -1;
    uint32_t desc[4]{};
    uint32_t txSize = 0;
    uint32_t rxSize = 0;
    uint32_t ipccIrqs = 0;
    uint32_t glinkVer = 0;
    uint32_t glinkBroken = 0;
    uint32_t chUp = 0;
    uint32_t rxMsgs = 0;
    uint32_t txMsgs = 0;
    uint32_t spfSent = 0;
    uint32_t spfGot = 0;
    uint32_t spfStatus = 0;
    uint32_t lastGprOp = 0;
    uint32_t basicStatus = 0;
    uint32_t preserved = 0;
    char     unknownNames[96]{};
    char     crashText[64]{};
};
AdspState gState{};
ClockVotes gVotes{};
PrmReply gPrm{};
PlaybackGraph gGraph{};
GraphReply gGraphReply{};
PcmQueue pcm{};
MicQueue input{};

volatile uint8_t *findItem(uint16_t id, uint32_t *sizeOut) {
    uint32_t at = 0, bytes = 0;
    if (qcom_smem_find(&gSmem, &gPart, id, &at, &bytes) != QcomSmemOk) return nullptr;
    if (sizeOut) *sizeOut = bytes;
    return gSmemW.va + at;
}

int allocSmemItem(uint16_t id, uint32_t size) {
    gaokun::ipcc::ScopedSmemMutex lock{};
    if (!lock.locked()) return -EBUSY;
    const int rc = qcom_smem_alloc(&gSmem, &gPart, id, size);
    return rc == QcomSmemExists ? 0 : rc;
}

void readCrashString() {
    gState.crashText[0] = '\0';
    QcomSmemPartition global{};
    uint32_t at = 0, size = 0;
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) != QcomSmemOk) return;
    if (qcom_smem_find(&gSmem, &global, kItemCrash, &at, &size) != QcomSmemOk || !size) return;
    size_t n = 0;
    for (; n + 1U < sizeof(gState.crashText) && n < size; ++n) {
        const char c = static_cast<char>(gSmemW.va[at + n]);
        if (!c) break;
        gState.crashText[n] = (c >= 32 && c < 127) ? c : '.';
    }
    gState.crashText[n] = '\0';
}

void wakeAdsp(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&gPending));
}

void onAdspIpcc(uint16_t client, uint16_t signal, void *) {
    if (client != gaokun::ipcc::kClientLpass) return;
    __atomic_add_fetch(&gState.ipccIrqs, 1U, __ATOMIC_RELAXED);
    if (signal == gaokun::ipcc::kSignalGlinkQmp) wakeAdsp(1U);
    else if (signal == gaokun::ipcc::kSignalSmp2p) wakeAdsp(2U);
}

void kickGlink(void *) {
    (void)gaokun::ipcc::send(gaokun::ipcc::kProtoMproc,
                             gaokun::ipcc::kClientLpass,
                             gaokun::ipcc::kSignalGlinkQmp);
}

void onChannelState(void *, QcomGlinkChannel *, int up) {
    gState.chUp = up ? 1U : 0U;
}

void onChannelRx(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t length) {
    if (pcm.consume(data,length) || input.consume(data,length)) return;
    if (gPrm.expected && gPrm.consume(data,length)) return;
    if (gGraphReply.expected && gGraphReply.consume(data,length)) return;
    const SpfReply r = parseGprReply(data, length);
    gState.lastGprOp = r.opcode;
    if (!gState.spfSent || !r.matches(gState.token)) {
        ++gState.rejected;
        return;
    }
    if (r.opcode == kOpApmRspGetSpfState) {
        gState.spfGot = 1U;
        gState.spfStatus = r.spfStatus;
    } else if (r.opcode == kOpGprBasicRspResult && r.basicOpcode == kOpApmGetSpfState) {
        gState.basicStatus = r.basicStatus;
    }
}

uint32_t waitMs(uint32_t ms) {
    uint32_t bits = __atomic_exchange_n(&gPending, 0U, __ATOMIC_ACQ_REL);
    if (bits) return bits;
    assert_wait_timeout(reinterpret_cast<event_t>(&gPending), THREAD_UNINT, ms, kMillisecondScale);
    bits = __atomic_exchange_n(&gPending, 0U, __ATOMIC_ACQ_REL);
    if (bits) {
        clear_wait(current_thread(), THREAD_AWAKENED);
        return bits;
    }
    thread_block(THREAD_CONTINUE_NULL);
    return __atomic_exchange_n(&gPending, 0U, __ATOMIC_ACQ_REL);
}

int runStage1Survey() {
    if (!mapWin(gSmemW, kSmemBase, kSmemSize)) {
        gState.error = -ENOMEM;
        return -ENOMEM;
    }
    gSmem = {gSmemW.va, kSmemSize};
    uint32_t mask = 0;
    gState.pre=-1;
    (void)PE_parse_boot_argn("gk-adsp-pre",&gState.pre,sizeof(gState.pre));
    gState.slaveBits = -1;
    gState.txSize = gState.rxSize = 0;
    for (unsigned i = 0; i < 4U; ++i) gState.desc[i] = 0;

    if (qcom_smem_partition(&gSmem, kHostApps, kRemotePidAdsp, &gPart) == QcomSmemOk) {
        mask |= 1U << 8;
        const uint16_t ids[5] = {
            kItemSmp2pIn, kItemSmp2pOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx,
        };
        for (unsigned i = 0; i < 5U; ++i) {
            uint32_t sz = 0;
            volatile uint8_t *p = findItem(ids[i], &sz);
            if (!p) continue;
            mask |= 1U << i;
            if (ids[i] == kItemGlinkDesc && sz >= 16U) {
                auto *d = reinterpret_cast<volatile uint32_t *>(p);
                for (unsigned k = 0; k < 4U; ++k) gState.desc[k] = d[k];
            } else if (ids[i] == kItemGlinkTx) {
                gState.txSize = sz;
            } else if (ids[i] == kItemGlinkRx) {
                gState.rxSize = sz;
            }
        }
        uint32_t inBytes=0;
        volatile uint8_t *in=findItem(kItemSmp2pIn,&inBytes);
        if (gSlave.load(reinterpret_cast<volatile uint32_t *>(in),inBytes)) {
            QcomSmp2p view{};
            view.in = gSlave.words;
            view.local_pid = kHostApps;
            view.remote_pid = kRemotePidAdsp;
            if (qcom_smp2p_check_in(view.in, kHostApps, kRemotePidAdsp) == 0) {
                const int idx = qcom_smp2p_find_in(&view, "slave-kernel");
                if (idx >= 0) gState.slaveBits = static_cast<int32_t>(qcom_smp2p_in_value(&view, idx));
            }
        }
    }
    QcomSmemPartition global{};
    if (qcom_smem_partition(&gSmem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) == QcomSmemOk) {
        mask |= 1U << 9;
    }
    readCrashString();
    gState.itemMask = mask;
    gState.stage = 1U;
    gState.error = (mask & (1U << 8)) ? 0 : -ENOENT;
    return gState.error;
}

// Follow UniXNU-sheng AdspProbe's master-kernel/slave-kernel service.
// The ADSP is started by firmware. Only initialise a newly allocated
// APPS item. Existing stop and restart state belongs to the previous OS.
void kickSmp2p() {
    (void)gaokun::ipcc::send(gaokun::ipcc::kProtoMproc,
                             gaokun::ipcc::kClientLpass,
                             gaokun::ipcc::kSignalSmp2p);
}
int waitForDsp() {
    if (!gP2p.out) {
        int result = 0;
        {
            gaokun::ipcc::ScopedSmemMutex lock{};
            if (!lock.locked()) return -EBUSY;
            result = qcom_smem_alloc(&gSmem, &gPart, kItemSmp2pOut, QCOM_SMP2P_ITEM_BYTES);
        }
        if (result!=QcomSmemOk && result!=QcomSmemExists) return -ENOMEM;
        uint32_t size=0;
        auto *out=reinterpret_cast<volatile uint32_t *>(findItem(kItemSmp2pOut,&size));
        if (!out || size<QCOM_SMP2P_ITEM_BYTES) return -EINVAL;
        if (result==QcomSmemOk) {
            qcom_smp2p_init_out(&gP2p,out,kHostApps,kRemotePidAdsp);
            if (qcom_smp2p_add_entry(&gP2p,"master-kernel")<0) return -EIO;
            kickSmp2p();
        } else {
            if (qcom_smp2p_check_in(out,kRemotePidAdsp,kHostApps)) return -EINVAL;
            QcomSmp2p view{};
            view.in=out;
            const int index=qcom_smp2p_find_in(&view,"master-kernel");
            if (index<0 || qcom_smp2p_in_value(&view,index)) return -EBUSY;
            gP2p.local_pid=kHostApps;
            gP2p.remote_pid=kRemotePidAdsp;
            gP2p.out=out;
        }
    }
    uint64_t deadline=0;
    clock_interval_to_deadline(5000,kMillisecondScale,&deadline);
    do {
        uint32_t size=0;
        auto *in=reinterpret_cast<volatile uint32_t *>(findItem(kItemSmp2pIn,&size));
        if (gSlave.load(in,size)) {
            gP2p.in=gSlave.words;
            uint32_t value=0,changed=0;
            if (qcom_smp2p_service(&gP2p,"slave-kernel",&value,&changed)) kickSmp2p();
            gState.slaveBits=int32_t(value);
            if (value&kSmp2pStopped) {readCrashString();return -EIO;}
            if (value&kSmp2pReady) return 0;
        }
        (void)waitMs(25);
    } while (mach_absolute_time()<deadline);
    return -ETIMEDOUT;
}

int serviceSlave() {
    uint32_t inSize=0;
    const auto *in=reinterpret_cast<volatile uint32_t *>(findItem(kItemSmp2pIn,&inSize));
    if (!gSlave.load(in,inSize)) return -EIO;
    uint32_t slave=0,changed=0;
    if (qcom_smp2p_service(&gP2p,"slave-kernel",&slave,&changed)) kickSmp2p();
    if (slave&kSmp2pStopped) {readCrashString(); return -EIO;}
    gState.slaveBits=int32_t(slave);
    return 0;
}

int runStage2AttachGlink() {
    int err = runStage1Survey();
    if (err) return err;
    gState.stage=2;
    if (!mayAttach(gState.pre,gState.slaveBits,gState.crashText)) return -ENXIO;
    if (!gaokun::ipcc::ensureSmemMutex()) {
        gState.error = -ENOMEM;
        return -ENOMEM;
    }

    if (!gIrqAttached) {
        const int rc = gaokun::ipcc::registerClient(gaokun::ipcc::kClientLpass, onAdspIpcc, nullptr);
        if (rc != 0) {
            gState.error = rc;
            return rc;
        }
        if (!gaokun::ipcc::enableSignal(gaokun::ipcc::kClientLpass, gaokun::ipcc::kSignalGlinkQmp) ||
            !gaokun::ipcc::enableSignal(gaokun::ipcc::kClientLpass, gaokun::ipcc::kSignalSmp2p)) {
            gState.error = -EIO;
            return -EIO;
        }
        gIrqAttached = true;
    }

    if (int rc=waitForDsp()) return rc;
    gState.itemMask|=3u;
    if (!gGlinkStarted) {
        if (!(gState.itemMask & (1U << 2))) {
            err = allocSmemItem(kItemGlinkDesc, 32U);
            if (err) { gState.error = err; return err; }
        }
        if (!(gState.itemMask & (1U << 3))) {
            err = allocSmemItem(kItemGlinkTx, kGlinkFifoSize);
            if (err) { gState.error = err; return err; }
        }
        uint32_t descSz = 0, txSz = 0, rxSz = 0;
        volatile uint8_t *desc = findItem(kItemGlinkDesc, &descSz);
        volatile uint8_t *txf  = findItem(kItemGlinkTx, &txSz);
        volatile uint8_t *rxf  = findItem(kItemGlinkRx, &rxSz);
        if (!desc || descSz < 16U || !txf || !txSz) {
            gState.error = -ENOENT;
            return -ENOENT;
        }
        auto *d = reinterpret_cast<volatile uint32_t *>(desc);
        // Linux qcom_glink_smem layout: d[0]=tx_tail, d[1]=tx_head, d[2]=rx_tail, d[3]=rx_head.
        const QcomGlinkFifo tx = {&d[1], &d[0], txf, txSz};
        const QcomGlinkFifo rx = {&d[3], &d[2], rxf, rxf ? rxSz : 0U};
        if (!attachGlink(gGlink,tx,rx,kickGlink)) return -EINVAL;
        gState.preserved=unsigned(bool(d[0]|d[1]|d[2]|d[3]));
        const QcomGlinkClient client{onChannelState, onChannelRx};
        gAudioCh = qcom_glink_channel(&gGlink, "adsp_apps", kIntentSize, kIntentCount,
                                      gIntentStorage, &client, nullptr, 1);
        if (!gAudioCh) return -ENOMEM;
        gGlinkStarted = true;
    }

    ++gState.token;
    gState.basicStatus=0;
    gState.spfSent = 0;
    gState.spfGot = 0;
    gState.spfStatus = 0;
    gState.lastGprOp = 0;

    uint64_t deadline = 0;
    clock_interval_to_deadline(3000, kMillisecondScale, &deadline);
    while (mach_absolute_time() < deadline) {
        if (!gGlink.rx.data) {
            uint32_t rxSz = 0;
            if (volatile uint8_t *rxf = findItem(kItemGlinkRx, &rxSz)) {
                if (!validFifo(*gGlink.rx.head,*gGlink.rx.tail,rxSz)) return -EINVAL;
                qcom_glink_set_rx(&gGlink, rxf, rxSz);
            }
        }
        if (const int rc=serviceSlave()) return rc;
        qcom_glink_poll(&gGlink);
        if (gAudioCh && gAudioCh->up && !gState.spfSent) {
            uint8_t pkt[kSpfQueryBytes]{};
            const uint32_t len = buildGetSpfStatePacket(pkt, kClientProbePort, gState.token);
            if (qcom_glink_send(&gGlink, gAudioCh, pkt, len) == QcomGlinkOk) {
                gState.spfSent = 1U;
                qcom_glink_poll(&gGlink);
            }
        }
        if (gState.spfGot || gState.basicStatus || gGlink.broken) break;
        (void)waitMs(25U);
    }

    gState.glinkVer = gGlink.version_agreed;
    gState.glinkBroken = gGlink.broken;
    gState.rxMsgs = gGlink.rx_messages;
    gState.txMsgs = gGlink.tx_messages;
    strlcpy(gState.unknownNames, gGlink.unknown_names, sizeof(gState.unknownNames));
    const bool ready=gState.spfGot && gState.spfStatus==1 && gState.chUp && !gGlink.broken;
    gState.stage=ready ? 3U : 2U;
    return ready ? 0 : (gGlink.broken || gState.basicStatus ? -EIO :
                        (gState.spfGot ? -EAGAIN : -ETIMEDOUT));
}

// One outstanding command per GLINK owner. Never count a basic success
// or a late reply to another request as a resource grant.
template<class Reply>
int exchange(const uint8_t *packet,uint32_t bytes,Reply &reply,uint32_t &status,bool &sent) {
    struct Clear { Reply &r; ~Clear(){r.expected=0;} } clear{reply};
    if (!packet || !bytes || !reply.expected || sent) return -EINVAL;
    uint64_t deadline=0;
    clock_interval_to_deadline(1500,kMillisecondScale,&deadline);
    do {
        if (!gAudioCh || !gAudioCh->up || serviceSlave()) return -EIO;
        if (qcom_glink_poll(&gGlink)<0 || gGlink.broken) return -EIO;
        if (!sent) {
            // A late/duplicate response cannot acknowledge an unsent packet.
            if (reply.done) return -EIO;
            const int rc=qcom_glink_send(&gGlink,gAudioCh,packet,bytes);
            if (rc!=QcomGlinkOk && rc!=QcomGlinkAgain) return -EIO;
            sent=rc==QcomGlinkOk;
            if (qcom_glink_poll(&gGlink)<0 || gGlink.broken) return -EIO;
        }
        if (sent && reply.done) {
            status=reply.status;
            return status ? -EIO : 0;
        }
        (void)waitMs(10);
    } while (mach_absolute_time()<deadline);
    return -ETIMEDOUT;
}
int prmRequest(Request request,bool enable,uint32_t &status,bool &sent) {
    uint8_t packet[96]{};
    const auto token=++gState.token;
    const auto bytes=request.encode(packet,sizeof(packet),token,enable);
    if (!bytes) return -EINVAL;
    gPrm={token,enable ? AR_OP_PRM_REQUEST_DONE : AR_OP_PRM_RELEASE_DONE};
    return exchange(packet,bytes,gPrm,status,sent);
}
int graphRequest(const uint8_t *packet,uint32_t bytes,GraphReply expected,uint32_t &status,bool &sent) {
    gGraphReply=expected;
    return exchange(packet,bytes,gGraphReply,status,sent);
}
// The macro register windows are read only and scoped to a successful
// clock lease. The SoundWire interface and speaker GPIOs remain untouched.
uint32_t vaId=0, vaMclk=0, wsaMclk=0, wsaSwr=0;
int sampleMacros() {
    gkusb::Window va,wsa;
    if (!va.open(0x03370000,4096,true) || !wsa.open(0x03240000,4096,true)) return -ENOMEM;
    const auto hi=va.read(0xc0),lo=va.read(0xc8);
    vaMclk=va.read(0); wsaMclk=wsa.read(0); wsaSwr=wsa.read(8);
    if (hi==UINT32_MAX || lo==UINT32_MAX || vaMclk==UINT32_MAX || wsaMclk==UINT32_MAX ||
        wsaSwr==UINT32_MAX) return -EIO;
    vaId=((hi&255)<<8)|(lo&255);
    return 0;
}
WsaClocks wsaRead{};
bool macroReady=false;
struct MacroIo {
    struct Reg : gkusb::Window {
        static void sleep(unsigned ms) { IOSleep(ms); }
        void w32(unsigned off,uint32_t data) {
            if (off>=length || (off&3)) return;
            ptr[off/4]=data;
            __asm__ volatile("dsb sy":::"memory");
        }
        void upd32(unsigned off,uint32_t mask,uint32_t data) {
            w32(off,(read(off)&~mask)|(data&mask));
        }
    };
    Reg va,wsa,swr;
    uint32_t read(unsigned block,unsigned reg) {
        return block==0 ? va.read(reg) : block==1 ? wsa.read(reg) : swr.read(reg);
    }
    void write(unsigned block,unsigned reg,uint32_t val) {
        if (block>1 || reg>=4096 || (reg&3)) return;
        (block ? wsa.ptr : va.ptr)[reg/4]=val;
        __asm__ volatile("dsb sy":::"memory");
    }
    void delay(unsigned us) {IODelay(us);}
};
int sampleSWR() {
    if (!macroReady || vaId!=0x201 || vaMclk || wsaMclk || wsaSwr) return -EBUSY;
    MacroIo io{};
    if (!io.va.open(0x03370000,4096) || !io.wsa.open(0x03240000,4096) ||
        !io.swr.open(0x03250000,8192,true)) return -ENOMEM;
    wsaRead={};
    const int rc=wsaRead.inspect(io);
    if (rc) macroReady=false;
    return rc ? -EIO : 0;
}
// R35 and sc8280xp.dtsi use SID 0x0c01, mask 0. Check the actual
// handoff before planning any PCM DMA. Never access the context page.
gaokun::video::StreamSurvey audioRoute{AudioDma::sid,AudioDma::bank};
AudioMapResult audioMap{};
bool routeStable=false;
int surveyPlaybackRoute() {
    using namespace gaokun::video;
    if (gState.pre!=0 || !gState.spfGot || gState.spfStatus!=1 || !gState.chUp ||
        gGlink.broken || gGraph.uncertain() || gVotes.uncertain()) return -ENXIO;
    routeStable=false;
    gState.stage=8;
    gaokun::ReadBus bus;
    gaokun::MediaLease routes(gaokun::mediaRoutes);
    SmmuAudit first{},second{};
    auditSmmu(bus,first,&audioRoute,mediaSlots(routes));
    if (!first.ok || !globalPolicy(first.cr0)) return -EIO;
    const auto saved=audioRoute;
    auditSmmu(bus,second,&audioRoute,mediaSlots(routes));
    routeStable=second.ok && first.cr0==second.cr0 && saved.same(audioRoute);
    return routeStable ? 0 : -EAGAIN;
}
int runPlaybackMap() {
    if (gState.stage!=8 || gState.error || !routeStable || !AudioDma::available(audioRoute) ||
        gGraph.confirmed!=127 || gGraph.uncertain() || gVotes.uncertain() ||
        (wsaRead.changed && !wsaRead.restored) || audioMap.retained || audioMap.pending)
        return -EBUSY;
    routeStable=false;
    if (const auto rc=runStage2AttachGlink()) return rc;
    audioMap={};
    gState.stage=9;
    int rc=probePlaybackDma(audioRoute,audioMap,[](AudioMapResult &r,void *){
        return mapAndRelease<AudioDma>(r,gState.token,gGraphReply,exchange<GraphReply>);
    });
    gState.rxMsgs=gGlink.rx_messages;
    gState.txMsgs=gGlink.tx_messages;
    return rc;
}
#include "GaokunAdspSpeaker.inc"
#include "GaokunAdspOutput.inc"
#include "GaokunAdspPlayback.inc"
#include "GaokunAdspInput.inc"
static int runClocks(unsigned stage) {
    if (stage==12 && (sourceMode!=11 || pcm.done!=16 || pcm.failed || pcm.count || streamSteps!=63)) return -EBUSY;
    if ((stage==11 || stage==12) && (spk.at!=11 || spk.checked!=3 || !spk.restored)) return -EBUSY;
    if (stage==10 && (spk.at!=7 || !spk.restored)) return -EBUSY;
    if (stage>=9 && (speakerFault || gState.pre!=0 || audioMap.retained || audioMap.pending)) return -EBUSY;
    if (stage>=9 && stage<=12 && (audioMap.phase!=6 || !audioMap.restored || audioMap.ack!=3)) return -EBUSY;
    if (stage>=14 && !requested(serving)) return -EBUSY;
    if (gVotes.uncertain() || gGraph.uncertain() || (wsaRead.changed && !wsaRead.restored)) return -EBUSY;
    if (stage==6 && (!macroReady || vaId!=0x201 || vaMclk || wsaMclk || wsaSwr || gState.pre!=0))
        return -EBUSY;
    if (!gGlinkStarted || !gState.spfGot || gState.spfStatus!=1 || !gState.chUp) return -ENXIO;
    if (const auto rc=runStage2AttachGlink()) return rc;
    if (stage>=11) {
        sourceMode=stage;
        if (surveyPlaybackRoute() || !AudioDma::available(audioRoute)) return -EBUSY;
        routeStable=false;
    }
    gState.stage=stage+1;
    int rc=gVotes.run(prmRequest,[&]{
        if (stage==4) return sampleMacros();
        if (stage==5) return sampleSWR();
        if (stage==26) return withSpeakers(runDuplex);
        if (stage==25) return runCapture();
        if (stage>=11) return withSpeakers(runPlayback);
        if (stage==9) return withSpeakers([](Swr &,MacroIo &){return 0;});
        if (stage==10) return withSpeakers([](Swr &s,MacroIo &){return spk.configure(s);});
        if (stage==6) {
            if (sampleMacros() || vaId!=0x201 || vaMclk || wsaMclk || wsaSwr) return -EBUSY;
            return gGraph.run(gState.token,graphRequest);
        }
        return 0;
    });
    if (stage==4) macroReady=!rc;
    gState.rxMsgs=gGlink.rx_messages;
    gState.txMsgs=gGlink.tx_messages;
    return rc;
}

void speakerStartup(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-speaker-init");
    // The preloader has already started the DSP. Attach without PAS or
    // resetting GLINK. Never run the tone or enable a PA at startup.
    int rc=runStage2AttachGlink();
    if (!rc) rc=gVotes.run(prmRequest,[] {
        int err=sampleMacros();
        macroReady=!err;
        if (!err) err=sampleSWR();
        if (!err) err=withSpeakers([](Swr &,MacroIo &){return 0;});
        return err;
    });
    if (!rc) rc=surveyPlaybackRoute();
    if (!rc) rc=publishOutput(true);
    // Optional input endpoint. No capture or microphone power at boot.
    unsigned enableInput=0;
    if (!rc && PE_parse_boot_argn("gk-mic",&enableInput,sizeof(enableInput)) && enableInput==1) {
        mic.error=publishMic();
    }
    gState.stage=16;
    gState.error=rc;
    __atomic_store_n(&gBusy,false,__ATOMIC_RELEASE);
    thread_terminate(current_thread());
}
} // namespace

extern "C" void gaokun_speaker_start(void) {
    static bool checked=false;
    unsigned enabled=0,pre=UINT32_MAX;
    if (__atomic_exchange_n(&checked,true,__ATOMIC_ACQ_REL) ||
        !PE_parse_boot_argn("gk-spk",&enabled,sizeof(enabled)) || enabled!=1 ||
        !PE_parse_boot_argn("gk-adsp-pre",&pre,sizeof(pre)) || pre) return;
    if (__atomic_exchange_n(&gBusy,true,__ATOMIC_ACQUIRE)) return;
    thread_t t=nullptr;
    if (kernel_thread_start(speakerStartup,nullptr,&t)==KERN_SUCCESS) {
        thread_deallocate(t);
    } else {
        gState.error=-EAGAIN;
        __atomic_store_n(&gBusy,false,__ATOMIC_RELEASE);
    }
}

extern "C" int gaokun_adsp_probe_now(unsigned stage) {
    if (stage < 1U || stage > 13U) return -EINVAL;
    if (__atomic_exchange_n(&gBusy, true, __ATOMIC_ACQUIRE)) return -EBUSY;
    int err=-EBUSY;
    if (!publishing && !audioMap.retained && !audioMap.pending) {
        switch (stage) {
        case 1: err=runStage1Survey(); break;
        case 2: err=runStage2AttachGlink(); break;
        case 7: err=surveyPlaybackRoute(); break;
        case 8: err=runPlaybackMap(); break;
        case 13: err=publishOutput(); break;
        default: err=runClocks(stage); break;
        }
    }
    gState.error=err;
    __atomic_store_n(&gBusy, false, __ATOMIC_RELEASE);
    return err;
}

extern "C" int gaokun_adsp_info_read(char *out, size_t cap) {
    if (!out || cap < 64U) return 0;
    if (__atomic_exchange_n(&gBusy,true,__ATOMIC_ACQUIRE)) {
        // Never read the in-flight DMA / graph structures without ownership.
        const int n=snprintf(out,cap,"GK3ADSP busy=1 requested=%u/%u",
                             unsigned(requested(want)),unsigned(requested(micWant)));
        return n>0 && size_t(n)<cap ? n+1 : 0;
    }
    struct Unlock { ~Unlock() {__atomic_store_n(&gBusy,false,__ATOMIC_RELEASE);} } unlock;
    if (gState.stage == 0U && gState.error == 0) {
        const int n = snprintf(out, cap,
                               "GK3ADSP off (write kern.gaokun_adsp_probe=1 survey, 2 glink+spf, 3 clocks, 4 macros, 5 digital gates, 6 playback graph, 7 DMA route, 8 map/unmap)");
        return (n > 0 && size_t(n) < cap) ? (n + 1) : 0;
    }
    const int n = snprintf(
        out, cap,
        "GK3ADSP stage=%u err=%d items=%x slave=%d desc=%x/%x/%x/%x sz=%x/%x "
        "irq=%u ver=%u brk=%u up=%u rx=%u tx=%u pres=%u spf=%u/%u/%u op=%x bst=%x pre=%d drop=%u p2p=%u/%d/%x/%x/%x/%x prm=%x/%x/%x fail=%x/%x macro=%x/%x/%x/%x swr=%x/%x/%x/%u step=%u/%x/%x freq=%x/%x graph=%x/%x/%x/%u gerr=%u/%x apm=%u/%u/%u/%x/%x cb103=%u/%u/%x/%x map=%u/%u/%u/%x/%u/%u/%u mstat=%x/%x enum=%u/%x/%x/%u/%u ids=%x.%x/%x.%x dev=%u/%u var=%x/%x rev=%x/%x pa=%x/%x fsm=%x/%x reg=%x pins=%x/%x/%x/%x/%x/%x/%x/%x/%x cfg=%u/%x/%x/%x play=%x/%u/%x pcm=%u/%u/%u/%x/%x amp=%x/%x/%x/%x/%x out=%u/%u/%u/%u svc=%d/%d/%d/%d/%d/%d work=%u/%u/%d mic=%u/%u/%d/%x/%x/%x/%u read=%u/%u/%u/%u/%x sig=%u/%u/%u/%u/%u wcd=%u/%x/%x/%x/%x/%u/%x/%x/%x txbus=%u/%d/%x/%x/%x/%x/%x halin=%u/%u/%u duplex=%u/%u/%u/%u/%u/%d ch=[%s] cr=[%s]",
        gState.stage, gState.error, gState.itemMask, gState.slaveBits,
        gState.desc[0], gState.desc[1], gState.desc[2], gState.desc[3],
        gState.txSize, gState.rxSize,
        __atomic_load_n(&gState.ipccIrqs, __ATOMIC_RELAXED),
        gState.glinkVer, gState.glinkBroken, gState.chUp, gState.rxMsgs, gState.txMsgs,
        gState.preserved, gState.spfSent, gState.spfGot, gState.spfStatus,
        gState.lastGprOp, gState.basicStatus, gState.pre, gState.rejected,
        gSlave.bytes,gSlave.check,gSlave.words[0],gSlave.words[1],gSlave.words[2],gSlave.words[3],
        gVotes.acquired,gVotes.released,gVotes.pending,gVotes.failed,gVotes.status,vaId,vaMclk,wsaMclk,wsaSwr,
        wsaRead.generation,wsaRead.parameters,wsaRead.changed,unsigned(wsaRead.restored),
        wsaRead.failure,wsaRead.expected,wsaRead.seen,wsaRead.freqBefore,wsaRead.freqRunning,
        gGraph.confirmed,gGraph.opened,gGraph.closed,gGraph.pending,gGraph.failed,gGraph.status,
        unsigned(routeStable),audioRoute.matches,audioRoute.index,audioRoute.match,audioRoute.route,
        audioRoute.users,audioRoute.nested,audioRoute.attr,audioRoute.attr2,
        audioMap.phase,audioMap.slot,audioMap.leaves,audioMap.ack,unsigned(audioMap.pending),
        unsigned(audioMap.retained),unsigned(audioMap.restored),audioMap.status,audioMap.fault,
        spk.at,spk.status,spk.frame,spk.found,unsigned(spk.restored),spk.lo[0],spk.hi[0],spk.lo[1],spk.hi[1],
        spk.dev[0],spk.dev[1],spk.variant[0],spk.variant[1],spk.revision[0],spk.revision[1],
        spk.pa[0],spk.pa[1],spk.fault[0],spk.fault[1],spk.reg,
        spk.gpio[0],spk.gpio[1],spk.lpi[0],spk.lpi[1],spk.gout[0],spk.gout[1],spk.lout[0],spk.lout[1],spk.cc,
        spk.bank,spk.checked,spk.expected,spk.observed,streamSteps,streamAt,streamStatus,pcm.sent,pcm.done,pcm.count,pcm.failed,pcm.last,
        amp.checks,amp.enabled,amp.muted,amp.reg,amp.bad,periods,sound,peak,under,
        native_audio_service[0],native_audio_service[1],native_audio_service[2],native_audio_service[3],
        native_audio_service[4],native_audio_service[5],starts,stops,playbackError,
        mic.mode,mic.step,mic.error,mic.clk,mic.mux,mic.tx,unsigned(mic.restored),
        input.sent,input.done,input.error,input.wireSize,input.status,
        mic.frames,mic.nonzero,mic.peak,unsigned(mic.frames?mic.magnitude/mic.frames:0),mic.clipped,
        bias.at,bias.version,bias.params,bias.lo,bias.hi,bias.dev,bias.reg,bias.voltage,bias.off,
        bias.attempt,bias.result,bias.chip[0],bias.chip[1],bias.fifo,bias.irq,bias.slave,
        micReady,micOpens,micStops,both.runs,both.reads,both.writes,both.overlap,both.signal,both.result,
        gState.unknownNames,gState.crashText);
    return (n > 0 && size_t(n) < cap) ? (n + 1) : 0;
}

extern "C" IOBufferMemoryDescriptor *sheng_audio_memory(uint32_t type) {
    if (!__atomic_load_n(&serving,__ATOMIC_ACQUIRE)) return nullptr;
    auto *m=type==ShengAudioMemoryControl ? controlMemory :
            type==ShengAudioMemoryOutput ? outputMemory : nullptr;
    if (m) m->retain();
    return m;
}
extern "C" IOBufferMemoryDescriptor *gaokun_input_memory(uint32_t type) {
    if (!__atomic_load_n(&micReady,__ATOMIC_ACQUIRE)) return nullptr;
    auto *m=type==ShengAudioMemoryControl ? micControlPage :
            type==ShengAudioMemoryInput ? micSamplePages : nullptr;
    if (m) m->retain();
    return m;
}
extern "C" int sheng_audio_request(uint32_t selector) {
    if (!requested(serving)) return -ENXIO;
    const bool recording=selector==ShengAudioStartInput || selector==ShengAudioStopInput;
    if (recording && !requested(micReady)) return -ENXIO;
    auto &flag=recording?micWant:want;
    if (selector==ShengAudioStopOutput || selector==ShengAudioStopInput) {
        __atomic_store_n(&flag,0u,__ATOMIC_RELEASE);
        wakeAdsp(4);
        return 0;
    }
    if ((!recording && selector!=ShengAudioStartOutput) ||
        __atomic_load_n(&playbackError,__ATOMIC_ACQUIRE)) return -EINVAL;
    __atomic_store_n(&flag,1u,__ATOMIC_RELEASE);
    wakeAdsp(4);
    if (!__atomic_exchange_n(&workerUp,1u,__ATOMIC_ACQ_REL)) {
        thread_t t=nullptr;
        if (kernel_thread_start(audioWorker,nullptr,&t)!=KERN_SUCCESS) {
            __atomic_store_n(&flag,0u,__ATOMIC_RELEASE);
            __atomic_store_n(&workerUp,0u,__ATOMIC_RELEASE);
            return -EAGAIN;
        }
        thread_deallocate(t);
    }
    return 0;
}
