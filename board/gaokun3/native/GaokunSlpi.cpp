// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gaokun3 (SC8280XP) SLPI Attach-Only Transport, FastRPC SENSORS_PD Reverse-VFS
// Tunnel, and QMI 0x190 TCS3701 Continuous ALS Diagnostic Driver.
//
// Grounded in gaokun3-linux sc8280xp.dtsi & drivers/misc/fastrpc.c:
//   - Attach-only (qcom,broken-reset): requires `gk-slpi-pre=0` injected by
//     SlpiTrial.efi (`qebspil`) and optional `gk-slpi != 0` rollback opt-out.
//     Zero PAS/SCM calls, zero SLPI resets, zero daily boot-args growth.
//   - Shares GaokunIpcc (MPROC SPI 261 demux for kClientSlpi=4 + APPS-serialized
//     TCSR mutex 3 via ScopedSmemMutex) with GaokunAdsp.
//   - Serves verified read-only /private/var/db/gaokun-slpi/slpi-vfs.pack over
//     isolated Stage-1 4 KiB apps_smmu CB 104 (SID 0x0521, 64 KiB WC NC DMA).
//   - Always sends FASTRPC_RMID_INIT_RELEASE on any error/timeout after
//     INIT_ATTACH (prevents 60 s sns_watchdog SLPI crash) and only tears down
//     CB 104 once release is confirmed (prevents DMA UAF).
//   - Exposes live diagnostic snapshot via `sysctl kern.gaokun_slpi_info`.

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/clock.h>
#include <kern/thread.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>

#include "GaokunFirmwareFile.h"
#include "GaokunIpcc.h"
#include "GaokunSlpi.h"
#include "GaokunSlpiAlsModel.h"
#include "GaokunSlpiDma.h"
#include "GaokunSlpiQmi.h"
#include "GaokunSlpiVfs.h"
#include "GaokunThreadPrio.h"

extern "C" {
#include "QcomGlink.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"

extern volatile int native_owner_data_stage;
void gaokun_slpi_start(void);
int gaokun_slpi_info_read(char *out, size_t cap);
bool gaokun_slpi_als_ready(void);
bool gaokun_slpi_als_read_sample(gaokun::slpi_als::AlsSample *out);
__attribute__((weak)) void gaokun_slpi_als_get_diag(
    uint32_t *state, uint32_t *tx, uint32_t *cp,
    uint32_t *sp, uint32_t *ri, int32_t *lux) {
    if (state) *state = 0U;
    if (tx) *tx = 0U;
    if (cp) *cp = 0U;
    if (sp) *sp = 0U;
    if (ri) *ri = 0U;
    if (lux) *lux = -1;
}
}

namespace {

using namespace gaokun::slpi;

constexpr uint32_t kWakeGlink        = 1U << 0;
constexpr uint32_t kWakeSmp2p        = 1U << 1;
constexpr uint64_t kFrpcStepMs       = 5000ULL;
constexpr uint64_t kFrpcReleaseMs    = 2000ULL;
constexpr uint64_t kPackRetryMs      = 500ULL;
constexpr uint32_t kPackMaxAttempts  = 30U;

const PdDomain kSlpiDomains[] = {
    {"msm/slpi/root_pd", kSlpiPdInstance, nullptr},
    {"msm/slpi/sensor_pd", kSlpiPdInstance, nullptr},
};

// Static globals are strictly trivial POD (zero __mod_init_func / __cxa_atexit).
bool         gStarted      = false;
int32_t      gInitPre      = -1;
uint32_t     gInitDisabled = 0U;
uint32_t     gIrqCount     = 0U;
uint32_t     gPending      = 0U;
IOLock      *gSnapLock     = nullptr;
SlpiSnapshot gPublished{};
gaokun::slpi_als::AlsSample gAlsLive{};
volatile uint32_t gAlsLiveReady = 0U;

struct SmemWindow {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;

    SmemWindow() = default;
    SmemWindow(const SmemWindow &) = delete;
    SmemWindow &operator=(const SmemWindow &) = delete;
    void close() {
        OSSafeReleaseNULL(map);
        va = nullptr;
    }
    ~SmemWindow() {
        close();
    }

    bool open(uint64_t pa, uint64_t len) {
        if (va) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(pa, len);
        map = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        if (!map || !map->getVirtualAddress() || map->getLength() != len ||
            map->getPhysicalAddress() != pa ||
            (map->getMapOptions() & kIOMapCacheMask) != kIOMapInhibitCache) {
            OSSafeReleaseNULL(map);
            return false;
        }
        va = reinterpret_cast<volatile uint8_t *>(map->getVirtualAddress());
        return true;
    }
};

// Heap-allocated runtime state owned exclusively by the single `gaokun-slpi` worker thread.
struct SlpiRuntime {
    int32_t  pre = -1;
    uint32_t phase = 1U;
    int32_t  error = 0;
    uint32_t itemMask = 0U;
    int32_t  slaveBits = -1;
    uint32_t ipcrtrUp = 0U;
    uint32_t frpcUp = 0U;
    uint32_t servlocReq = 0U;

    bool     irqAttached = false;
    bool     glinkStarted = false;
    bool     packLoaded = false;
    bool     packExhausted = false;
    uint32_t packAttempts = 0U;
    uint64_t nextPackMs = 0ULL;

    bool     dmaAttempted = false;
    bool     frpcReadyNoted = false;
    int32_t  smmuRc = 0;
    SlpiMapResult smmuRes{};
    uint8_t *dmaVa = nullptr;
    uint64_t dmaAddr = 0ULL;
    uint64_t frpcDeadlineMs = 0ULL;
    uint32_t lastAlsMeasCnt = 0U;
    uint64_t lastAlsSampleMs = 0ULL;
    uint64_t lastAlsSampleAbs = 0ULL;

    volatile uint8_t *smemVa = nullptr;
    QcomSmem          smem{};
    QcomSmemPartition part{};
    QcomSmp2p         p2p{};
    SlaveSnapshot     slave{};
    QcomGlink         glink{};
    QrtrRouter        qrtr{};
    QrtrTxQueue       qrtrTx{};
    QcomGlinkChannel *ipcrtrCh = nullptr;
    QcomGlinkChannel *frpcCh = nullptr;

    FrpcSession             frpc{};
    gaokun::slpi_vfs::Pack    pack{};
    gaokun::slpi_vfs::Session vfs{};
    SscController           ssc{};

    // Large heap-backed buffers kept off both stack and SlpiRuntime struct body.
    uint8_t *ipcrtrBuf = nullptr;
    uint8_t *frpcGlinkBuf = nullptr;
    uint8_t *frpcInScratch = nullptr;
    uint8_t *frpcOutEnc = nullptr;
    uint8_t *vfsReadScratch = nullptr;
    uint8_t *packBuf = nullptr;

    uint8_t servlocAns[480]{};
    uint8_t qmiSdu[320]{};
    char    crashText[64]{};
    SlpiSnapshot snapBuf{};

    void initDefaults(int32_t preArg) {
        memset(this, 0, sizeof(*this));
        pre = preArg;
        phase = 1U;
        slaveBits = -1;
        slave.check = -1;
        frpc.stage = FrpcStage::WaitCh;
        frpc.seq = 1U;
        smmuRes.slot = gaokun::video::kSmmuGroups;
        ssc.txn = 1U;
        ssc.tracker.alsMilliLux = -1;
        ssc.tracker.alsAttr.available = -1;
        ssc.tracker.alsAttr.streamType = -1;
    }

    void freeBuffers() {
        if (ipcrtrBuf) {
            IOFreeData(ipcrtrBuf, kIpcrtrIntentSize * kIpcrtrIntentCount);
            ipcrtrBuf = nullptr;
        }
        if (frpcGlinkBuf) {
            IOFreeData(frpcGlinkBuf, kFrpcIntentSize * kFrpcIntentCount);
            frpcGlinkBuf = nullptr;
        }
        if (frpcInScratch) {
            IOFreeData(frpcInScratch, kFrpcInBufCap);
            frpcInScratch = nullptr;
        }
        if (frpcOutEnc) {
            IOFreeData(frpcOutEnc, kFrpcOutBufCap);
            frpcOutEnc = nullptr;
        }
        if (vfsReadScratch) {
            IOFreeData(vfsReadScratch, gaokun::slpi_vfs::kMaxReadBytes);
            vfsReadScratch = nullptr;
        }
        if (packBuf) {
            IOFreeData(packBuf, gaokun::slpi_vfs::kPackBytes);
            packBuf = nullptr;
        }
    }

    bool allocBuffers() {
        ipcrtrBuf = static_cast<uint8_t *>(IOMallocData(kIpcrtrIntentSize * kIpcrtrIntentCount));
        frpcGlinkBuf = static_cast<uint8_t *>(IOMallocData(kFrpcIntentSize * kFrpcIntentCount));
        frpcInScratch = static_cast<uint8_t *>(IOMallocData(kFrpcInBufCap));
        frpcOutEnc = static_cast<uint8_t *>(IOMallocData(kFrpcOutBufCap));
        vfsReadScratch = static_cast<uint8_t *>(IOMallocData(gaokun::slpi_vfs::kMaxReadBytes));
        packBuf = static_cast<uint8_t *>(IOMallocData(gaokun::slpi_vfs::kPackBytes));
        if (!ipcrtrBuf || !frpcGlinkBuf || !frpcInScratch ||
            !frpcOutEnc || !vfsReadScratch || !packBuf) {
            freeBuffers();
            return false;
        }
        memset(ipcrtrBuf, 0, kIpcrtrIntentSize * kIpcrtrIntentCount);
        memset(frpcGlinkBuf, 0, kFrpcIntentSize * kFrpcIntentCount);
        memset(frpcInScratch, 0, kFrpcInBufCap);
        memset(frpcOutEnc, 0, kFrpcOutBufCap);
        memset(vfsReadScratch, 0, gaokun::slpi_vfs::kMaxReadBytes);
        memset(packBuf, 0, gaokun::slpi_vfs::kPackBytes);
        return true;
    }
};

uint64_t monotonicMs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000000ULL;
}

void wakeSlpi(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&gPending));
}

// Primary-IRQ callback (lock-free, no allocation, no sleep).
void onSlpiIpcc(uint16_t client, uint16_t signal, void *) {
    if (client != gaokun::ipcc::kClientSlpi) return;
    __atomic_add_fetch(&gIrqCount, 1U, __ATOMIC_RELAXED);
    if (signal == gaokun::ipcc::kSignalGlinkQmp) wakeSlpi(kWakeGlink);
    else if (signal == gaokun::ipcc::kSignalSmp2p) wakeSlpi(kWakeSmp2p);
}

void kickGlink(void *) {
    (void)gaokun::ipcc::send(gaokun::ipcc::kProtoMproc,
                             gaokun::ipcc::kClientSlpi,
                             gaokun::ipcc::kSignalGlinkQmp);
}

void kickSmp2p() {
    (void)gaokun::ipcc::send(gaokun::ipcc::kProtoMproc,
                             gaokun::ipcc::kClientSlpi,
                             gaokun::ipcc::kSignalSmp2p);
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

volatile uint8_t *findItem(SlpiRuntime *rt, uint16_t id, uint32_t *sizeOut) {
    uint32_t at = 0U, bytes = 0U;
    if (qcom_smem_find(&rt->smem, &rt->part, id, &at, &bytes) != QcomSmemOk) return nullptr;
    if (sizeOut) *sizeOut = bytes;
    return rt->smemVa + at;
}

int allocSmemItem(SlpiRuntime *rt, uint16_t id, uint32_t size) {
    gaokun::ipcc::ScopedSmemMutex lock{};
    if (!lock.locked()) return -EBUSY;
    const int rc = qcom_smem_alloc(&rt->smem, &rt->part, id, size);
    return (rc == QcomSmemExists) ? 0 : rc;
}

void readCrashString(SlpiRuntime *rt) {
    rt->crashText[0] = '\0';
    QcomSmemPartition global{};
    uint32_t at = 0U, size = 0U;
    if (qcom_smem_partition(&rt->smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) != QcomSmemOk) {
        return;
    }
    if (qcom_smem_find(&rt->smem, &global, kItemCrashSlpi, &at, &size) != QcomSmemOk || !size) {
        return;
    }
    size_t n = 0;
    for (; n + 1U < sizeof(rt->crashText) && n < size; ++n) {
        const char c = static_cast<char>(rt->smemVa[at + n]);
        if (!c) break;
        rt->crashText[n] = (c >= 32 && c < 127) ? c : '.';
    }
    rt->crashText[n] = '\0';
}

void publishSnapshot(SlpiRuntime *rt) {
    IOLock *lk = __atomic_load_n(&gSnapLock, __ATOMIC_ACQUIRE);
    if (!lk || !rt) return;

    SlpiSnapshot &s = rt->snapBuf;
    memset(&s, 0, sizeof(s));
    s.pre = rt->pre;
    s.disabled = 0U;
    s.phase = rt->phase;
    s.error = rt->error;
    s.itemMask = rt->itemMask;
    s.slaveBits = rt->slaveBits;
    s.ipccIrqs = __atomic_load_n(&gIrqCount, __ATOMIC_RELAXED);
    s.glinkVer = rt->glink.version_agreed;
    s.glinkBroken = rt->glink.broken;
    s.glinkRx = rt->glink.rx_messages;
    s.glinkTx = rt->glink.tx_messages;
    s.ipcrtrUp = rt->ipcrtrUp;
    s.frpcUp = rt->frpcUp;
    s.qrtrHello = rt->qrtr.helloReceived ? 1U : 0U;
    s.qrtrNode = rt->qrtr.remoteNode;
    s.qrtrRemCnt = rt->qrtr.remoteCount;
    s.servlocReq = rt->servlocReq;
    s.qrtrQueued = rt->qrtrTx.queued;
    s.qrtrDropped = rt->qrtrTx.dropped;
    s.packLoaded = rt->packLoaded ? 1U : 0U;
    s.packFiles = rt->pack.count();
    s.smmuRc = rt->smmuRc;
    s.smmuSlot = rt->smmuRes.slot;
    s.smmuFault = rt->smmuRes.fault;
    s.smmuDiagFlags = rt->smmuRes.diagFlags;
    s.smmuDiagMatches = rt->smmuRes.diagMatches;
    s.smmuDiagUsers = rt->smmuRes.diagUsers;
    s.smmuDiagNested = rt->smmuRes.diagNested;
    s.smmuDiagAttr = rt->smmuRes.diagAttr;
    s.smmuDiagAttr2 = rt->smmuRes.diagAttr2;
    s.smmuDiagSmr = rt->smmuRes.diagMatchSmr;
    s.smmuDiagS2cr = rt->smmuRes.diagMatchS2cr;
    s.frpcStage = static_cast<int32_t>(rt->frpc.stage);
    s.frpcErr = rt->frpc.lastErr;
    s.frpcRel = rt->frpc.releaseSent;
    s.frpcRelRv = rt->frpc.releaseRv;
    s.frpcRev = rt->frpc.revCalls;
    s.vfsOpenOk = rt->vfs.diag.openOk;
    s.vfsOpenFail = rt->vfs.diag.openFail;
    s.vfsReads = rt->vfs.diag.readCnt;
    s.vfsDirs = rt->vfs.diag.dirCnt;
    s.vfsStats = rt->vfs.diag.statCnt;
    s.vfsRefused = rt->vfs.diag.refusedCnt;

    const auto &tr = rt->ssc.tracker;
    s.sscStage = rt->ssc.stage;
    s.sscPort = rt->ssc.svcPort;
    s.sscTx = rt->ssc.txCnt;
    s.sscRsp = tr.respCnt;
    s.sscInd = tr.indCnt;
    s.alsFound = tr.alsFound ? 1U : 0U;
    s.alsSkippedBuggy = tr.alsSkippedBuggy;
    s.rgbFound = tr.rgbFound ? 1U : 0U;
    s.alsLo = tr.alsSuid.lo;
    s.alsHi = tr.alsSuid.hi;
    s.alsStreamType = tr.alsAttr.streamType;
    s.alsEnabled = rt->ssc.alsEnabled;
    s.alsErrs = tr.errEvtCnt + tr.respErrCnt;
    s.alsSamples = tr.alsMeasCnt;
    s.alsMilliLux = tr.alsMilliLux;
    s.alsRawCount = tr.alsChannelCount;
    for (uint32_t i = 0U; i < 4U; ++i) {
        s.alsRaw[i] = (i < tr.alsChannelCount && i < gaokun::slpi_qmi::kMaxChannels)
                          ? tr.alsChannels[i]
                          : -1;
    }
    s.alsAcc = tr.alsMeasCnt ? static_cast<int32_t>(tr.alsStatus) : -1;
    strlcpy(s.alsName, tr.alsAttr.name, sizeof(s.alsName));
    strlcpy(s.crashText, rt->crashText, sizeof(s.crashText));

    gaokun::slpi_als::AlsSample als{};
    als.seq = rt->lastAlsMeasCnt;
    als.milliLux = tr.alsMilliLux;
    als.rawClearMilli = (tr.alsChannelCount > 1U && tr.alsChannelCount <= gaokun::slpi_qmi::kMaxChannels)
                            ? tr.alsChannels[1]
                            : -1;
    als.accuracy = tr.alsMeasCnt ? static_cast<int32_t>(tr.alsStatus) : -1;
    als.sampleMs = rt->lastAlsSampleMs;
    als.sampleAbs = rt->lastAlsSampleAbs;
    als.fault = (rt->error != 0);

    IOLockLock(lk);
    gPublished = s;
    gAlsLive = als;
    IOLockUnlock(lk);
    __atomic_store_n(&gAlsLiveReady,
                     (!als.fault && als.seq != 0U && als.milliLux >= 0) ? 1U : 0U,
                     __ATOMIC_RELEASE);
}

int sendIpcrtrRaw(SlpiRuntime *rt, const uint8_t *pkt, uint32_t len) {
    if (!rt || !rt->ipcrtrCh || !rt->ipcrtrUp || rt->glink.broken) return QcomGlinkNotOpen;
    return qcom_glink_send(&rt->glink, rt->ipcrtrCh, pkt, len);
}

int qrtrSendCb(void *ctx, const uint8_t *pkt, uint32_t len) {
    auto *rt = static_cast<SlpiRuntime *>(ctx);
    return rt->qrtrTx.sendOrQueue(pkt, len, [&](const uint8_t *p, uint32_t n) {
        return sendIpcrtrRaw(rt, p, n);
    });
}

void servlocCb(void *ctx, QrtrRouter *q, uint32_t port, uint32_t node, uint32_t from,
               const uint8_t *data, uint32_t len) {
    auto *rt = static_cast<SlpiRuntime *>(ctx);
    ++rt->servlocReq;
    const uint32_t outLen = answerServLoc(
        kSlpiDomains,
        static_cast<unsigned>(sizeof(kSlpiDomains) / sizeof(kSlpiDomains[0])),
        data, len, rt->servlocAns, static_cast<uint32_t>(sizeof(rt->servlocAns)));
    if (outLen) {
        (void)q->sendData(port, node, from, rt->servlocAns, outLen);
    }
}

void sscRxCb(void *ctx, QrtrRouter *, uint32_t, uint32_t, uint32_t,
             const uint8_t *data, uint32_t len) {
    auto *rt = static_cast<SlpiRuntime *>(ctx);
    rt->ssc.onRx(data, len);
}

void ipcrtrStateCb(void *ctx, QcomGlinkChannel *, int up) {
    auto *rt = static_cast<SlpiRuntime *>(ctx);
    rt->ipcrtrUp = up ? 1U : 0U;
    rt->qrtrTx.clear();
    rt->qrtr.resetLink();
    if (up) {
        rt->qrtr.start();
    }
}

void ipcrtrRxCb(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    auto *rt = static_cast<SlpiRuntime *>(ctx);
    (void)rt->qrtr.receive(data, len);
}

void frpcStateCb(void *ctx, QcomGlinkChannel *, int up) {
    auto *rt = static_cast<SlpiRuntime *>(ctx);
    rt->frpcUp = up ? 1U : 0U;
}

void frpcRxCb(void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    auto *rt = static_cast<SlpiRuntime *>(ctx);
    // Ensure WC DMA reads observe SLPI stores after GLINK RX notification.
    __asm__ volatile("dsb sy" ::: "memory");
    rt->frpc.onRx(data, len);
}

int surveySmem(SlpiRuntime *rt) {
    uint32_t mask = 0U;
    rt->slaveBits = -1;
    if (qcom_smem_partition(&rt->smem, kHostApps, kRemotePidSlpi, &rt->part) == QcomSmemOk) {
        mask |= 1U << 8;
        const uint16_t ids[5] = {
            kItemSmp2pIn, kItemSmp2pOut, kItemGlinkDesc, kItemGlinkTx, kItemGlinkRx,
        };
        for (unsigned i = 0U; i < 5U; ++i) {
            if (findItem(rt, ids[i], nullptr)) mask |= 1U << i;
        }
        uint32_t inBytes = 0U;
        volatile uint8_t *in = findItem(rt, kItemSmp2pIn, &inBytes);
        if (rt->slave.load(reinterpret_cast<volatile uint32_t *>(in), inBytes)) {
            QcomSmp2p view{};
            view.in = rt->slave.words;
            view.local_pid = kHostApps;
            view.remote_pid = kRemotePidSlpi;
            if (qcom_smp2p_check_in(view.in, kHostApps, kRemotePidSlpi) == 0) {
                const int idx = qcom_smp2p_find_in(&view, "slave-kernel");
                if (idx >= 0) {
                    rt->slaveBits = static_cast<int32_t>(qcom_smp2p_in_value(&view, idx));
                }
            }
        }
    }
    QcomSmemPartition global{};
    if (qcom_smem_partition(&rt->smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) == QcomSmemOk) {
        mask |= 1U << 9;
    }
    readCrashString(rt);
    rt->itemMask = mask;
    return (mask & (1U << 8)) ? 0 : -ENOENT;
}

int waitForSlpi(SlpiRuntime *rt) {
    if (!rt->p2p.out) {
        int result = 0;
        {
            gaokun::ipcc::ScopedSmemMutex lock{};
            if (!lock.locked()) return -EBUSY;
            result = qcom_smem_alloc(&rt->smem, &rt->part, kItemSmp2pOut, QCOM_SMP2P_ITEM_BYTES);
        }
        if (result != QcomSmemOk && result != QcomSmemExists) return -ENOMEM;
        uint32_t size = 0U;
        auto *out = reinterpret_cast<volatile uint32_t *>(findItem(rt, kItemSmp2pOut, &size));
        if (!out || size < QCOM_SMP2P_ITEM_BYTES) return -EINVAL;
        if (result == QcomSmemOk) {
            qcom_smp2p_init_out(&rt->p2p, out, kHostApps, kRemotePidSlpi);
            if (qcom_smp2p_add_entry(&rt->p2p, "master-kernel") < 0) return -EIO;
            kickSmp2p();
        } else {
            if (qcom_smp2p_check_in(out, kRemotePidSlpi, kHostApps) != 0) return -EINVAL;
            QcomSmp2p view{};
            view.in = out;
            const int idx = qcom_smp2p_find_in(&view, "master-kernel");
            if (idx < 0 || qcom_smp2p_in_value(&view, idx)) return -EBUSY;
            rt->p2p.local_pid = kHostApps;
            rt->p2p.remote_pid = kRemotePidSlpi;
            rt->p2p.out = out;
        }
    }

    uint64_t deadline = 0ULL;
    clock_interval_to_deadline(5000U, kMillisecondScale, &deadline);
    do {
        uint32_t size = 0U;
        auto *in = reinterpret_cast<volatile uint32_t *>(findItem(rt, kItemSmp2pIn, &size));
        if (rt->slave.load(in, size)) {
            rt->p2p.in = rt->slave.words;
            uint32_t value = 0U, changed = 0U;
            if (qcom_smp2p_service(&rt->p2p, "slave-kernel", &value, &changed)) kickSmp2p();
            rt->slaveBits = static_cast<int32_t>(value);
            if (value & kSmp2pStopped) {
                readCrashString(rt);
                return -EIO;
            }
            if (value & kSmp2pReady) return 0;
        }
        (void)waitMs(25U);
    } while (mach_absolute_time() < deadline);
    return -ETIMEDOUT;
}

int serviceSlave(SlpiRuntime *rt) {
    uint32_t inSize = 0U;
    const auto *in = reinterpret_cast<volatile uint32_t *>(findItem(rt, kItemSmp2pIn, &inSize));
    bool loaded = false;
    for (unsigned attempt = 0U; attempt < 4U; ++attempt) {
        if (rt->slave.load(in, inSize)) {
            loaded = true;
            break;
        }
        if (rt->slave.check != -6) break;
        IODelay(5U);
    }
    if (!loaded) return -EIO;
    rt->p2p.in = rt->slave.words;
    uint32_t slave = 0U, changed = 0U;
    if (qcom_smp2p_service(&rt->p2p, "slave-kernel", &slave, &changed)) kickSmp2p();
    rt->slaveBits = static_cast<int32_t>(slave);
    if (slave & kSmp2pStopped) {
        readCrashString(rt);
        return -EIO;
    }
    return 0;
}

bool tryLoadVerifiedPack(SlpiRuntime *rt, uint64_t nowMs) {
    if (rt->packLoaded || rt->packExhausted) return rt->packLoaded;
    if (__atomic_load_n(&native_owner_data_stage, __ATOMIC_ACQUIRE) != 5) return false;
    if (rt->nextPackMs != 0ULL && nowMs < rt->nextPackMs) return false;
    rt->nextPackMs = nowMs + kPackRetryMs;
    ++rt->packAttempts;

    gaokun::FirmwareFile attempt{};
    if (attempt.load(gaokun::slpi_vfs::kPackPath,
                     gaokun::slpi_vfs::kPackBytes,
                     gaokun::slpi_vfs::kPackSha256)) {
        memcpy(rt->packBuf, attempt.data, gaokun::slpi_vfs::kPackBytes);
        if (rt->pack.mount(rt->packBuf, gaokun::slpi_vfs::kPackBytes)) {
            rt->vfs.init(&rt->pack);
            rt->packLoaded = true;
            return true;
        }
    }
    if (rt->packAttempts >= kPackMaxAttempts) {
        rt->packExhausted = true;
    }
    return false;
}

void updatePhase(SlpiRuntime *rt) {
    uint32_t ph = 3U; // GLINK attached
    if (rt->qrtr.helloReceived) ph = 4U;
    if (rt->frpc.stage == FrpcStage::Next2Sent) ph = 5U;
    if (rt->ssc.stage >= 1U) ph = 6U;
    if (rt->ssc.tracker.alsMeasCnt > 0U) ph = 7U;
    if (ph > rt->phase) rt->phase = ph;
}

void stepFastRpc(SlpiRuntime *rt, uint64_t nowMs) {
    if (!rt->packLoaded || !rt->frpcUp || rt->glink.broken) return;

    auto sendFrpc = [&](const void *msg, uint32_t len) -> int {
        if (!rt->frpcCh || !rt->frpcUp || rt->glink.broken) return QcomGlinkNotOpen;
        // Drain WC stores to CB104 DMA buffer before notifying SLPI via GLINK.
        __asm__ volatile("dsb sy" ::: "memory");
        return qcom_glink_send(&rt->glink, rt->frpcCh, msg, len);
    };

    if (rt->frpc.stage == FrpcStage::WaitCh && !rt->dmaAttempted) {
        rt->dmaAttempted = true;
        rt->smmuRc = acquireSlpiDma(&rt->dmaVa, &rt->dmaAddr, rt->smmuRes);
        if (rt->smmuRc != 0 || !rt->dmaVa || !rt->dmaAddr) {
            rt->frpc.lastErr = rt->smmuRc ? rt->smmuRc : -ENOMEM;
            rt->frpc.stage = FrpcStage::Failed;
            return;
        }
        if (rt->frpc.startAttach(rt->dmaVa, rt->dmaAddr, SlpiDma::bytes, sendFrpc)) {
            rt->frpcDeadlineMs = nowMs + kFrpcStepMs;
        }
    }

    if (!rt->dmaVa) return;

    if (!rt->frpc.flushPending(sendFrpc)) {
        rt->frpcDeadlineMs = 0ULL;
        if (rt->frpc.stage == FrpcStage::Releasing || !rt->frpc.attached) {
            rt->frpc.markTimeout(-EIO);
        } else {
            rt->frpc.abortWithRelease(-EIO, rt->dmaVa, rt->dmaAddr, SlpiDma::bytes, sendFrpc);
            if (rt->frpc.stage == FrpcStage::Releasing) {
                rt->frpcDeadlineMs = nowMs + kFrpcReleaseMs;
            }
        }
    }

    while (rt->frpc.rspReady) {
        __asm__ volatile("dsb sy" ::: "memory");
        (void)rt->frpc.stepResponseRaw(
            rt->dmaVa, rt->dmaAddr, SlpiDma::bytes,
            rt->frpcInScratch, rt->frpcOutEnc, sendFrpc,
            [&](uint32_t revHdl, uint32_t revSc, const uint8_t *inBuf, uint32_t inLen,
                uint8_t *outBuf, uint32_t outCap, uint32_t &outRes, uint32_t &outLen) {
                rt->vfs.dispatchReverse(revHdl, revSc, inBuf, inLen,
                                        outBuf, outCap,
                                        rt->vfsReadScratch, gaokun::slpi_vfs::kMaxReadBytes,
                                        outRes, outLen);
            });
        switch (rt->frpc.stage) {
        case FrpcStage::AttachSent:
        case FrpcStage::OpenDefSent:
        case FrpcStage::RegDefSent:
        case FrpcStage::Init2Sent:
            rt->frpcDeadlineMs = nowMs + kFrpcStepMs;
            break;
        case FrpcStage::Releasing:
            rt->frpcDeadlineMs = nowMs + kFrpcReleaseMs;
            break;
        default:
            rt->frpcDeadlineMs = 0ULL;
            break;
        }
    }

    if (rt->frpcDeadlineMs != 0ULL && nowMs >= rt->frpcDeadlineMs) {
        rt->frpcDeadlineMs = 0ULL;
        if (rt->frpc.stage == FrpcStage::AttachSent ||
            rt->frpc.stage == FrpcStage::Releasing) {
            // Never free CB104 backing pages on an unacknowledged timeout.
            rt->frpc.markTimeout(-ETIMEDOUT);
        } else if (rt->frpc.stage == FrpcStage::OpenDefSent ||
                   rt->frpc.stage == FrpcStage::RegDefSent ||
                   rt->frpc.stage == FrpcStage::Init2Sent) {
            rt->frpc.abortWithRelease(-ETIMEDOUT, rt->dmaVa, rt->dmaAddr, SlpiDma::bytes, sendFrpc, true);
            if (rt->frpc.stage == FrpcStage::Releasing) {
                rt->frpcDeadlineMs = nowMs + kFrpcReleaseMs;
            }
        }
    }

    if (rt->frpc.stage == FrpcStage::Next2Sent && !rt->frpcReadyNoted) {
        rt->frpcReadyNoted = true;
        rt->ssc.probeTries = 0U;
        rt->ssc.nextProbeMs = 0ULL;
    }

    if (rt->frpc.canReleaseDma()) {
        (void)releaseSlpiDma(rt->smmuRes);
        rt->dmaVa = nullptr;
        rt->dmaAddr = 0ULL;
    }
}

void slpiWorker(void *param, wait_result_t) {
    thread_set_thread_name(current_thread(), "gaokun-slpi");
    const int32_t pre = static_cast<int32_t>(reinterpret_cast<intptr_t>(param));

    auto *rt = static_cast<SlpiRuntime *>(IOMallocData(sizeof(SlpiRuntime)));
    if (!rt) {
        thread_terminate(current_thread());
        return;
    }
    rt->initDefaults(pre);

    SmemWindow smemW{};
    auto failExit = [&](int32_t err) {
        rt->error = err;
        publishSnapshot(rt);
        if (rt->irqAttached) {
            (void)gaokun::ipcc::disableSignal(gaokun::ipcc::kClientSlpi, gaokun::ipcc::kSignalGlinkQmp);
            (void)gaokun::ipcc::disableSignal(gaokun::ipcc::kClientSlpi, gaokun::ipcc::kSignalSmp2p);
        }
        if (rt->dmaVa && rt->frpc.canReleaseDma()) {
            (void)releaseSlpiDma(rt->smmuRes);
            rt->dmaVa = nullptr;
            rt->dmaAddr = 0ULL;
        }
        smemW.close();
        rt->freeBuffers();
        IOFreeData(rt, sizeof(SlpiRuntime));
        thread_terminate(current_thread());
    };

    if (!rt->allocBuffers()) {
        failExit(-ENOMEM);
        return;
    }
    if (!smemW.open(kSmemBase, kSmemSize)) {
        failExit(-ENOMEM);
        return;
    }
    rt->smemVa = smemW.va;
    rt->smem = {smemW.va, kSmemSize};

    const int surveyErr = surveySmem(rt);
    publishSnapshot(rt);
    if (surveyErr != 0) {
        failExit(surveyErr);
        return;
    }
    if (!mayAttach(rt->pre, rt->slaveBits, rt->crashText)) {
        failExit(-ENXIO);
        return;
    }

    rt->phase = 2U;
    if (!gaokun::ipcc::ensureSmemMutex()) {
        failExit(-ENOMEM);
        return;
    }
    if (const int rc = gaokun::ipcc::registerClient(gaokun::ipcc::kClientSlpi, onSlpiIpcc, nullptr)) {
        failExit(rc);
        return;
    }
    rt->irqAttached = true;
    if (!gaokun::ipcc::enableSignal(gaokun::ipcc::kClientSlpi, gaokun::ipcc::kSignalGlinkQmp) ||
        !gaokun::ipcc::enableSignal(gaokun::ipcc::kClientSlpi, gaokun::ipcc::kSignalSmp2p)) {
        failExit(-EIO);
        return;
    }

    if (const int rc = waitForSlpi(rt)) {
        failExit(rc);
        return;
    }
    rt->itemMask |= 3U;

    rt->phase = 3U;
    if (!(rt->itemMask & (1U << 2))) {
        if (const int rc = allocSmemItem(rt, kItemGlinkDesc, 32U)) {
            failExit(rc);
            return;
        }
        rt->itemMask |= 1U << 2;
    }
    if (!(rt->itemMask & (1U << 3))) {
        if (const int rc = allocSmemItem(rt, kItemGlinkTx, kGlinkFifoSize)) {
            failExit(rc);
            return;
        }
        rt->itemMask |= 1U << 3;
    }

    uint32_t descSz = 0U, txSz = 0U, rxSz = 0U;
    volatile uint8_t *desc = findItem(rt, kItemGlinkDesc, &descSz);
    volatile uint8_t *txf = findItem(rt, kItemGlinkTx, &txSz);
    volatile uint8_t *rxf = findItem(rt, kItemGlinkRx, &rxSz);
    if (!desc || descSz < 16U || !txf || !txSz) {
        failExit(-ENOENT);
        return;
    }
    auto *d = reinterpret_cast<volatile uint32_t *>(desc);
    const QcomGlinkFifo txFifo = {&d[1], &d[0], txf, txSz};
    const QcomGlinkFifo rxFifo = {&d[3], &d[2], rxf, rxf ? rxSz : 0U};
    if (!attachGlink(rt->glink, txFifo, rxFifo, kickGlink, nullptr)) {
        failExit(-EINVAL);
        return;
    }

    rt->qrtr.init(kQrtrLocalNode, qrtrSendCb, rt);
    if (rt->qrtr.addService(kServLocService, kServLocInstance,
                            kQrtrPortServLoc, servlocCb, rt) != 0 ||
        rt->qrtr.addClient(kQrtrPortSscCtrl, sscRxCb, rt) != 0 ||
        rt->qrtr.addClient(kQrtrPortSscAls, sscRxCb, rt) != 0) {
        failExit(-ENOMEM);
        return;
    }

    const QcomGlinkClient ipcrtrCli = {ipcrtrStateCb, ipcrtrRxCb};
    rt->ipcrtrCh = qcom_glink_channel(&rt->glink, "IPCRTR",
                                      kIpcrtrIntentSize, kIpcrtrIntentCount,
                                      rt->ipcrtrBuf, &ipcrtrCli, rt, 0);
    const QcomGlinkClient frpcCli = {frpcStateCb, frpcRxCb};
    rt->frpcCh = qcom_glink_channel(&rt->glink, "fastrpcglink-apps-dsp",
                                    kFrpcIntentSize, kFrpcIntentCount,
                                    rt->frpcGlinkBuf, &frpcCli, rt, 0);
    if (!rt->ipcrtrCh || !rt->frpcCh) {
        failExit(-ENOMEM);
        return;
    }
    rt->glinkStarted = true;
    publishSnapshot(rt);

    auto sendQmi = [&](uint32_t fromPort, uint32_t node, uint32_t port,
                       const uint8_t *data, uint32_t len) -> int {
        return rt->qrtr.sendData(fromPort, node, port, data, len);
    };

    uint64_t lastPublishMs = 0ULL;
    uint32_t lastKey = 0U;

    for (;;) {
        if (!rt->glink.rx.data) {
            uint32_t rsz = 0U;
            if (volatile uint8_t *rx = findItem(rt, kItemGlinkRx, &rsz)) {
                if (!validFifo(*rt->glink.rx.head, *rt->glink.rx.tail, rsz)) {
                    failExit(-EINVAL);
                    return;
                }
                qcom_glink_set_rx(&rt->glink, rx, rsz);
                rt->itemMask |= 1U << 4;
            }
        }

        if (const int rc = serviceSlave(rt)) {
            failExit(rc);
            return;
        }
        if (qcom_glink_poll(&rt->glink) < 0 || rt->glink.broken) {
            failExit(-EIO);
            return;
        }

        if (rt->ipcrtrUp) {
            if (!rt->qrtr.helloSent) rt->qrtr.start();
            (void)rt->qrtrTx.flush([&](const uint8_t *p, uint32_t n) {
                return sendIpcrtrRaw(rt, p, n);
            });
        }

        const uint64_t nowMs = monotonicMs();
        (void)tryLoadVerifiedPack(rt, nowMs);
        stepFastRpc(rt, nowMs);
        rt->ssc.tick(rt->qrtr, nowMs, rt->qmiSdu, static_cast<uint32_t>(sizeof(rt->qmiSdu)), sendQmi);
        if (rt->ssc.tracker.alsMeasCnt != rt->lastAlsMeasCnt) {
            rt->lastAlsMeasCnt = rt->ssc.tracker.alsMeasCnt;
            rt->lastAlsSampleMs = nowMs;
            rt->lastAlsSampleAbs = mach_absolute_time();
        }
        if (rt->ipcrtrUp && rt->qrtrTx.count > 0U) {
            (void)rt->qrtrTx.flush([&](const uint8_t *p, uint32_t n) {
                return sendIpcrtrRaw(rt, p, n);
            });
        }

        updatePhase(rt);
        const uint32_t key =
            (rt->phase << 24) ^
            (rt->ssc.tracker.alsMeasCnt << 8) ^
            (rt->frpc.revCalls << 16) ^
            rt->servlocReq ^
            static_cast<uint32_t>(rt->frpc.stage) ^
            (rt->ssc.stage << 4) ^
            (rt->packLoaded ? 0x80000000U : 0U);
        if (key != lastKey || nowMs >= lastPublishMs + 500ULL) {
            lastKey = key;
            lastPublishMs = nowMs;
            publishSnapshot(rt);
        }

        (void)waitMs(25U);
    }
}

} // namespace

extern "C" void gaokun_slpi_start(void) {
    if (__atomic_exchange_n(&gStarted, true, __ATOMIC_ACQ_REL)) return;

    int32_t pre = -1;
    (void)PE_parse_boot_argn("gk-slpi-pre", &pre, sizeof(pre));
    unsigned opt = 1U;
    (void)PE_parse_boot_argn("gk-slpi", &opt, sizeof(opt));
    const uint32_t disabled = (opt == 0U) ? 1U : 0U;

    __atomic_store_n(&gInitPre, pre, __ATOMIC_RELEASE);
    __atomic_store_n(&gInitDisabled, disabled, __ATOMIC_RELEASE);

    if (pre != 0 || disabled != 0U) return;

    IOLock *lk = IOLockAlloc();
    if (!lk) return;
    gPublished.pre = pre;
    gPublished.phase = 1U;
    __atomic_store_n(&gSnapLock, lk, __ATOMIC_RELEASE);

    thread_t t = nullptr;
    if (kernel_thread_start_priority(
            slpiWorker, reinterpret_cast<void *>(static_cast<intptr_t>(pre)),
            kGaokunPriUtility, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
    } else {
        IOLockLock(lk);
        gPublished.error = -EAGAIN;
        IOLockUnlock(lk);
    }
}

extern "C" int gaokun_slpi_info_read(char *out, size_t cap) {
    if (!out || cap < 64U) return 0;
    SlpiSnapshot local{};
    IOLock *lk = __atomic_load_n(&gSnapLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        local.pre = __atomic_load_n(&gInitPre, __ATOMIC_ACQUIRE);
        local.disabled = __atomic_load_n(&gInitDisabled, __ATOMIC_ACQUIRE);
        local.phase = 0U;
        local.error = 0;
        return formatSlpiInfo(local, out, cap);
    }
    IOLockLock(lk);
    local = gPublished;
    IOLockUnlock(lk);
    gaokun_slpi_als_get_diag(&local.hidState, &local.hidTx, &local.hidCopy,
                             &local.hidSetProps, &local.hidReportIntervalUs,
                             &local.hidLastLux);
    return formatSlpiInfo(local, out, cap);
}

extern "C" bool gaokun_slpi_als_ready(void) {
    return __atomic_load_n(&gAlsLiveReady, __ATOMIC_ACQUIRE) != 0U;
}

extern "C" bool gaokun_slpi_als_read_sample(gaokun::slpi_als::AlsSample *out) {
    if (!out) return false;
    *out = gaokun::slpi_als::AlsSample{};
    IOLock *lk = __atomic_load_n(&gSnapLock, __ATOMIC_ACQUIRE);
    if (!lk) return false;
    IOLockLock(lk);
    *out = gAlsLive;
    IOLockUnlock(lk);
    return !out->fault && out->seq != 0U && out->milliLux >= 0;
}
