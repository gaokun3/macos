// SPDX-License-Identifier: BSD-2-Clause-Patent
// Gaokun3 (SC8280XP) CDSP0 (remoteproc_nsp0) Attach-Only Transport,
// Concurrent FastRPC Router, Root/Unsigned PD Session Manager,
// IOSurface Zero-Copy SMMU Importer & Stepwise Diagnostic Probes.
//
// Grounded in gaokun3-linux sc8280xp.dtsi, qcom_q6v5_pas.c & drivers/misc/fastrpc.c:
//   - Attach-only (qcom,broken-reset): requires `gk-nsp0-pre=0` injected by
//     UEFI Nsp0Trial.efi (`qebspil`, PAS 18) and `gk-cdsp != 0`.
//     ZERO PAS/SCM calls, ZERO resets, ZERO daily boot-args growth.
//   - Shares GaokunIpcc (MPROC SPI 261 demux for kClientCdsp=6, signals 0/2 +
//     APPS-serialized TCSR mutex 3 via ScopedSmemMutex) with ADSP & SLPI.
//   - Isolated Stage-1 4 KiB apps_smmu compute banks (CB105..112, skipping
//     CB104 SLPI / CB120..126 FW / live SMR[31]==1 banks) with masked SMR
//     0x0420 and QuRT 64-bit DMA address encoding `(cb_reg << 32) | iova`
//     strictly capped <= 0xefffffff.
//   - Disjoint top 4 KiB release DMA page + strict PR #135 timeout quarantine:
//     NEVER frees or unmaps timed-out DMA while CDSP may still hold IOVAs.
//   - Exposes `sysctl kern.gaokun_cdsp_info`, `sysctl kern.gaokun_cdsp_probe`
//     (1..4), and IOService "GaokunCdsp" / GaokunCdspUserClient.

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/c++/OSString.h>
#include <libkern/libkern.h>
#include <mach/mach_time.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/systm.h>

#include "GaokunCdsp.h"
#include "GaokunCdspSmmu.h"
#include "GaokunIpcc.h"
#include "GaokunThreadPrio.h"

extern "C" {
#include "QcomGlink.h"
#include "QcomSmem.h"
#include "QcomSmp2p.h"

int proc_selfpid(void);
ipc_space_t get_task_ipcspace(task_t task);
kern_return_t mach_port_deallocate(ipc_space_t space, mach_port_name_t name);

int  gaokun_cdsp_service_publish(void);
void gaokun_cdsp_start(void);
int  gaokun_cdsp_info_read(char *out, size_t cap);
int  gaokun_cdsp_probe_now(unsigned mode);

// Session ABI consumed by GaokunCdspService.cpp (late-init IOUserClient TU)
void *gaokun_cdsp_session_open(task_t owner, int pid);
void  gaokun_cdsp_session_begin_close(void *opaque);
void  gaokun_cdsp_session_close_and_free(void *opaque);
int   gaokun_cdsp_session_get_info(void *opaque, gaokun_cdsp_info_t *out);
int   gaokun_cdsp_session_init(void *opaque,
                               const gaokun_cdsp_session_init_req_t *req,
                               gaokun_cdsp_session_init_resp_t *resp);
int   gaokun_cdsp_session_teardown(void *opaque);
int   gaokun_cdsp_session_alloc_dma(void *opaque,
                                    const gaokun_cdsp_alloc_dma_req_t *req,
                                    gaokun_cdsp_buf_resp_t *resp);
int   gaokun_cdsp_session_import_iosurface(void *opaque,
                                           const gaokun_cdsp_import_iosurface_req_t *req,
                                           gaokun_cdsp_buf_resp_t *resp);
int   gaokun_cdsp_session_unmap_buf(void *opaque, uint32_t bufHandle);
int   gaokun_cdsp_session_invoke(void *opaque,
                                 const gaokun_cdsp_invoke_req_t *req,
                                 gaokun_cdsp_invoke_resp_t *resp);
int   gaokun_cdsp_session_listener_next(void *opaque,
                                        const gaokun_cdsp_listener_req_t *req,
                                        gaokun_cdsp_listener_resp_t *resp);
int   gaokun_cdsp_session_req_mmap(void *opaque,
                                   const gaokun_cdsp_req_mmap_req_t *req,
                                   gaokun_cdsp_req_mmap_resp_t *resp);
int   gaokun_cdsp_session_req_munmap(void *opaque,
                                     const gaokun_cdsp_req_munmap_req_t *req,
                                     gaokun_cdsp_req_munmap_resp_t *resp);
IOReturn gaokun_cdsp_session_memory(void *opaque, uint32_t bufHandle,
                                    IOOptionBits *options,
                                    IOMemoryDescriptor **memory);
}

namespace {

using namespace gaokun::cdsp;

constexpr uint32_t kWakeGlink        = 1U << 0;
constexpr uint32_t kWakeSmp2p        = 1U << 1;
constexpr uint32_t kWakeTx           = 1U << 2;
constexpr uint32_t kMaxSessionBufs   = 64U;
constexpr uint32_t kMaxSessionMmaps  = 32U;
constexpr uint32_t kLockResultBytes  = 0xc68U; // IOSurfaceRootUserClient SurfaceLookup result
constexpr uint32_t kSurfaceRelease   = 1U;     // IOSurfaceRootUserClient::s_release_surface(surfaceId)
constexpr uint32_t kSurfaceLookup    = 4U;
constexpr uint32_t kSurfaceFromPort  = 0x22U;
constexpr uint32_t kSurfaceMakePort  = 0x23U;

// Non-secure SC8280XP compute-cb `reg` pool (NEVER 9 or 10!).
constexpr uint32_t kValidCbRegs[13] = {
    1U, 2U, 3U, 4U, 5U, 6U, 7U, 8U, 11U, 12U, 13U, 14U, 15U
};

// Trivial POD globals ONLY (zero __mod_init_func / __cxa_atexit).
bool         gStarted         = false;
int32_t      gInitPre         = -1;
uint32_t     gInitDisabled    = 0U;
uint32_t     gForceNoCoh      = 0U;
uint32_t     gIrqCount        = 0U;
uint32_t     gPending         = 0U;
uint32_t     gNextClientId    = 200U;
uint32_t     gCbRegInUseMask  = 0U; // bit r set when cb_reg r is leased or quarantined
uint32_t     gQuarantinedCnt  = 0U;
uint32_t     gActiveSessions  = 0U;
uint32_t     gTotalSessions   = 0U;
uint64_t     gInvokeCount     = 0ULL;
uint64_t     gInvokeErrCount  = 0ULL;
uint64_t     gMappedBytes     = 0ULL;
uint64_t     gIosurfaceHits   = 0ULL;
uint32_t     gLastProbe       = 0U;
int32_t      gRootPdRv        = 0;
int32_t      gRootRelRv       = 0;
uint32_t     gDspArchVer      = 0U;
uint32_t     gDspHvx128       = 0U;
uint32_t     gDspVtcmPage     = 0U;
uint32_t     gDspVtcmCount    = 0U;
uint32_t     gDspUnsignedCap  = 0U;
uint32_t     gDspHmxDepth     = 0U;
uint32_t     gLastCbReg       = 0U;
uint32_t     gLastBank        = 0U;
uint32_t     gLastSlot        = 0U;
uint32_t     gLastSid         = 0U;
uint32_t     gLastFsr         = 0U;
uint64_t     gLastFar         = 0ULL;
uint32_t     gLastFsynr0      = 0U;
uint32_t     gLastGfsr        = 0U;
uint64_t     gLastRxCtx       = 0ULL;
int32_t      gLastRxRv        = 0;
uint32_t     gLastPdUnsigned  = 0U;

void recordBankFault(const CdspBankFault &f) {
    __atomic_store_n(&gLastFsr, f.fsr, __ATOMIC_RELAXED);
    __atomic_store_n(&gLastFar, f.far, __ATOMIC_RELAXED);
    __atomic_store_n(&gLastFsynr0, f.fsynr0, __ATOMIC_RELAXED);
    __atomic_store_n(&gLastGfsr, f.gfsr, __ATOMIC_RELAXED);
}

IOLock      *gSnapLock        = nullptr;
IOLock      *gRpcLock         = nullptr;
IOLock      *gProbeLock       = nullptr;
IOLock      *gPoolLock        = nullptr;
CdspSnapshot gPublished{};
FrpcRouter   gRouter{};
bool         gTransportUp     = false;
bool         gLinkBroken      = false;
bool         gServiceUp       = false;

uint64_t monotonicUs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return ns / 1000ULL;
}

uint64_t monotonicMs() {
    return monotonicUs() / 1000ULL;
}

void wakeWorker(uint32_t bits) {
    __atomic_fetch_or(&gPending, bits, __ATOMIC_RELEASE);
    thread_wakeup(reinterpret_cast<event_t>(&gPending));
}

// Primary-IRQ callback (lock-free, no allocation, no sleep).
void onCdspIpcc(uint16_t client, uint16_t signal, void *) {
    if (client != kIpccClient) return;
    __atomic_add_fetch(&gIrqCount, 1U, __ATOMIC_RELAXED);
    if (signal == kIpccSignalGlink) wakeWorker(kWakeGlink);
    else if (signal == kIpccSignalSmp2p) wakeWorker(kWakeSmp2p);
}

void kickGlink(void *) {
    (void)gaokun::ipcc::send(gaokun::ipcc::kProtoMproc, kIpccClient, kIpccSignalGlink);
}

void kickSmp2p() {
    (void)gaokun::ipcc::send(gaokun::ipcc::kProtoMproc, kIpccClient, kIpccSignalSmp2p);
}

uint32_t waitWorkerMs(uint32_t ms) {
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

void cleanRangeToPoc(const void *start, size_t length) {
    if (!start || !length) return;
    uint64_t ctr = 0ULL;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    const uintptr_t line = static_cast<uintptr_t>(4U) << ((ctr >> 16) & 15U);
    const uintptr_t beg = reinterpret_cast<uintptr_t>(start) & ~(line - 1U);
    const uintptr_t end = reinterpret_cast<uintptr_t>(start) + length;
    for (uintptr_t a = beg; a < end; a += line) {
        __asm__ volatile("dc civac, %0" :: "r"(a) : "memory");
    }
    __asm__ volatile("dsb sy" ::: "memory");
}

// Acquire / release a unique non-secure cb_reg from {1..8, 11..15}.
uint32_t leaseCbReg(uint32_t preferred = 0U) {
    IOLock *lk = __atomic_load_n(&gPoolLock, __ATOMIC_ACQUIRE);
    if (!lk) return 0U;
    IOLockLock(lk);
    uint32_t chosen = 0U;
    if (gaokun_cdsp_valid_cb_reg(preferred) &&
        (gCbRegInUseMask & (1U << preferred)) == 0U) {
        chosen = preferred;
    } else {
        for (uint32_t r : kValidCbRegs) {
            if ((gCbRegInUseMask & (1U << r)) == 0U) {
                chosen = r;
                break;
            }
        }
    }
    if (chosen != 0U) gCbRegInUseMask |= (1U << chosen);
    IOLockUnlock(lk);
    return chosen;
}

void unleaseCbReg(uint32_t cbReg, bool quarantined) {
    IOLock *lk = __atomic_load_n(&gPoolLock, __ATOMIC_ACQUIRE);
    if (!lk || !gaokun_cdsp_valid_cb_reg(cbReg)) return;
    IOLockLock(lk);
    if (quarantined) {
        // Keep cb_reg bit permanently set until reboot so no new session reuses it!
        ++gQuarantinedCnt;
    } else {
        gCbRegInUseMask &= ~(1U << cbReg);
    }
    IOLockUnlock(lk);
}

// -----------------------------------------------------------------------------
// Concurrent FastRPC call helpers (used by both probes and UserClient sessions).
// Strict global lock ordering: fwdLock/lstLock -> sess->lock -> gRpcLock (leaf).
// -----------------------------------------------------------------------------
int enqueueRpcSlot(uint32_t pd, const FrpcMsg &msgTemplate,
                   uint32_t &slotIdOut, uint64_t &ctxOut) {
    slotIdOut = 0U;
    ctxOut = 0ULL;
    IOLock *rlk = __atomic_load_n(&gRpcLock, __ATOMIC_ACQUIRE);
    if (!rlk) return -ENXIO;

    IOLockLock(rlk);
    if (!gTransportUp || gLinkBroken) {
        IOLockUnlock(rlk);
        return -EIO;
    }
    uint64_t ctx = 0ULL;
    const uint32_t slotId = gRouter.allocSlot(pd, ctx);
    if (slotId == 0U) {
        IOLockUnlock(rlk);
        return -EBUSY;
    }
    FrpcMsg msg = msgTemplate;
    msg.ctx = ctx;
    if (!gRouter.enqueueTx(msg)) {
        gRouter.releaseSlot(slotId);
        IOLockUnlock(rlk);
        return -EAGAIN;
    }
    IOLockUnlock(rlk);

    __asm__ volatile("dsb sy" ::: "memory");
    wakeWorker(kWakeTx);
    slotIdOut = slotId;
    ctxOut = ctx;
    return 0;
}

void releaseRpcSlot(uint32_t slotId, uint64_t expectedCtx) {
    if (slotId == 0U || slotId > FrpcRouter::kMaxSlots) return;
    IOLock *rlk = __atomic_load_n(&gRpcLock, __ATOMIC_ACQUIRE);
    if (!rlk) return;
    IOLockLock(rlk);
    FrpcRouter::Slot &s = gRouter.slots[slotId - 1U];
    if (s.inUse && s.ctx == expectedCtx) {
        gRouter.releaseSlot(slotId);
    }
    IOLockUnlock(rlk);
}

void wakeRpcSlot(uint32_t slotId) {
    if (slotId == 0U || slotId > FrpcRouter::kMaxSlots) return;
    IOLock *rlk = __atomic_load_n(&gRpcLock, __ATOMIC_ACQUIRE);
    if (!rlk) return;
    IOLockLock(rlk);
    thread_wakeup(reinterpret_cast<event_t>(&gRouter.slots[slotId - 1U]));
    IOLockUnlock(rlk);
}

int waitRpcSlot(uint32_t slotId, uint64_t expectedCtx, uint32_t timeoutMs,
                bool infiniteWait, bool releaseOnEarlyExit,
                const volatile bool *abort1, const volatile bool *abort2,
                int32_t &dspRetvalOut, bool &mayBeInFlightOut) {
    dspRetvalOut = 0;
    mayBeInFlightOut = false;
    if (slotId == 0U || slotId > FrpcRouter::kMaxSlots) return -EINVAL;

    IOLock *rlk = __atomic_load_n(&gRpcLock, __ATOMIC_ACQUIRE);
    if (!rlk) return -ENXIO;
    if (!infiniteWait) {
        if (timeoutMs == 0U) timeoutMs = kFrpcDefaultTimeoutMs;
        if (timeoutMs > kFrpcMaxTimeoutMs) timeoutMs = kFrpcMaxTimeoutMs;
    }

    uint64_t deadline = 0ULL;
    if (!infiniteWait) {
        clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    }
    FrpcRouter::Slot *slot = &gRouter.slots[slotId - 1U];

    for (;;) {
        IOLockLock(rlk);
        const bool valid = (slot->inUse && slot->ctx == expectedCtx);
        const bool done = valid && slot->done;
        const int32_t rv = slot->retval;
        const bool broken = gLinkBroken;
        if (done) {
            gRouter.releaseSlot(slotId);
            IOLockUnlock(rlk);
            __asm__ volatile("dsb sy" ::: "memory");
            dspRetvalOut = rv;
            return 0;
        }
        if (broken || !valid) {
            if (valid) gRouter.releaseSlot(slotId);
            IOLockUnlock(rlk);
            // Message was already submitted to TX before link dropped -> quarantine!
            mayBeInFlightOut = true;
            return -EIO;
        }
        if ((abort1 && __atomic_load_n(abort1, __ATOMIC_ACQUIRE)) ||
            (abort2 && __atomic_load_n(abort2, __ATOMIC_ACQUIRE))) {
            if (releaseOnEarlyExit) {
                gRouter.releaseSlot(slotId);
                mayBeInFlightOut = true;
            }
            IOLockUnlock(rlk);
            return -ECANCELED;
        }
        uint64_t sliceDeadline = deadline;
        if (infiniteWait) {
            clock_interval_to_deadline(250U, kMillisecondScale, &sliceDeadline);
        } else {
            const uint64_t now = mach_absolute_time();
            if (now >= deadline) {
                if (releaseOnEarlyExit) {
                    // Timeout: release slot (upper 48-bit seq drops late replies)
                    // and flag mayBeInFlightOut so caller quarantines DMA/SMMU!
                    gRouter.releaseSlot(slotId);
                    mayBeInFlightOut = true;
                }
                IOLockUnlock(rlk);
                return -ETIMEDOUT;
            }
        }
        assert_wait_deadline(reinterpret_cast<event_t>(slot),
                             infiniteWait ? THREAD_ABORTSAFE : THREAD_UNINT,
                             sliceDeadline);
        IOLockUnlock(rlk);
        const wait_result_t wr = thread_block(THREAD_CONTINUE_NULL);
        if (infiniteWait && wr == THREAD_INTERRUPTED) {
            IOLockLock(rlk);
            const bool doneNow = (slot->inUse && slot->ctx == expectedCtx && slot->done);
            const int32_t rvNow = slot->retval;
            if (doneNow) {
                gRouter.releaseSlot(slotId);
                IOLockUnlock(rlk);
                __asm__ volatile("dsb sy" ::: "memory");
                dspRetvalOut = rvNow;
                return 0;
            }
            if (releaseOnEarlyExit && slot->inUse && slot->ctx == expectedCtx) {
                gRouter.releaseSlot(slotId);
                mayBeInFlightOut = true;
            }
            IOLockUnlock(rlk);
            return -EINTR;
        }
    }
}

int submitAndWaitRpc(uint32_t pd, const FrpcMsg &msgTemplate, uint32_t timeoutMs,
                     int32_t &dspRetvalOut, bool &timedOutOut) {
    dspRetvalOut = 0;
    timedOutOut = false;
    uint32_t slotId = 0U;
    uint64_t ctx = 0ULL;
    const int eqRc = enqueueRpcSlot(pd, msgTemplate, slotId, ctx);
    if (eqRc != 0) return eqRc;
    return waitRpcSlot(slotId, ctx, timeoutMs, false, true, nullptr, nullptr,
                       dspRetvalOut, timedOutOut);
}

// -----------------------------------------------------------------------------
// IOSurfaceRoot zero-copy lookup (exact pattern verified in UniXNU-sheng VtHost.cpp)
// -----------------------------------------------------------------------------
struct SurfaceView {
    uint64_t base = 0ULL;
    uint64_t size = 0ULL;
    uint32_t id   = 0U;
};

IOService *getSurfaceRoot() {
    static IOService *root = nullptr;
    IOService *cur = __atomic_load_n(&root, __ATOMIC_ACQUIRE);
    if (cur) return cur;
    OSDictionary *matching = IOService::serviceMatching("IOSurfaceRoot");
    IOService *found = matching ? IOService::waitForMatchingService(matching, 1000000000ULL) : nullptr;
    OSSafeReleaseNULL(matching);
    if (found) {
        IOService *expected = nullptr;
        if (!__atomic_compare_exchange_n(&root, &expected, found, false,
                                         __ATOMIC_RELEASE, __ATOMIC_ACQUIRE)) {
            found->release();
            return expected;
        }
    }
    return found;
}

IOUserClient *openSurfaceClient(task_t task) {
    IOService *root = getSurfaceRoot();
    if (!root) return nullptr;
    IOUserClient *client = nullptr;
    const IOReturn r = root->newUserClient(task, task, 0U, nullptr, &client);
    if (r != kIOReturnSuccess || !client) {
        OSSafeReleaseNULL(client);
        return nullptr;
    }
    return client;
}

IOReturn callSurfaceMethod(IOUserClient *client, uint32_t selector,
                           const uint64_t *inScalars, uint32_t inCount,
                           uint64_t *outScalars, uint32_t outCount,
                           void *outStruct, uint32_t outStructSize) {
    IOExternalMethodArguments args{};
    args.version = kIOExternalMethodArgumentsCurrentVersion;
    args.selector = selector;
    args.scalarInput = inScalars;
    args.scalarInputCount = inCount;
    args.scalarOutput = outScalars;
    args.scalarOutputCount = outCount;
    args.structureOutput = outStruct;
    args.structureOutputSize = outStructSize;
    IOUserClient2022 *c22 = OSDynamicCast(IOUserClient2022, client);
    return c22 ? c22->externalMethod(selector, reinterpret_cast<IOExternalMethodArgumentsOpaque *>(&args))
               : client->callExternalMethod(selector, &args);
}

void releaseSurfaceForTask(IOUserClient *client, uint32_t surfaceId) {
    if (!client || surfaceId == 0U) return;
    const uint64_t id64 = surfaceId;
    (void)callSurfaceMethod(client, kSurfaceRelease, &id64, 1U, nullptr, 0U, nullptr, 0U);
}

IOUserClient *findProcessSurfaceHolder(int pid, const IOUserClient *skipClient) {
    IOService *root = getSurfaceRoot();
    OSIterator *it = root ? root->getClientIterator() : nullptr;
    if (!it) return nullptr;
    char prefix[24]{};
    snprintf(prefix, sizeof(prefix), "pid %d,", pid);
    const size_t plen = strlen(prefix);
    IOUserClient *found = nullptr;
    while (OSObject *obj = it->getNextObject()) {
        IOUserClient *c = OSDynamicCast(IOUserClient, obj);
        if (!c || c == skipClient || c->isInactive()) continue;
        OSString *creator = OSDynamicCast(OSString, c->getProperty(kIOUserClientCreatorKey));
        if (creator && strncmp(creator->getCStringNoCopy(), prefix, plen) == 0) {
            c->retain();
            found = c;
            break;
        }
    }
    it->release();
    return found;
}

bool lookupSurfaceForTask(IOUserClient *client, IOUserClient *holder,
                          uint32_t surfaceId, SurfaceView &view) {
    view = {};
    if (!client || surfaceId == 0U) return false;
    auto *res = static_cast<uint8_t *>(IOMallocData(kLockResultBytes));
    if (!res) return false;
    memset(res, 0, kLockResultBytes);

    IOReturn st = kIOReturnError;
    if (holder) {
        const uint64_t makeIn[2] = {surfaceId, 0ULL};
        uint64_t port = 0ULL;
        st = callSurfaceMethod(holder, kSurfaceMakePort, makeIn, 2U, &port, 1U, nullptr, 0U);
        if (st == kIOReturnSuccess) {
            st = callSurfaceMethod(client, kSurfaceFromPort, &port, 1U, nullptr, 0U, res, kLockResultBytes);
            mach_port_deallocate(get_task_ipcspace(current_task()), static_cast<mach_port_name_t>(port));
        }
    } else {
        const uint64_t id64 = surfaceId;
        st = callSurfaceMethod(client, kSurfaceLookup, &id64, 1U, nullptr, 0U, res, kLockResultBytes);
    }

    bool ok = (st == kIOReturnSuccess);
    if (ok) {
        view.base = readLe64(res + 0x00U);
        view.id = readLe32(res + 0x18U);
        view.size = readLe64(res + 0x20U);
        ok = (view.id == surfaceId && view.base != 0ULL && view.size != 0ULL);
        if (!ok) {
            // Release any lookup reference IOSurfaceRoot recorded before returning failure.
            releaseSurfaceForTask(client, view.id ? view.id : surfaceId);
            view = {};
        }
    }
    IOFreeData(res, kLockResultBytes);
    return ok;
}

// -----------------------------------------------------------------------------
// Per-UserClient CDSP Session (up to 8 concurrent sessions matching CB105..112)
// -----------------------------------------------------------------------------
struct SessionBuf {
    bool                 inUse        = false;
    bool                 isIOSurface  = false;
    bool                 readOnly     = false;
    bool                 coherent     = true;
    uint32_t             handle       = 0U;
    uint32_t             surfaceId    = 0U;
    uint32_t             surfaceSeed  = 0U;
    uint32_t             iova         = 0U;
    uint32_t             mappedSize   = 0U;
    uint32_t             pinCount     = 0U;
    uint32_t             importRefs   = 0U;
    uint64_t             dspAddr      = 0ULL;
    uint64_t             userVa       = 0ULL;
    IOMemoryDescriptor  *mem          = nullptr;
    IOMemoryMap         *userMap      = nullptr;
    IOMemoryMap         *kernMap      = nullptr;
    uint8_t             *kernVa       = nullptr;
};

struct MmapBuf {
    bool                      inUse      = false;
    bool                      unmapping  = false;
    uint64_t                  raddr      = 0ULL; // DSP VA returned by FASTRPC_RMID_INIT_MMAP
    uint64_t                  reqSize    = 0ULL; // original userland req->size
    uint32_t                  dspMapSize = 0U;   // 4 KiB-aligned size passed to INIT_MMAP/MUNMAP
    uint32_t                  iova       = 0U;   // 32-bit SMMU IOVA
    uint32_t                  mappedSize = 0U;   // 16 KiB-aligned SMMU + IOBuffer size
    uint64_t                  dspAddr    = 0ULL; // ((cb_reg << 32) | iova)
    IOBufferMemoryDescriptor *mem        = nullptr;
};

struct CdspSession {
    task_t   owner            = nullptr;
    int      ownerPid         = 0;
    IOLock  *lock             = nullptr; // protects bank, bufs[], guard, closing, inflight
    IOLock  *fwdLock          = nullptr; // serializes Window 0 (forward Invoke / SessionInit)
    IOLock  *lstLock          = nullptr; // serializes Window 1 (concurrent ListenerNext)

    volatile bool closing     = false;
    volatile bool listenerStop = false;
    bool     bankBound        = false;
    bool     pdUnsigned       = false;
    bool     pdRoot           = false;
    bool     listenerInit     = false;
    bool     releaseInFlight  = false;
    bool     releaseAttempted = false;
    int32_t  lastReleaseRv    = 0;
    bool     lastTeardownSafe = true;
    uint32_t listenerDefHdl   = 0U;
    uint32_t listenerSlotId   = 0U;
    uint64_t listenerSlotCtx  = 0ULL;
    SessionBuf *listenerInBuf = nullptr;
    SessionBuf *listenerOutBuf = nullptr;
    uint32_t listenerInCap    = 0U;
    FrpcPackedLayout listenerLay{};
    uint32_t pd               = kPdRoot;
    int32_t  clientId         = 0;
    uint32_t inflight         = 0U;
    uint32_t nextBufHandle    = 1U;
    uint32_t surfaceBufCount  = 0U;

    CdspBankInfo    bank{};
    SessionDmaGuard guard{};

    // Kernel-owned 128 KiB 3-window scratch DMA (60 KiB fwd | 64 KiB lst | 4 KiB rel).
    IOBufferMemoryDescriptor *scratchMem      = nullptr;
    IOMemoryMap              *scratchMap      = nullptr;
    uint8_t                  *scratchVa       = nullptr;
    uint32_t                  scratchIova     = 0U;
    uint64_t                  scratchDspAddr  = 0ULL;
    uint32_t                  scratchSize     = 0U;
    bool                      scratchCoherent = true;

    // Kernel-owned User PD init_mem (ALIGN(max(2 MiB, shell*4), 1 MiB)) when pdUnsigned.
    IOBufferMemoryDescriptor *initMem         = nullptr;
    uint32_t                  initIova        = 0U;
    uint64_t                  initDspAddr     = 0ULL;
    uint32_t                  initSize        = 0U;

    // Session-scoped IOSurfaceRoot clients (released once surfaceBufCount == 0 or on close).
    IOUserClient *surfaceClient = nullptr;
    IOUserClient *surfaceHolder = nullptr;

    SessionBuf bufs[kMaxSessionBufs]{};
    MmapBuf    mmaps[kMaxSessionMmaps]{};
    uint64_t   mmapTotalBytes = 0ULL;

    SessionBuf *findBuf(uint32_t h) {
        if (h == 0U) return nullptr;
        for (uint32_t i = 0U; i < kMaxSessionBufs; ++i) {
            if (bufs[i].inUse && bufs[i].handle == h) return &bufs[i];
        }
        return nullptr;
    }

    SessionBuf *findSurfaceBuf(uint32_t sid) {
        if (sid == 0U) return nullptr;
        for (uint32_t i = 0U; i < kMaxSessionBufs; ++i) {
            if (bufs[i].inUse && bufs[i].isIOSurface && bufs[i].surfaceId == sid) {
                return &bufs[i];
            }
        }
        return nullptr;
    }

    SessionBuf *allocBufSlot() {
        for (uint32_t i = 0U; i < kMaxSessionBufs; ++i) {
            if (!bufs[i].inUse) return &bufs[i];
        }
        return nullptr;
    }

    MmapBuf *allocMmapSlot() {
        for (uint32_t i = 0U; i < kMaxSessionMmaps; ++i) {
            if (!mmaps[i].inUse) return &mmaps[i];
        }
        return nullptr;
    }

    MmapBuf *findMmapSlot(uint64_t vaddrout, uint64_t size) {
        if (vaddrout == 0ULL) return nullptr;
        for (uint32_t i = 0U; i < kMaxSessionMmaps; ++i) {
            if (mmaps[i].inUse && !mmaps[i].unmapping && mmaps[i].raddr == vaddrout &&
                (size == 0ULL || size == mmaps[i].reqSize ||
                 size == mmaps[i].dspMapSize || size == mmaps[i].mappedSize)) {
                return &mmaps[i];
            }
        }
        return nullptr;
    }

    void dropSurfaceClientsLocked() {
        if (surfaceClient) {
            surfaceClient->clientClose();
            OSSafeReleaseNULL(surfaceClient);
        }
        OSSafeReleaseNULL(surfaceHolder);
    }

    int32_t listenerTid() const {
        return clientId + kFrpcListenerTidOff;
    }

    // Lazily acquire a compute CB + map the 128 KiB 3-window scratch DMA buffer.
    // Caller holds `lock`.
    int ensureBankLocked() {
        if (bankBound) return guard.isHealthy() ? 0 : -EIO;
        if (closing) return -ECANCELED;

        const uint32_t cbReg = leaseCbReg();
        if (cbReg == 0U) return -ENOSPC;

        CdspBankReport rep{};
        const int brc = acquireComputeBank(cbReg, bank, rep);
        if (brc != 0) {
            unleaseCbReg(cbReg, rep.retained);
            return brc;
        }

        const bool forceNoCoh = (__atomic_load_n(&gForceNoCoh, __ATOMIC_RELAXED) != 0U);
        IOOptionBits opts = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone);
        if (forceNoCoh) opts |= IOOptionBits(kIOMapWriteCombineCache);
        IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, opts, kFrpcScratchBytes, PAGE_SIZE);
        if (!mem || mem->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(mem);
            CdspBankReport relRep{};
            const bool clean = releaseComputeBank(bank.handle, relRep);
            unleaseCbReg(cbReg, !clean || relRep.retained);
            bank = {};
            return -ENOMEM;
        }

        IOMemoryMap *kmap = nullptr;
        uint8_t *kva = nullptr;
        if (forceNoCoh) {
            kmap = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            kva = kmap ? reinterpret_cast<uint8_t *>(kmap->getVirtualAddress()) : nullptr;
        } else {
            kva = static_cast<uint8_t *>(mem->getBytesNoCopy());
        }
        if (!kva) {
            OSSafeReleaseNULL(kmap);
            mem->complete();
            mem->release();
            CdspBankReport relRep{};
            const bool clean = releaseComputeBank(bank.handle, relRep);
            unleaseCbReg(cbReg, !clean || relRep.retained);
            bank = {};
            return -ENOMEM;
        }
        memset(kva, 0, kFrpcScratchBytes);
        __asm__ volatile("dsb sy" ::: "memory");

        uint32_t iova = 0U, mapped = 0U;
        uint64_t dsp = 0ULL;
        bool coh = true;
        const int mrc = mapComputeDescriptor(
            bank.handle, mem, 0ULL, kFrpcScratchBytes,
            false, forceNoCoh, GAOKUN_CDSP_PAGE_ALIGN,
            iova, dsp, mapped, coh);
        if (mrc != 0) {
            if (mrc == -EIO) {
                guard.smmuPoison = true;
                CdspBankReport qRep{};
                quarantineComputeBank(bank.handle, qRep);
                unleaseCbReg(cbReg, true);
                // Keep scratch memory wired until reboot!
                return mrc;
            }
            OSSafeReleaseNULL(kmap);
            mem->complete();
            mem->release();
            CdspBankReport relRep{};
            const bool clean = releaseComputeBank(bank.handle, relRep);
            unleaseCbReg(cbReg, !clean || relRep.retained);
            bank = {};
            return mrc;
        }

        scratchMem = mem;
        scratchMap = kmap;
        scratchVa = kva;
        scratchIova = iova;
        scratchDspAddr = dsp;
        scratchSize = mapped;
        scratchCoherent = coh;
        bank.coherent = coh;
        bankBound = true;
        clientId = static_cast<int32_t>(__atomic_fetch_add(&gNextClientId, 1U, __ATOMIC_RELAXED));

        __atomic_store_n(&gLastCbReg, bank.cbReg, __ATOMIC_RELAXED);
        __atomic_store_n(&gLastBank, bank.bank, __ATOMIC_RELAXED);
        __atomic_store_n(&gLastSlot, bank.slot, __ATOMIC_RELAXED);
        __atomic_store_n(&gLastSid, bank.sid, __ATOMIC_RELAXED);
        __atomic_add_fetch(&gMappedBytes, mapped, __ATOMIC_RELAXED);
        return 0;
    }

    // Send FASTRPC_RMID_INIT_RELEASE strictly on disjoint top 4 KiB page!
    // Serialized via releaseInFlight/releaseAttempted so concurrent SessionClose
    // and clientClose NEVER overwrite scratchVa + kFrpcRelOff or send duplicates.
    void sendReleaseIfAttached() {
        IOLockLock(lock);
        while (releaseInFlight) {
            assert_wait(reinterpret_cast<event_t>(&releaseInFlight), THREAD_UNINT);
            IOLockUnlock(lock);
            thread_block(THREAD_CONTINUE_NULL);
            IOLockLock(lock);
        }
        if (!bankBound || !guard.attached || guard.released || releaseAttempted || !scratchVa) {
            IOLockUnlock(lock);
            return;
        }
        releaseInFlight = true;
        releaseAttempted = true;
        const int32_t cid = clientId;
        const uint32_t curPd = pd;
        FrpcMsg relMsg{};
        const bool packed = packInitRelease(
            scratchVa, scratchDspAddr, scratchSize, cid, 0ULL, relMsg);
        if (!packed) {
            guard.timedOut = true;
            releaseInFlight = false;
            thread_wakeup(reinterpret_cast<event_t>(&releaseInFlight));
            IOLockUnlock(lock);
            return;
        }
        if (!scratchCoherent) {
            cleanRangeToPoc(scratchVa + kFrpcRelOff, kFrpcRelBytes);
        }
        ++inflight;
        IOLockUnlock(lock);

        int32_t rv = 0;
        bool timedOut = false;
        const int rc = submitAndWaitRpc(curPd, relMsg, kFrpcReleaseTimeoutMs, rv, timedOut);

        IOLockLock(lock);
        if (inflight > 0U) --inflight;
        thread_wakeup(reinterpret_cast<event_t>(&inflight));
        guard.releaseRv = (rc == 0) ? rv : rc;
        if (rc == 0 && !timedOut && rv == 0) {
            guard.released = true;
            guard.attached = false;
        } else {
            // Release failed or timed out -> quarantine DMA permanently until reboot!
            guard.timedOut = true;
        }
        releaseInFlight = false;
        thread_wakeup(reinterpret_cast<event_t>(&releaseInFlight));
        IOLockUnlock(lock);
    }

    void wakeParkedListener() {
        IOLockLock(lock);
        const uint32_t sid = listenerSlotId;
        IOLockUnlock(lock);
        if (sid != 0U) wakeRpcSlot(sid);
    }

    // Tear down buffers + compute bank ONLY if PR #135 safety invariant holds
    // (`guard.canReleaseDma() && inflight == 0`). Otherwise quarantine everything!
    void teardownSession(bool finalClose) {
        sendReleaseIfAttached();

        IOLockLock(lock);
        __atomic_store_n(&closing, true, __ATOMIC_RELEASE);
        __atomic_store_n(&listenerStop, true, __ATOMIC_RELEASE);
        const uint32_t parkedSid = listenerSlotId;
        IOLockUnlock(lock);
        if (parkedSid != 0U) wakeRpcSlot(parkedSid);

        IOLockLock(lock);
        // Wait briefly for any concurrent Invoke/ListenerNext threads to unwind.
        if (inflight > 0U) {
            uint64_t deadline = 0ULL;
            clock_interval_to_deadline(2500U, kMillisecondScale, &deadline);
            while (inflight > 0U && mach_absolute_time() < deadline) {
                assert_wait_deadline(reinterpret_cast<event_t>(&inflight), THREAD_UNINT, deadline);
                IOLockUnlock(lock);
                thread_block(THREAD_CONTINUE_NULL);
                IOLockLock(lock);
            }
            if (inflight > 0U) {
                guard.timedOut = true;
            }
        }

        const uint32_t cleanSid = listenerSlotId;
        const uint64_t cleanCtx = listenerSlotCtx;
        listenerSlotId = 0U;
        listenerSlotCtx = 0ULL;

        if (!bankBound) {
            if (!guard.canReleaseDma()) lastTeardownSafe = false;
            dropSurfaceClientsLocked();
            IOLockUnlock(lock);
            if (cleanSid != 0U) releaseRpcSlot(cleanSid, cleanCtx);
            return;
        }

        if (!guard.canReleaseDma() || inflight > 0U) {
            CdspBankFault flt{};
            if (readComputeBankFault(bank.handle, flt)) recordBankFault(flt);
            lastReleaseRv = guard.releaseRv;
            lastTeardownSafe = false;
            listenerInBuf = nullptr;
            listenerOutBuf = nullptr;
            listenerInCap = 0U;
            // PR #135 HARD RULE: NEVER unmap IOVAs or complete/release DMA pages
            // while DSP may still hold IOVA references! Quarantine until reboot.
            CdspBankReport qRep{};
            quarantineComputeBank(bank.handle, qRep);
            unleaseCbReg(bank.cbReg, true);
            bankBound = false;
            bank = {};
            // Keep scratchVa intact (scratchMem stays wired until reboot!) so any
            // still-unwinding in-flight RPC can never dereference nullptr.
            scratchMem = nullptr;
            scratchMap = nullptr;
            initMem = nullptr;
            for (uint32_t i = 0U; i < kMaxSessionBufs; ++i) {
                if (bufs[i].inUse) {
                    // Retain IOMemoryDescriptor wired until reboot; drop user mapping only.
                    OSSafeReleaseNULL(bufs[i].userMap);
                    bufs[i].inUse = false;
                    bufs[i].importRefs = 0U;
                    bufs[i].mem = nullptr;
                    bufs[i].kernMap = nullptr;
                    bufs[i].kernVa = nullptr;
                }
            }
            for (uint32_t i = 0U; i < kMaxSessionMmaps; ++i) {
                if (mmaps[i].inUse) {
                    // Retain apps_mem IOBufferMemoryDescriptor wired until reboot!
                    mmaps[i].inUse = false;
                    mmaps[i].unmapping = false;
                    mmaps[i].mem = nullptr;
                }
            }
            mmapTotalBytes = 0ULL;
            // Keep surfaceClient alive if any IOSurface was quarantined so its pages stay pinned!
            if (surfaceBufCount == 0U) dropSurfaceClientsLocked();
            else {
                surfaceClient = nullptr;
                surfaceHolder = nullptr;
            }
            IOLockUnlock(lock);
            if (cleanSid != 0U) releaseRpcSlot(cleanSid, cleanCtx);
            return;
        }

        // Clean release confirmed (rv == 0, 0 timeouts, 0 inflight): unpin any
        // parked listener buffers now that the PD is terminated, then unmap all.
        if (listenerInBuf && listenerInBuf->pinCount > 0U) --listenerInBuf->pinCount;
        if (listenerOutBuf && listenerOutBuf->pinCount > 0U) --listenerOutBuf->pinCount;
        listenerInBuf = nullptr;
        listenerOutBuf = nullptr;
        listenerInCap = 0U;
        bool anyPoison = false;
        for (uint32_t i = 0U; i < kMaxSessionBufs; ++i) {
            if (!bufs[i].inUse) continue;
            if (unmapComputeIova(bank.handle, bufs[i].iova, bufs[i].mappedSize) != 0) {
                anyPoison = true;
                break;
            }
            __atomic_sub_fetch(&gMappedBytes, bufs[i].mappedSize, __ATOMIC_RELAXED);
            OSSafeReleaseNULL(bufs[i].userMap);
            OSSafeReleaseNULL(bufs[i].kernMap);
            if (bufs[i].mem) {
                bufs[i].mem->complete();
                bufs[i].mem->release();
            }
            if (bufs[i].isIOSurface) {
                releaseSurfaceForTask(surfaceClient, bufs[i].surfaceId);
                if (surfaceBufCount > 0U) --surfaceBufCount;
            }
            bufs[i] = {};
        }
        if (!anyPoison) {
            for (uint32_t i = 0U; i < kMaxSessionMmaps; ++i) {
                if (!mmaps[i].inUse) continue;
                if (unmapComputeIova(bank.handle, mmaps[i].iova, mmaps[i].mappedSize) != 0) {
                    anyPoison = true;
                    break;
                }
                __atomic_sub_fetch(&gMappedBytes, mmaps[i].mappedSize, __ATOMIC_RELAXED);
                if (mmapTotalBytes >= mmaps[i].mappedSize) {
                    mmapTotalBytes -= mmaps[i].mappedSize;
                } else {
                    mmapTotalBytes = 0ULL;
                }
                if (mmaps[i].mem) {
                    mmaps[i].mem->complete();
                    mmaps[i].mem->release();
                }
                mmaps[i] = {};
            }
        }
        if (!anyPoison && initMem) {
            if (unmapComputeIova(bank.handle, initIova, initSize) != 0) {
                anyPoison = true;
            } else {
                __atomic_sub_fetch(&gMappedBytes, initSize, __ATOMIC_RELAXED);
                initMem->complete();
                initMem->release();
                initMem = nullptr;
                initIova = 0U;
                initDspAddr = 0ULL;
                initSize = 0U;
            }
        }
        if (!anyPoison && scratchMem) {
            if (unmapComputeIova(bank.handle, scratchIova, scratchSize) != 0) {
                anyPoison = true;
            } else {
                __atomic_sub_fetch(&gMappedBytes, scratchSize, __ATOMIC_RELAXED);
                OSSafeReleaseNULL(scratchMap);
                scratchMem->complete();
                scratchMem->release();
                scratchMem = nullptr;
                scratchVa = nullptr;
                scratchIova = 0U;
                scratchDspAddr = 0ULL;
                scratchSize = 0U;
            }
        }

        CdspBankFault flt{};
        if (readComputeBankFault(bank.handle, flt)) recordBankFault(flt);

        CdspBankReport relRep{};
        bool bankClean = false;
        if (anyPoison) {
            quarantineComputeBank(bank.handle, relRep);
            // Detach remaining descriptors without releasing so they stay wired until reboot.
            for (uint32_t i = 0U; i < kMaxSessionBufs; ++i) {
                if (bufs[i].inUse) {
                    OSSafeReleaseNULL(bufs[i].userMap);
                    bufs[i].inUse = false;
                    bufs[i].importRefs = 0U;
                    bufs[i].mem = nullptr;
                    bufs[i].kernMap = nullptr;
                    bufs[i].kernVa = nullptr;
                }
            }
            for (uint32_t i = 0U; i < kMaxSessionMmaps; ++i) {
                if (mmaps[i].inUse) {
                    mmaps[i].inUse = false;
                    mmaps[i].unmapping = false;
                    mmaps[i].mem = nullptr;
                }
            }
            mmapTotalBytes = 0ULL;
            scratchMem = nullptr;
            scratchMap = nullptr;
            initMem = nullptr;
        } else {
            bankClean = releaseComputeBank(bank.handle, relRep);
        }
        unleaseCbReg(bank.cbReg, !bankClean || relRep.retained);
        lastReleaseRv = guard.releaseRv;
        lastTeardownSafe = (!anyPoison && bankClean && !relRep.retained);
        bankBound = false;
        bank = {};
        listenerInit = false;
        releaseAttempted = false;
        listenerDefHdl = 0U;
        pdUnsigned = false;
        pdRoot = false;
        guard = {};
        if (!finalClose && lastTeardownSafe) {
            __atomic_store_n(&closing, false, __ATOMIC_RELEASE);
            __atomic_store_n(&listenerStop, false, __ATOMIC_RELEASE);
        }
        if (!anyPoison) dropSurfaceClientsLocked();
        IOLockUnlock(lock);
        if (cleanSid != 0U) releaseRpcSlot(cleanSid, cleanCtx);
    }
};

// -----------------------------------------------------------------------------
// Single `gaokun-cdsp` GLINK / SMP2P Transport Worker
// -----------------------------------------------------------------------------
struct SmemWindow {
    IOMemoryMap *map = nullptr;
    volatile uint8_t *va = nullptr;

    void close() {
        OSSafeReleaseNULL(map);
        va = nullptr;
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

struct CdspRuntime {
    int32_t  pre          = -1;
    uint32_t phase        = 1U;
    int32_t  error        = 0;
    uint32_t itemMask     = 0U;
    int32_t  slaveBits    = -1;
    uint32_t smp2pReady   = 0U;
    uint32_t frpcUp       = 0U;
    bool     irqAttached  = false;
    bool     glinkStarted = false;

    volatile uint8_t *smemVa = nullptr;
    QcomSmem          smem{};
    QcomSmemPartition part{};
    QcomSmp2p         p2p{};
    SlaveSnapshot     slave{};
    QcomGlink         glink{};
    QcomGlinkChannel *frpcCh = nullptr;
    uint8_t          *frpcGlinkBuf = nullptr;
    char              crashText[128]{};
    CdspSnapshot      snapBuf{};

    void initDefaults(int32_t preArg) {
        memset(this, 0, sizeof(*this));
        pre = preArg;
        phase = 1U;
        slaveBits = -1;
        slave.check = -1;
    }

    bool allocBuffers() {
        frpcGlinkBuf = static_cast<uint8_t *>(IOMallocData(kFrpcIntentSize * kFrpcIntentCount));
        if (!frpcGlinkBuf) return false;
        memset(frpcGlinkBuf, 0, kFrpcIntentSize * kFrpcIntentCount);
        return true;
    }

    void freeBuffers() {
        if (frpcGlinkBuf) {
            IOFreeData(frpcGlinkBuf, kFrpcIntentSize * kFrpcIntentCount);
            frpcGlinkBuf = nullptr;
        }
    }
};

volatile uint8_t *findItem(CdspRuntime *rt, uint16_t id, uint32_t *sizeOut) {
    uint32_t at = 0U, bytes = 0U;
    if (qcom_smem_find(&rt->smem, &rt->part, id, &at, &bytes) != QcomSmemOk) return nullptr;
    if (sizeOut) *sizeOut = bytes;
    return rt->smemVa + at;
}

int allocSmemItem(CdspRuntime *rt, uint16_t id, uint32_t size) {
    gaokun::ipcc::ScopedSmemMutex lock{};
    if (!lock.locked()) return -EBUSY;
    const int rc = qcom_smem_alloc(&rt->smem, &rt->part, id, size);
    return (rc == QcomSmemExists) ? 0 : rc;
}

void readCrashString(CdspRuntime *rt) {
    rt->crashText[0] = '\0';
    QcomSmemPartition global{};
    uint32_t at = 0U, size = 0U;
    if (qcom_smem_partition(&rt->smem, QCOM_SMEM_HOST_GLOBAL, QCOM_SMEM_HOST_GLOBAL, &global) != QcomSmemOk) {
        return;
    }
    if (qcom_smem_find(&rt->smem, &global, kSmemItemCrash, &at, &size) != QcomSmemOk || !size) {
        return;
    }
    size_t n = 0U;
    for (; n + 1U < sizeof(rt->crashText) && n < size; ++n) {
        const char c = static_cast<char>(rt->smemVa[at + n]);
        if (!c) break;
        rt->crashText[n] = (c >= 32 && c < 127) ? c : '.';
    }
    rt->crashText[n] = '\0';
}

void publishSnapshot(CdspRuntime *rt) {
    IOLock *lk = __atomic_load_n(&gSnapLock, __ATOMIC_ACQUIRE);
    if (!lk || !rt) return;

    CdspSnapshot &s = rt->snapBuf;
    memset(&s, 0, sizeof(s));
    s.pre = rt->pre;
    s.disabled = 0U;
    s.phase = rt->phase;
    s.smp2pReady = rt->smp2pReady;
    s.glinkUp = rt->frpcUp;
    s.servicePublished = __atomic_load_n(&gServiceUp, __ATOMIC_ACQUIRE) ? 1U : 0U;
    s.error = rt->error;
    s.lastProbe = __atomic_load_n(&gLastProbe, __ATOMIC_RELAXED);
    s.itemMask = rt->itemMask;
    s.slaveBits = rt->slaveBits;
    s.ipccIrqs = __atomic_load_n(&gIrqCount, __ATOMIC_RELAXED);
    s.glinkVer = rt->glink.version_agreed;
    s.glinkBroken = rt->glink.broken;
    s.glinkRx = rt->glink.rx_messages;
    s.glinkTx = rt->glink.tx_messages;
    s.activeSessions = __atomic_load_n(&gActiveSessions, __ATOMIC_RELAXED);
    s.totalSessions = __atomic_load_n(&gTotalSessions, __ATOMIC_RELAXED);
    s.quarantinedBanks = __atomic_load_n(&gQuarantinedCnt, __ATOMIC_RELAXED);
    s.cbReg = __atomic_load_n(&gLastCbReg, __ATOMIC_RELAXED);
    s.smmuBank = __atomic_load_n(&gLastBank, __ATOMIC_RELAXED);
    s.smmuSlot = __atomic_load_n(&gLastSlot, __ATOMIC_RELAXED);
    s.sid = __atomic_load_n(&gLastSid, __ATOMIC_RELAXED);
    s.smmuFault = __atomic_load_n(&gLastFsr, __ATOMIC_RELAXED);
    s.smmuFar = __atomic_load_n(&gLastFar, __ATOMIC_RELAXED);
    s.smmuFsynr0 = __atomic_load_n(&gLastFsynr0, __ATOMIC_RELAXED);
    s.smmuGfsr = __atomic_load_n(&gLastGfsr, __ATOMIC_RELAXED);
    s.lastRxCtx = __atomic_load_n(&gLastRxCtx, __ATOMIC_RELAXED);
    s.lastRxRv = __atomic_load_n(&gLastRxRv, __ATOMIC_RELAXED);
    s.pdUnsigned = __atomic_load_n(&gLastPdUnsigned, __ATOMIC_RELAXED);
    s.rootPdRv = __atomic_load_n(&gRootPdRv, __ATOMIC_RELAXED);
    s.rootRelRv = __atomic_load_n(&gRootRelRv, __ATOMIC_RELAXED);
    s.dspArchVer = __atomic_load_n(&gDspArchVer, __ATOMIC_RELAXED);
    s.dspHvx128 = __atomic_load_n(&gDspHvx128, __ATOMIC_RELAXED);
    s.dspVtcmPage = __atomic_load_n(&gDspVtcmPage, __ATOMIC_RELAXED);
    s.dspVtcmCount = __atomic_load_n(&gDspVtcmCount, __ATOMIC_RELAXED);
    s.dspUnsignedCap = __atomic_load_n(&gDspUnsignedCap, __ATOMIC_RELAXED);
    s.dspHmxDepth = __atomic_load_n(&gDspHmxDepth, __ATOMIC_RELAXED);
    s.invokeCount = __atomic_load_n(&gInvokeCount, __ATOMIC_RELAXED);
    s.invokeErrCount = __atomic_load_n(&gInvokeErrCount, __ATOMIC_RELAXED);
    s.mappedBytes = __atomic_load_n(&gMappedBytes, __ATOMIC_RELAXED);
    s.iosurfaceHits = __atomic_load_n(&gIosurfaceHits, __ATOMIC_RELAXED);
    strlcpy(s.crashText, rt->crashText, sizeof(s.crashText));

    IOLockLock(lk);
    gPublished = s;
    IOLockUnlock(lk);
}

void frpcStateCb(void *ctx, QcomGlinkChannel *, int up) {
    auto *rt = static_cast<CdspRuntime *>(ctx);
    rt->frpcUp = up ? 1U : 0U;
    IOLock *rlk = __atomic_load_n(&gRpcLock, __ATOMIC_ACQUIRE);
    if (rlk) {
        IOLockLock(rlk);
        gTransportUp = (up != 0);
        if (!up) {
            gRouter.abortAll(-EIO);
            for (uint32_t i = 0U; i < FrpcRouter::kMaxSlots; ++i) {
                thread_wakeup(reinterpret_cast<event_t>(&gRouter.slots[i]));
            }
        }
        IOLockUnlock(rlk);
    }
}

void frpcRxCb(void *, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
    __asm__ volatile("dsb sy" ::: "memory");
    IOLock *rlk = __atomic_load_n(&gRpcLock, __ATOMIC_ACQUIRE);
    if (!rlk) return;
    IOLockLock(rlk);
    const uint32_t slotId = gRouter.onRx(data, len);
    const uint64_t rxCtx = gRouter.lastRxCtx;
    const int32_t rxRv = gRouter.lastRxRetval;
    FrpcRouter::Slot *wakeSlot = (slotId >= 1U && slotId <= FrpcRouter::kMaxSlots)
                                     ? &gRouter.slots[slotId - 1U]
                                     : nullptr;
    IOLockUnlock(rlk);
    __atomic_store_n(&gLastRxCtx, rxCtx, __ATOMIC_RELAXED);
    __atomic_store_n(&gLastRxRv, rxRv, __ATOMIC_RELAXED);
    if (wakeSlot) {
        thread_wakeup(reinterpret_cast<event_t>(wakeSlot));
    }
}

int surveySmem(CdspRuntime *rt) {
    uint32_t mask = 0U;
    rt->slaveBits = -1;
    if (qcom_smem_partition(&rt->smem, kHostApps, kSmemRemotePid, &rt->part) == QcomSmemOk) {
        mask |= 1U << 8;
        const uint16_t ids[5] = {
            kSmemItemIn, kSmemItemOut, kSmemItemGDesc, kSmemItemGTx, kSmemItemGRx,
        };
        for (unsigned i = 0U; i < 5U; ++i) {
            if (findItem(rt, ids[i], nullptr)) mask |= 1U << i;
        }
        uint32_t inBytes = 0U;
        volatile uint8_t *in = findItem(rt, kSmemItemIn, &inBytes);
        if (rt->slave.load(reinterpret_cast<volatile uint32_t *>(in), inBytes)) {
            QcomSmp2p view{};
            view.in = rt->slave.words;
            view.local_pid = kHostApps;
            view.remote_pid = kSmemRemotePid;
            if (qcom_smp2p_check_in(view.in, kHostApps, kSmemRemotePid) == 0) {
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

int waitForCdsp(CdspRuntime *rt) {
    if (!rt->p2p.out) {
        int result = 0;
        {
            gaokun::ipcc::ScopedSmemMutex lock{};
            if (!lock.locked()) return -EBUSY;
            result = qcom_smem_alloc(&rt->smem, &rt->part, kSmemItemOut, QCOM_SMP2P_ITEM_BYTES);
        }
        if (result != QcomSmemOk && result != QcomSmemExists) return -ENOMEM;
        uint32_t size = 0U;
        auto *out = reinterpret_cast<volatile uint32_t *>(findItem(rt, kSmemItemOut, &size));
        if (!out || size < QCOM_SMP2P_ITEM_BYTES) return -EINVAL;
        if (result == QcomSmemOk) {
            qcom_smp2p_init_out(&rt->p2p, out, kHostApps, kSmemRemotePid);
            if (qcom_smp2p_add_entry(&rt->p2p, "master-kernel") < 0) return -EIO;
            kickSmp2p();
        } else {
            if (qcom_smp2p_check_in(out, kSmemRemotePid, kHostApps) != 0) return -EINVAL;
            QcomSmp2p view{};
            view.in = out;
            const int idx = qcom_smp2p_find_in(&view, "master-kernel");
            if (idx < 0 || qcom_smp2p_in_value(&view, idx)) return -EBUSY;
            rt->p2p.local_pid = kHostApps;
            rt->p2p.remote_pid = kSmemRemotePid;
            rt->p2p.out = out;
        }
    }

    uint64_t deadline = 0ULL;
    clock_interval_to_deadline(5000U, kMillisecondScale, &deadline);
    do {
        uint32_t size = 0U;
        auto *in = reinterpret_cast<volatile uint32_t *>(findItem(rt, kSmemItemIn, &size));
        if (rt->slave.load(in, size)) {
            rt->p2p.in = rt->slave.words;
            uint32_t value = 0U, changed = 0U;
            if (qcom_smp2p_service(&rt->p2p, "slave-kernel", &value, &changed)) kickSmp2p();
            rt->slaveBits = static_cast<int32_t>(value);
            if (value & kSmp2pStopped) {
                CdspBankFault flt{};
                if (snapshotAnyCdspFault(flt)) recordBankFault(flt);
                // Allow CDSP err_fatal handler ~25 ms to finish populating SMEM 601 SFR.
                IOSleep(25U);
                readCrashString(rt);
                return -EIO;
            }
            if (value & kSmp2pReady) {
                rt->smp2pReady = 1U;
                return 0;
            }
        }
        (void)waitWorkerMs(25U);
    } while (mach_absolute_time() < deadline);
    return -ETIMEDOUT;
}

int serviceSlave(CdspRuntime *rt) {
    uint32_t inSize = 0U;
    const auto *in = reinterpret_cast<volatile uint32_t *>(findItem(rt, kSmemItemIn, &inSize));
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
        CdspBankFault flt{};
        if (snapshotAnyCdspFault(flt)) recordBankFault(flt);
        // Allow CDSP err_fatal handler ~25 ms to finish populating SMEM 601 SFR.
        IOSleep(25U);
        readCrashString(rt);
        return -EIO;
    }
    return 0;
}

void drainGlinkTx(CdspRuntime *rt) {
    if (!rt->frpcCh || !rt->frpcUp || rt->glink.broken) return;
    IOLock *rlk = __atomic_load_n(&gRpcLock, __ATOMIC_ACQUIRE);
    if (!rlk) return;

    for (unsigned burst = 0U; burst < 16U; ++burst) {
        FrpcMsg msg{};
        IOLockLock(rlk);
        const bool has = gRouter.peekTx(msg);
        IOLockUnlock(rlk);
        if (!has) break;

        __asm__ volatile("dsb sy" ::: "memory");
        const int rc = qcom_glink_send(&rt->glink, rt->frpcCh, &msg, static_cast<uint32_t>(sizeof(msg)));
        if (rc == QcomGlinkOk) {
            IOLockLock(rlk);
            gRouter.popTx();
            IOLockUnlock(rlk);
        } else if (rc == QcomGlinkAgain) {
            break;
        } else {
            IOLockLock(rlk);
            gLinkBroken = true;
            gTransportUp = false;
            gRouter.abortAll(-EIO);
            for (uint32_t i = 0U; i < FrpcRouter::kMaxSlots; ++i) {
                thread_wakeup(reinterpret_cast<event_t>(&gRouter.slots[i]));
            }
            IOLockUnlock(rlk);
            break;
        }
    }
}

void cdspWorker(void *param, wait_result_t) {
    thread_set_thread_name(current_thread(), "gaokun-cdsp");
    const int32_t pre = static_cast<int32_t>(reinterpret_cast<intptr_t>(param));

    auto *rt = static_cast<CdspRuntime *>(IOMallocData(sizeof(CdspRuntime)));
    if (!rt) {
        thread_terminate(current_thread());
        return;
    }
    rt->initDefaults(pre);

    SmemWindow smemW{};
    auto failExit = [&](int32_t err) {
        rt->error = err;
        IOLock *rlk = __atomic_load_n(&gRpcLock, __ATOMIC_ACQUIRE);
        if (rlk) {
            IOLockLock(rlk);
            gLinkBroken = true;
            gTransportUp = false;
            gRouter.abortAll(err);
            for (uint32_t i = 0U; i < FrpcRouter::kMaxSlots; ++i) {
                thread_wakeup(reinterpret_cast<event_t>(&gRouter.slots[i]));
            }
            IOLockUnlock(rlk);
        }
        publishSnapshot(rt);
        if (rt->irqAttached) {
            (void)gaokun::ipcc::disableSignal(kIpccClient, kIpccSignalGlink);
            (void)gaokun::ipcc::disableSignal(kIpccClient, kIpccSignalSmp2p);
        }
        smemW.close();
        rt->freeBuffers();
        IOFreeData(rt, sizeof(CdspRuntime));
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
    if (!mayAttach(rt->pre, 0U, rt->slaveBits, rt->crashText)) {
        failExit(-ENXIO);
        return;
    }

    rt->phase = 2U;
    if (!gaokun::ipcc::ensureSmemMutex()) {
        failExit(-ENOMEM);
        return;
    }
    if (const int rc = gaokun::ipcc::registerClient(kIpccClient, onCdspIpcc, nullptr)) {
        failExit(rc);
        return;
    }
    rt->irqAttached = true;
    if (!gaokun::ipcc::enableSignal(kIpccClient, kIpccSignalGlink) ||
        !gaokun::ipcc::enableSignal(kIpccClient, kIpccSignalSmp2p)) {
        failExit(-EIO);
        return;
    }

    if (const int rc = waitForCdsp(rt)) {
        failExit(rc);
        return;
    }
    rt->itemMask |= 3U;

    rt->phase = 3U;
    if (!(rt->itemMask & (1U << 2))) {
        if (const int rc = allocSmemItem(rt, kSmemItemGDesc, 32U)) {
            failExit(rc);
            return;
        }
        rt->itemMask |= 1U << 2;
    }
    if (!(rt->itemMask & (1U << 3))) {
        if (const int rc = allocSmemItem(rt, kSmemItemGTx, kGlinkFifoSize)) {
            failExit(rc);
            return;
        }
        rt->itemMask |= 1U << 3;
    }

    uint32_t descSz = 0U, txSz = 0U, rxSz = 0U;
    volatile uint8_t *desc = findItem(rt, kSmemItemGDesc, &descSz);
    volatile uint8_t *txf = findItem(rt, kSmemItemGTx, &txSz);
    volatile uint8_t *rxf = findItem(rt, kSmemItemGRx, &rxSz);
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

    const QcomGlinkClient frpcCli = {frpcStateCb, frpcRxCb};
    rt->frpcCh = qcom_glink_channel(&rt->glink, kGlinkChannel,
                                    kFrpcIntentSize, kFrpcIntentCount,
                                    rt->frpcGlinkBuf, &frpcCli, rt, 0);
    if (!rt->frpcCh) {
        failExit(-ENOMEM);
        return;
    }
    rt->glinkStarted = true;
    publishSnapshot(rt);

    uint64_t lastPublishMs = 0ULL;
    uint32_t lastKey = 0U;
    bool pubTried = false;

    for (;;) {
        if (!rt->glink.rx.data) {
            uint32_t rsz = 0U;
            if (volatile uint8_t *rx = findItem(rt, kSmemItemGRx, &rsz)) {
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
        drainGlinkTx(rt);

        if (rt->frpcUp && !pubTried) {
            pubTried = true;
            if (gaokun_cdsp_service_publish() == 0) {
                __atomic_store_n(&gServiceUp, true, __ATOMIC_RELEASE);
                rt->phase = 4U;
            }
        }

        const uint64_t nowMs = monotonicMs();
        const uint32_t key =
            (rt->phase << 24) ^
            (rt->frpcUp << 16) ^
            (rt->glink.rx_messages << 8) ^
            rt->glink.tx_messages ^
            (__atomic_load_n(&gActiveSessions, __ATOMIC_RELAXED) << 20);
        if (key != lastKey || nowMs >= lastPublishMs + 500ULL) {
            lastKey = key;
            lastPublishMs = nowMs;
            publishSnapshot(rt);
        }

        (void)waitWorkerMs(25U);
    }
}

// -----------------------------------------------------------------------------
// Stepwise Probe Engine (kern.gaokun_cdsp_probe = 1..4)
// -----------------------------------------------------------------------------
int waitTransportReady(bool needGlink, uint32_t timeoutMs) {
    uint64_t deadline = 0ULL;
    clock_interval_to_deadline(timeoutMs, kMillisecondScale, &deadline);
    for (;;) {
        IOLock *lk = __atomic_load_n(&gSnapLock, __ATOMIC_ACQUIRE);
        if (!lk) return -ENXIO;
        IOLockLock(lk);
        const CdspSnapshot snap = gPublished;
        IOLockUnlock(lk);
        if (snap.error != 0) return snap.error;
        if (needGlink ? (snap.smp2pReady && snap.glinkUp) : (snap.smp2pReady != 0U)) {
            return 0;
        }
        if (mach_absolute_time() >= deadline) return -ETIMEDOUT;
        IOSleep(25U);
    }
}

// Mode 3: Root PD INIT_ATTACH + GET_DSP_INFO + safe disjoint-page INIT_RELEASE.
// Mode 4: Mode 3 prerequisites + SMMU pool audit + reverse-VFS adsp_default_listener open/close check.
int runRootPdProbe(bool checkListener) {
    const int waitRc = waitTransportReady(true, 5000U);
    if (waitRc != 0) return waitRc;

    if (checkListener) {
        CdspPoolSurvey pool{};
        if (surveyCdspPool(1U, pool) != 0 || !pool.ok || pool.freeBankCount == 0U) {
            return -EBUSY;
        }
    }

    auto *sess = static_cast<CdspSession *>(gaokun_cdsp_session_open(kernel_task, 0));
    if (!sess) return -ENOMEM;

    int rc = 0;
    {
        gaokun_cdsp_session_init_req_t initReq{};
        initReq.attrs = GAOKUN_CDSP_ATTR_ROOT_PD;
        gaokun_cdsp_session_init_resp_t initResp{};
        rc = gaokun_cdsp_session_init(sess, &initReq, &initResp);
        __atomic_store_n(&gRootPdRv, initResp.dsp_retval, __ATOMIC_RELAXED);
        if (rc != 0 || initResp.dsp_retval != 0) {
            rc = rc ? rc : -EIO;
        }
    }

    if (rc == 0 && !checkListener) {
        // Query GET_DSP_INFO (FASTRPC_DSP_UTILITIES_HANDLE=2, method=0, 1-in 1-out).
        uint32_t attrs[kDspAttrMaxCount]{};
        uint32_t reqLen = kDspAttrMaxCount - 1U;
        IOLockLock(sess->fwdLock);
        IOLockLock(sess->lock);
        FrpcArgSpec specs[2]{};
        specs[0].inlineIn = reinterpret_cast<const uint8_t *>(&reqLen);
        specs[0].len = sizeof(reqLen);
        specs[1].len = reqLen * sizeof(uint32_t);
        FrpcMsg msg{};
        FrpcPackedLayout lay{};
        const bool packed = packInvoke(
            sess->scratchVa + kFrpcFwdOff, sess->scratchDspAddr + kFrpcFwdOff, kFrpcFwdBytes,
            sess->clientId, sess->clientId, true, 0ULL,
            kFrpcHandleDspUtils, frpcScalars(0U, 1U, 1U), specs, 2U, msg, lay);
        if (packed) {
            if (!sess->scratchCoherent) {
                cleanRangeToPoc(sess->scratchVa + kFrpcFwdOff, lay.msgSize);
            }
            ++sess->inflight;
        }
        IOLockUnlock(sess->lock);

        if (packed) {
            int32_t dspRv = 0;
            bool timedOut = false;
            const int rpcRc = submitAndWaitRpc(kPdRoot, msg, kFrpcDefaultTimeoutMs, dspRv, timedOut);
            IOLockLock(sess->lock);
            if (sess->inflight > 0U) --sess->inflight;
            if (timedOut) {
                sess->guard.timedOut = true;
                rc = -ETIMEDOUT;
            } else if (rpcRc != 0) {
                rc = rpcRc;
            } else if (dspRv == 0 && lay.outLen[0] >= reqLen * sizeof(uint32_t)) {
                if (!sess->scratchCoherent) {
                    cleanRangeToPoc(sess->scratchVa + kFrpcFwdOff + lay.outOff[0], lay.outLen[0]);
                }
                memcpy(&attrs[1], sess->scratchVa + kFrpcFwdOff + lay.outOff[0], reqLen * sizeof(uint32_t));
                __atomic_store_n(&gDspUnsignedCap, attrs[kDspAttrUnsignedPd], __ATOMIC_RELAXED);
                __atomic_store_n(&gDspHvx128, attrs[kDspAttrHvx128B], __ATOMIC_RELAXED);
                __atomic_store_n(&gDspVtcmPage, attrs[kDspAttrVtcmPage], __ATOMIC_RELAXED);
                __atomic_store_n(&gDspVtcmCount, attrs[kDspAttrVtcmCount], __ATOMIC_RELAXED);
                __atomic_store_n(&gDspArchVer, attrs[kDspAttrArchVer], __ATOMIC_RELAXED);
                __atomic_store_n(&gDspHmxDepth, attrs[kDspAttrHmxDepth], __ATOMIC_RELAXED);
            } else if (dspRv != kFrpcDspUnsupported) {
                __atomic_store_n(&gRootPdRv, dspRv, __ATOMIC_RELAXED);
            }
            IOLockUnlock(sess->lock);
        } else {
            rc = -EINVAL;
        }
        IOLockUnlock(sess->fwdLock);
    } else if (rc == 0 && checkListener) {
        // Mode 4: verify reverse-RPC remotectl_open("adsp_default_listener") + close
        // cleanly confirms DSP reverse-VFS listener readiness without loading blobs.
        static constexpr char kDefName[] = "adsp_default_listener";
        uint8_t primIn[8]{};
        writeLe32(primIn + 0U, static_cast<uint32_t>(sizeof(kDefName)));
        writeLe32(primIn + 4U, 256U);

        IOLockLock(sess->fwdLock);
        IOLockLock(sess->lock);
        FrpcArgSpec specs[4]{};
        specs[0].inlineIn = primIn;
        specs[0].len = sizeof(primIn);
        specs[1].inlineIn = reinterpret_cast<const uint8_t *>(kDefName);
        specs[1].len = static_cast<uint32_t>(sizeof(kDefName));
        specs[2].len = 8U;
        specs[3].len = 256U;
        FrpcMsg msg{};
        FrpcPackedLayout lay{};
        const bool packed = packInvoke(
            sess->scratchVa + kFrpcFwdOff, sess->scratchDspAddr + kFrpcFwdOff, kFrpcFwdBytes,
            sess->clientId, sess->clientId, false, 0ULL,
            kFrpcHandleRemCtl, frpcScalars(0U, 2U, 2U), specs, 4U, msg, lay);
        if (packed) {
            if (!sess->scratchCoherent) {
                cleanRangeToPoc(sess->scratchVa + kFrpcFwdOff, lay.msgSize);
            }
            ++sess->inflight;
        }
        IOLockUnlock(sess->lock);

        uint32_t openedHdl = 0U;
        if (packed) {
            int32_t dspRv = 0;
            bool timedOut = false;
            const int rpcRc = submitAndWaitRpc(kPdRoot, msg, kFrpcDefaultTimeoutMs, dspRv, timedOut);
            IOLockLock(sess->lock);
            if (sess->inflight > 0U) --sess->inflight;
            if (timedOut) {
                sess->guard.timedOut = true;
                rc = -ETIMEDOUT;
            } else if (rpcRc != 0) {
                rc = rpcRc;
            } else if (dspRv == 0 && lay.outLen[0] >= 8U) {
                if (!sess->scratchCoherent) {
                    cleanRangeToPoc(sess->scratchVa + kFrpcFwdOff + lay.outOff[0], 8U);
                }
                openedHdl = readLe32(sess->scratchVa + kFrpcFwdOff + lay.outOff[0]);
            }
            IOLockUnlock(sess->lock);
        }

        // Best-effort remotectl_close(openedHdl) before INIT_RELEASE.
        if (rc == 0 && openedHdl != 0U) {
            uint8_t closeIn[8]{};
            writeLe32(closeIn + 0U, openedHdl);
            writeLe32(closeIn + 4U, 256U);
            IOLockLock(sess->lock);
            FrpcArgSpec cSpecs[3]{};
            cSpecs[0].inlineIn = closeIn;
            cSpecs[0].len = sizeof(closeIn);
            cSpecs[1].len = 4U;
            cSpecs[2].len = 256U;
            FrpcMsg cMsg{};
            FrpcPackedLayout cLay{};
            const bool cPacked = packInvoke(
                sess->scratchVa + kFrpcFwdOff, sess->scratchDspAddr + kFrpcFwdOff, kFrpcFwdBytes,
                sess->clientId, sess->clientId, false, 0ULL,
                kFrpcHandleRemCtl, frpcScalars(1U, 1U, 2U), cSpecs, 3U, cMsg, cLay);
            if (cPacked) {
                if (!sess->scratchCoherent) {
                    cleanRangeToPoc(sess->scratchVa + kFrpcFwdOff, cLay.msgSize);
                }
                ++sess->inflight;
            }
            IOLockUnlock(sess->lock);
            if (cPacked) {
                int32_t closeRv = 0;
                bool closeTo = false;
                (void)submitAndWaitRpc(kPdRoot, cMsg, kFrpcReleaseTimeoutMs, closeRv, closeTo);
                IOLockLock(sess->lock);
                if (sess->inflight > 0U) --sess->inflight;
                if (closeTo) sess->guard.timedOut = true;
                IOLockUnlock(sess->lock);
            }
        }
        IOLockUnlock(sess->fwdLock);
    }

    CdspBankFault flt{};
    if (sess->bankBound && readComputeBankFault(sess->bank.handle, flt)) {
        recordBankFault(flt);
    }
    const uint32_t fsr = flt.fsr;

    // Always issue disjoint-page INIT_RELEASE + clean CB release (or quarantine on timeout!).
    sess->teardownSession(true);
    __atomic_store_n(&gRootRelRv, sess->lastReleaseRv, __ATOMIC_RELAXED);
    const bool safe = sess->lastTeardownSafe;
    gaokun_cdsp_session_close_and_free(sess);

    if (rc == 0 && (!safe || (fsr & kSmmuFaultBits) != 0U)) {
        rc = -EIO;
    }
    return rc;
}

} // namespace

// -----------------------------------------------------------------------------
// External C Session API (consumed by GaokunCdspService.cpp)
// -----------------------------------------------------------------------------
extern "C" void *gaokun_cdsp_session_open(task_t owner, int pid) {
    if (!owner) return nullptr;
    auto *sess = static_cast<CdspSession *>(IOMallocData(sizeof(CdspSession)));
    if (!sess) return nullptr;
    memset(sess, 0, sizeof(*sess));
    sess->owner = owner;
    sess->ownerPid = pid;
    sess->lastTeardownSafe = true;
    sess->lock = IOLockAlloc();
    sess->fwdLock = IOLockAlloc();
    sess->lstLock = IOLockAlloc();
    sess->nextBufHandle = 1U;
    if (!sess->lock || !sess->fwdLock || !sess->lstLock) {
        if (sess->lock) IOLockFree(sess->lock);
        if (sess->fwdLock) IOLockFree(sess->fwdLock);
        if (sess->lstLock) IOLockFree(sess->lstLock);
        IOFreeData(sess, sizeof(CdspSession));
        return nullptr;
    }
    __atomic_add_fetch(&gActiveSessions, 1U, __ATOMIC_RELAXED);
    __atomic_add_fetch(&gTotalSessions, 1U, __ATOMIC_RELAXED);
    return sess;
}

extern "C" void gaokun_cdsp_session_begin_close(void *opaque) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess) return;
    // Send FASTRPC_RMID_INIT_RELEASE on disjoint top 4 KiB page FIRST so CDSP
    // cleanly aborts any parked ListenerNext / Invoke thread before we set
    // sess->closing = true and wake any still-waiting listener thread.
    sess->sendReleaseIfAttached();
    __atomic_store_n(&sess->closing, true, __ATOMIC_RELEASE);
    __atomic_store_n(&sess->listenerStop, true, __ATOMIC_RELEASE);
    sess->wakeParkedListener();
}

extern "C" void gaokun_cdsp_session_close_and_free(void *opaque) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess) return;
    sess->teardownSession(true);
    if (sess->lock) IOLockFree(sess->lock);
    if (sess->fwdLock) IOLockFree(sess->fwdLock);
    if (sess->lstLock) IOLockFree(sess->lstLock);
    IOFreeData(sess, sizeof(CdspSession));
    __atomic_sub_fetch(&gActiveSessions, 1U, __ATOMIC_RELAXED);
}

extern "C" int gaokun_cdsp_session_get_info(void *opaque, gaokun_cdsp_info_t *out) {
    if (!out) return -EINVAL;
    CdspSnapshot snap{};
    IOLock *lk = __atomic_load_n(&gSnapLock, __ATOMIC_ACQUIRE);
    if (lk) {
        IOLockLock(lk);
        snap = gPublished;
        IOLockUnlock(lk);
    }
    fillCdspAbiInfo(snap, *out);
    if (opaque) {
        auto *sess = static_cast<CdspSession *>(opaque);
        IOLockLock(sess->lock);
        if (sess->bankBound) {
            out->cb_reg = sess->bank.cbReg;
            out->smmu_cb_idx = sess->bank.bank;
            out->sid = sess->bank.sid;
            out->pd_unsigned = sess->pdUnsigned ? 1U : 0U;
        }
        IOLockUnlock(sess->lock);
    }
    return 0;
}

extern "C" int gaokun_cdsp_session_alloc_dma(void *opaque,
                                             const gaokun_cdsp_alloc_dma_req_t *req,
                                             gaokun_cdsp_buf_resp_t *resp) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess || !req || !resp) return -EINVAL;
    memset(resp, 0, sizeof(*resp));
    if (req->size == 0ULL || req->size > kFrpcMaxBufBytes || req->reserved != 0U) return -EINVAL;
    if ((req->flags & ~(GAOKUN_CDSP_BUF_FLAG_RO | GAOKUN_CDSP_BUF_FLAG_NONCOH)) != 0U) {
        return -EINVAL;
    }

    uint32_t alignedSize = 0U;
    if (!IovaAllocator<256U>::alignUp16K(static_cast<uint32_t>(req->size), alignedSize)) {
        return -EINVAL;
    }

    const bool readOnly = (req->flags & GAOKUN_CDSP_BUF_FLAG_RO) != 0U;
    const bool forceNoCoh = ((req->flags & GAOKUN_CDSP_BUF_FLAG_NONCOH) != 0U) ||
                            (__atomic_load_n(&gForceNoCoh, __ATOMIC_RELAXED) != 0U);

    IOLockLock(sess->lock);
    if (sess->closing || !sess->guard.isHealthy()) {
        IOLockUnlock(sess->lock);
        return -EIO;
    }
    const int brc = sess->ensureBankLocked();
    if (brc != 0) {
        IOLockUnlock(sess->lock);
        return brc;
    }
    SessionBuf *slot = sess->allocBufSlot();
    if (!slot) {
        IOLockUnlock(sess->lock);
        return -ENOSPC;
    }

    IOOptionBits opts = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryKernelUserShared);
    if (forceNoCoh) opts |= IOOptionBits(kIOMapWriteCombineCache);
    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, opts, alignedSize, PAGE_SIZE);
    if (!mem || mem->prepare() != kIOReturnSuccess) {
        OSSafeReleaseNULL(mem);
        IOLockUnlock(sess->lock);
        return -ENOMEM;
    }
    IOMemoryMap *kmap = nullptr;
    uint8_t *kva = nullptr;
    if (forceNoCoh) {
        kmap = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        kva = kmap ? reinterpret_cast<uint8_t *>(kmap->getVirtualAddress()) : nullptr;
    } else {
        kva = static_cast<uint8_t *>(mem->getBytesNoCopy());
    }
    if (!kva) {
        OSSafeReleaseNULL(kmap);
        mem->complete();
        mem->release();
        IOLockUnlock(sess->lock);
        return -ENOMEM;
    }
    memset(kva, 0, alignedSize);
    __asm__ volatile("dsb sy" ::: "memory");

    IOMemoryMap *umap = nullptr;
    if (sess->owner != kernel_task) {
        IOOptionBits mapOpts = kIOMapAnywhere;
        if (forceNoCoh) mapOpts |= kIOMapWriteCombineCache;
        umap = mem->createMappingInTask(sess->owner, 0, mapOpts);
        if (!umap || !umap->getAddress()) {
            OSSafeReleaseNULL(umap);
            OSSafeReleaseNULL(kmap);
            mem->complete();
            mem->release();
            IOLockUnlock(sess->lock);
            return -ENOMEM;
        }
    }

    uint32_t iova = 0U, mapped = 0U;
    uint64_t dsp = 0ULL;
    bool coh = true;
    const int mrc = mapComputeDescriptor(
        sess->bank.handle, mem, 0ULL, alignedSize,
        readOnly, forceNoCoh, GAOKUN_CDSP_PAGE_ALIGN,
        iova, dsp, mapped, coh);
    if (mrc != 0) {
        OSSafeReleaseNULL(umap);
        if (mrc == -EIO) {
            sess->guard.smmuPoison = true;
            // Keep DMA descriptor wired until reboot on SMMU poison!
        } else {
            OSSafeReleaseNULL(kmap);
            mem->complete();
            mem->release();
        }
        IOLockUnlock(sess->lock);
        return mrc;
    }

    uint32_t h = sess->nextBufHandle++;
    if (sess->nextBufHandle == 0U) sess->nextBufHandle = 1U;
    while (h == 0U || sess->findBuf(h) != nullptr) {
        h = sess->nextBufHandle++;
        if (sess->nextBufHandle == 0U) sess->nextBufHandle = 1U;
    }
    *slot = {};
    slot->inUse = true;
    slot->isIOSurface = false;
    slot->readOnly = readOnly;
    slot->coherent = coh;
    slot->handle = h;
    slot->iova = iova;
    slot->mappedSize = mapped;
    slot->importRefs = 1U;
    slot->dspAddr = dsp;
    slot->userVa = umap ? umap->getAddress() : 0ULL;
    slot->mem = mem;
    slot->userMap = umap;
    slot->kernMap = kmap;
    slot->kernVa = kva;

    __atomic_add_fetch(&gMappedBytes, mapped, __ATOMIC_RELAXED);

    resp->buf_handle = h;
    resp->cb_reg = sess->bank.cbReg;
    resp->iova = iova;
    resp->mapped_size = mapped;
    resp->dsp_addr = dsp;
    resp->user_va = slot->userVa;
    IOLockUnlock(sess->lock);
    return 0;
}

extern "C" int gaokun_cdsp_session_import_iosurface(void *opaque,
                                                    const gaokun_cdsp_import_iosurface_req_t *req,
                                                    gaokun_cdsp_buf_resp_t *resp) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess || !req || !resp) return -EINVAL;
    memset(resp, 0, sizeof(*resp));
    if (req->surface_id == 0U || req->reserved != 0U) return -EINVAL;
    if ((req->flags & ~(GAOKUN_CDSP_BUF_FLAG_RO | GAOKUN_CDSP_BUF_FLAG_NONCOH)) != 0U) {
        return -EINVAL;
    }
    if (req->expected_bytes > kFrpcMaxBufBytes) return -EINVAL;
    if (sess->owner == kernel_task) return -EINVAL;

    const bool readOnly = (req->flags & GAOKUN_CDSP_BUF_FLAG_RO) != 0U;
    const bool forceNoCoh = (req->flags & GAOKUN_CDSP_BUF_FLAG_NONCOH) != 0U;

    IOLockLock(sess->lock);
    if (sess->closing || !sess->guard.isHealthy()) {
        IOLockUnlock(sess->lock);
        return -EIO;
    }
    const int brc = sess->ensureBankLocked();
    if (brc != 0) {
        IOLockUnlock(sess->lock);
        return brc;
    }

    // Fast path: surface_id is already pinned by sess->surfaceClient (cannot be recycled!).
    if (SessionBuf *cached = sess->findSurfaceBuf(req->surface_id)) {
        if (cached->readOnly == readOnly &&
            (!forceNoCoh || !cached->coherent) &&
            (req->expected_bytes == 0ULL || cached->mappedSize >= req->expected_bytes)) {
            if (cached->importRefs == UINT32_MAX) {
                IOLockUnlock(sess->lock);
                return -EBUSY;
            }
            ++cached->importRefs;
            cached->surfaceSeed = req->seed;
            __asm__ volatile("dsb sy" ::: "memory");
            __atomic_add_fetch(&gIosurfaceHits, 1ULL, __ATOMIC_RELAXED);
            resp->buf_handle = cached->handle;
            resp->cb_reg = sess->bank.cbReg;
            resp->iova = cached->iova;
            resp->mapped_size = cached->mappedSize;
            resp->dsp_addr = cached->dspAddr;
            resp->user_va = cached->userVa;
            IOLockUnlock(sess->lock);
            return 0;
        }
        // Requested permission upgrade (RO -> RW) requires explicit UnmapBuf first.
        IOLockUnlock(sess->lock);
        return -EEXIST;
    }

    SessionBuf *slot = sess->allocBufSlot();
    if (!slot) {
        IOLockUnlock(sess->lock);
        return -ENOSPC;
    }

    if (!sess->surfaceClient) {
        sess->surfaceClient = openSurfaceClient(sess->owner);
        if (!sess->surfaceClient) {
            IOLockUnlock(sess->lock);
            return -ENODEV;
        }
    }

    SurfaceView view{};
    bool found = lookupSurfaceForTask(sess->surfaceClient, nullptr, req->surface_id, view);
    if (!found) {
        if (sess->surfaceHolder && sess->surfaceHolder->isInactive()) {
            OSSafeReleaseNULL(sess->surfaceHolder);
        }
        if (!sess->surfaceHolder && sess->ownerPid > 0) {
            sess->surfaceHolder = findProcessSurfaceHolder(sess->ownerPid, sess->surfaceClient);
        }
        if (sess->surfaceHolder) {
            found = lookupSurfaceForTask(sess->surfaceClient, sess->surfaceHolder, req->surface_id, view);
        }
    }
    if (!found) {
        if (sess->surfaceBufCount == 0U) sess->dropSurfaceClientsLocked();
        IOLockUnlock(sess->lock);
        return -ENOENT;
    }
    if (view.size == 0ULL || view.size > kFrpcMaxBufBytes ||
        (view.base & (GAOKUN_CDSP_PAGE_ALIGN - 1U)) != 0ULL) {
        releaseSurfaceForTask(sess->surfaceClient, req->surface_id);
        if (sess->surfaceBufCount == 0U) sess->dropSurfaceClientsLocked();
        IOLockUnlock(sess->lock);
        return -ENOENT;
    }
    if (req->expected_bytes > 0ULL && view.size < req->expected_bytes) {
        releaseSurfaceForTask(sess->surfaceClient, req->surface_id);
        if (sess->surfaceBufCount == 0U) sess->dropSurfaceClientsLocked();
        IOLockUnlock(sess->lock);
        return -EINVAL;
    }

    uint32_t alignedSize = 0U;
    if (!IovaAllocator<256U>::alignUp16K(static_cast<uint32_t>(view.size), alignedSize) ||
        view.base > UINT64_MAX - alignedSize) {
        releaseSurfaceForTask(sess->surfaceClient, req->surface_id);
        if (sess->surfaceBufCount == 0U) sess->dropSurfaceClientsLocked();
        IOLockUnlock(sess->lock);
        return -EINVAL;
    }

    const IODirection dir = readOnly ? kIODirectionOut : kIODirectionInOut;
    IOMemoryDescriptor *mem = IOMemoryDescriptor::withAddressRange(
        view.base, alignedSize, dir, sess->owner);
    if (!mem || mem->prepare() != kIOReturnSuccess) {
        OSSafeReleaseNULL(mem);
        releaseSurfaceForTask(sess->surfaceClient, req->surface_id);
        if (sess->surfaceBufCount == 0U) sess->dropSurfaceClientsLocked();
        IOLockUnlock(sess->lock);
        return -EFAULT;
    }

    uint32_t iova = 0U, mapped = 0U;
    uint64_t dsp = 0ULL;
    bool coh = true;
    const int mrc = mapComputeDescriptor(
        sess->bank.handle, mem, 0ULL, alignedSize,
        readOnly, forceNoCoh, GAOKUN_CDSP_PAGE_ALIGN,
        iova, dsp, mapped, coh);
    if (mrc != 0) {
        if (mrc == -EIO) {
            sess->guard.smmuPoison = true;
            // On SMMU poison, keep IOSurface pinned in surfaceClient until reboot!
        } else {
            mem->complete();
            mem->release();
            releaseSurfaceForTask(sess->surfaceClient, req->surface_id);
            if (sess->surfaceBufCount == 0U) sess->dropSurfaceClientsLocked();
        }
        IOLockUnlock(sess->lock);
        return mrc;
    }

    uint32_t h = sess->nextBufHandle++;
    if (sess->nextBufHandle == 0U) sess->nextBufHandle = 1U;
    while (h == 0U || sess->findBuf(h) != nullptr) {
        h = sess->nextBufHandle++;
        if (sess->nextBufHandle == 0U) sess->nextBufHandle = 1U;
    }
    *slot = {};
    slot->inUse = true;
    slot->isIOSurface = true;
    slot->readOnly = readOnly;
    slot->coherent = coh;
    slot->handle = h;
    slot->surfaceId = req->surface_id;
    slot->surfaceSeed = req->seed;
    slot->iova = iova;
    slot->mappedSize = mapped;
    slot->importRefs = 1U;
    slot->dspAddr = dsp;
    slot->userVa = view.base;
    slot->mem = mem;
    ++sess->surfaceBufCount;

    __atomic_add_fetch(&gMappedBytes, mapped, __ATOMIC_RELAXED);

    resp->buf_handle = h;
    resp->cb_reg = sess->bank.cbReg;
    resp->iova = iova;
    resp->mapped_size = mapped;
    resp->dsp_addr = dsp;
    resp->user_va = view.base;
    IOLockUnlock(sess->lock);
    return 0;
}

extern "C" int gaokun_cdsp_session_unmap_buf(void *opaque, uint32_t bufHandle) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess || bufHandle == 0U) return -EINVAL;

    IOLockLock(sess->lock);
    if (!sess->bankBound || !sess->guard.isHealthy()) {
        // Quarantined after timeout/poison: refuse to unmap or free!
        IOLockUnlock(sess->lock);
        return -EBUSY;
    }
    SessionBuf *b = sess->findBuf(bufHandle);
    if (!b) {
        IOLockUnlock(sess->lock);
        return -ENOENT;
    }
    if (b->importRefs > 1U) {
        --b->importRefs;
        IOLockUnlock(sess->lock);
        return 0;
    }
    if (b->pinCount != 0U) {
        IOLockUnlock(sess->lock);
        return -EBUSY;
    }

    const int rc = unmapComputeIova(sess->bank.handle, b->iova, b->mappedSize);
    if (rc != 0) {
        sess->guard.smmuPoison = true;
        IOLockUnlock(sess->lock);
        return rc;
    }

    __atomic_sub_fetch(&gMappedBytes, b->mappedSize, __ATOMIC_RELAXED);
    OSSafeReleaseNULL(b->userMap);
    OSSafeReleaseNULL(b->kernMap);
    if (b->mem) {
        b->mem->complete();
        b->mem->release();
    }
    if (b->isIOSurface) {
        releaseSurfaceForTask(sess->surfaceClient, b->surfaceId);
        if (sess->surfaceBufCount > 0U) --sess->surfaceBufCount;
        if (sess->surfaceBufCount == 0U) {
            sess->dropSurfaceClientsLocked();
        }
    }
    *b = {};
    IOLockUnlock(sess->lock);
    return 0;
}

extern "C" int gaokun_cdsp_session_init(void *opaque,
                                        const gaokun_cdsp_session_init_req_t *req,
                                        gaokun_cdsp_session_init_resp_t *resp) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess || !req || !resp) return -EINVAL;
    memset(resp, 0, sizeof(*resp));
    if (req->reserved[0] != 0ULL || req->reserved[1] != 0ULL) return -EINVAL;

    constexpr uint32_t kAllowedAttrs =
        GAOKUN_CDSP_ATTR_DEBUG | GAOKUN_CDSP_ATTR_PTRACE | GAOKUN_CDSP_ATTR_CRC |
        GAOKUN_CDSP_ATTR_UNSIGNED_MODULE | GAOKUN_CDSP_ATTR_ROOT_PD;
    if ((req->attrs & ~kAllowedAttrs) != 0U) return -EINVAL;

    const bool wantRoot = (req->attrs & GAOKUN_CDSP_ATTR_ROOT_PD) != 0U;
    const bool wantUnsigned = (req->attrs & GAOKUN_CDSP_ATTR_UNSIGNED_MODULE) != 0U;
    if (wantRoot && wantUnsigned) return -EINVAL;
    if (wantUnsigned && req->sig_bytes != 0U) return -EINVAL;
    if (wantRoot && (req->shell_buf_handle != 0U || req->shell_bytes != 0U || req->sig_bytes != 0U)) {
        return -EINVAL;
    }
    if (!wantRoot) {
        if (req->shell_bytes == 0U || req->shell_bytes > kFrpcInitFileLenMax ||
            req->shell_buf_handle == 0U) {
            return -EINVAL;
        }
    }

    IOLockLock(sess->fwdLock);
    IOLockLock(sess->lock);
    if (sess->closing || sess->guard.attached || !sess->guard.canReleaseDma()) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->fwdLock);
        return -EBUSY;
    }
    const int brc = sess->ensureBankLocked();
    if (brc != 0) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->fwdLock);
        return brc;
    }

    FrpcMsg msg{};
    FrpcPackedLayout lay{};
    uint32_t targetPd = wantRoot ? kPdRoot : kPdUser;
    SessionBuf *shellBuf = nullptr;
    bool packed = false;

    if (wantRoot) {
        uint8_t cidBuf[4]{};
        writeLe32(cidBuf, static_cast<uint32_t>(sess->clientId));
        FrpcArgSpec spec{};
        spec.inlineIn = cidBuf;
        spec.len = sizeof(cidBuf);
        packed = packInvoke(
            sess->scratchVa + kFrpcFwdOff, sess->scratchDspAddr + kFrpcFwdOff, kFrpcFwdBytes,
            sess->clientId, sess->clientId, true, 0ULL,
            kFrpcHandleInit, frpcScalars(kFrpcRmidAttach, 1U, 0U), &spec, 1U, msg, lay);
    } else {
        shellBuf = sess->findBuf(req->shell_buf_handle);
        if (!shellBuf || req->shell_bytes > shellBuf->mappedSize) {
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->fwdLock);
            return -EINVAL;
        }
        const uint32_t imemBytes = computeUserPdInitMemBytes(req->shell_bytes);
        if (imemBytes == 0U) {
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->fwdLock);
            return -EINVAL;
        }

        // Allocate & map User PD initial memory (2..8 MiB) into this compute CB.
        const bool forceNoCoh = (__atomic_load_n(&gForceNoCoh, __ATOMIC_RELAXED) != 0U);
        IOOptionBits opts = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone);
        if (forceNoCoh) opts |= IOOptionBits(kIOMapWriteCombineCache);
        IOBufferMemoryDescriptor *imem = IOBufferMemoryDescriptor::inTaskWithOptions(
            kernel_task, opts, imemBytes, PAGE_SIZE);
        if (!imem || imem->prepare() != kIOReturnSuccess) {
            OSSafeReleaseNULL(imem);
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->fwdLock);
            return -ENOMEM;
        }
        if (forceNoCoh) {
            IOMemoryMap *imap = imem->createMappingInTask(
                kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            if (!imap || !imap->getVirtualAddress()) {
                OSSafeReleaseNULL(imap);
                imem->complete();
                imem->release();
                IOLockUnlock(sess->lock);
                IOLockUnlock(sess->fwdLock);
                return -ENOMEM;
            }
            memset(reinterpret_cast<void *>(imap->getVirtualAddress()), 0, imemBytes);
            imap->release();
        } else if (void *iva = imem->getBytesNoCopy()) {
            memset(iva, 0, imemBytes);
        }
        __asm__ volatile("dsb sy" ::: "memory");

        uint32_t iova = 0U, mapped = 0U;
        uint64_t dsp = 0ULL;
        bool coh = true;
        const uint32_t imemAlign = computeUserPdInitMemAlign(imemBytes);
        // User PD init_mem hosts executable fastrpc_shell_unsigned_3 & dlopen'd
        // .so code segments -> MUST clear SMMU Stage-1 PXN|UXN (ArmSmmu4KExecute)
        // matching Linux arm64 iommu_dma_alloc(), while data/IOSurface buffers stay NX!
        const int mrc = mapComputeDescriptor(
            sess->bank.handle, imem, 0ULL, imemBytes,
            false, forceNoCoh, imemAlign,
            iova, dsp, mapped, coh, /*executable=*/true);
        if (mrc != 0) {
            if (mrc == -EIO) sess->guard.smmuPoison = true;
            else {
                imem->complete();
                imem->release();
            }
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->fwdLock);
            return mrc;
        }
        sess->initMem = imem;
        sess->initIova = iova;
        sess->initDspAddr = dsp;
        sess->initSize = mapped;
        __atomic_add_fetch(&gMappedBytes, mapped, __ATOMIC_RELAXED);

        // Build FASTRPC_RMID_INIT_CREATE_ATTR (method 7) or INIT_CREATE (method 6),
        // exact 4-inbuf wire format from Linux fastrpc_init_create_process().
        static constexpr char kProcName[] = "gaokun-cdsp";
        const uint32_t procAttrs = req->attrs & ~GAOKUN_CDSP_ATTR_ROOT_PD;
        FrpcInitCreateInbuf inbuf{};
        inbuf.client_id = sess->clientId;
        inbuf.namelen = static_cast<uint32_t>(sizeof(kProcName));
        inbuf.filelen = req->shell_bytes;
        inbuf.pageslen = 1U;
        inbuf.attrs = procAttrs;
        inbuf.siglen = req->sig_bytes;

        FrpcPhyPage initPage{sess->initDspAddr, sess->initSize};
        FrpcArgSpec specs[4]{};
        specs[0].inlineIn = reinterpret_cast<const uint8_t *>(&inbuf);
        specs[0].len = static_cast<uint32_t>(sizeof(inbuf));
        specs[1].inlineIn = reinterpret_cast<const uint8_t *>(kProcName);
        specs[1].len = inbuf.namelen;
        specs[2].external = true;
        specs[2].extHandle = shellBuf->handle;
        specs[2].extOffset = 0U;
        specs[2].extDspAddr = shellBuf->dspAddr;
        specs[2].extMappedLen = shellBuf->mappedSize;
        specs[2].len = req->shell_bytes;
        specs[3].inlineIn = reinterpret_cast<const uint8_t *>(&initPage);
        specs[3].len = static_cast<uint32_t>(sizeof(initPage));

        const uint32_t method = procAttrs ? kFrpcRmidCreateAttr : kFrpcRmidCreate;
        packed = packInvoke(
            sess->scratchVa + kFrpcFwdOff, sess->scratchDspAddr + kFrpcFwdOff, kFrpcFwdBytes,
            sess->clientId, sess->clientId, true, 0ULL,
            kFrpcHandleInit, frpcScalars(method, 4U, 0U), specs, 4U, msg, lay);
        if (packed) ++shellBuf->pinCount;
    }

    if (!packed) {
        if (sess->initMem && sess->guard.canReleaseDma()) {
            if (unmapComputeIova(sess->bank.handle, sess->initIova, sess->initSize) == 0) {
                __atomic_sub_fetch(&gMappedBytes, sess->initSize, __ATOMIC_RELAXED);
                sess->initMem->complete();
                sess->initMem->release();
                sess->initMem = nullptr;
                sess->initIova = 0U;
                sess->initDspAddr = 0ULL;
                sess->initSize = 0U;
            } else {
                sess->guard.smmuPoison = true;
            }
        }
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->fwdLock);
        return -EINVAL;
    }
    if (!sess->scratchCoherent) {
        cleanRangeToPoc(sess->scratchVa + kFrpcFwdOff, lay.msgSize);
    }
    ++sess->inflight;
    IOLockUnlock(sess->lock);

    int32_t dspRv = 0;
    bool timedOut = false;
    const int rpcRc = submitAndWaitRpc(targetPd, msg, kFrpcDefaultTimeoutMs, dspRv, timedOut);

    IOLockLock(sess->lock);
    if (sess->inflight > 0U) --sess->inflight;
    thread_wakeup(reinterpret_cast<event_t>(&sess->inflight));
    if (shellBuf && !timedOut && sess->bankBound && shellBuf->inUse && shellBuf->pinCount > 0U) {
        --shellBuf->pinCount;
    }

    if (timedOut) {
        sess->guard.timedOut = true;
        if (sess->bankBound) {
            CdspBankFault flt{};
            if (readComputeBankFault(sess->bank.handle, flt)) recordBankFault(flt);
        }
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->fwdLock);
        return (rpcRc != 0) ? rpcRc : -ETIMEDOUT;
    }
    if (sess->closing || !sess->bankBound || !sess->scratchVa || !sess->guard.canReleaseDma()) {
        // Concurrent SessionClose/clientClose started while SessionInit was in flight!
        // If DSP created a live PD (rpcRc == 0 && dspRv == 0), flag timedOut so
        // teardownSession quarantines DMA instead of unmapping under the new PD.
        if (rpcRc == 0 && dspRv == 0) sess->guard.timedOut = true;
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->fwdLock);
        return (rpcRc != 0) ? rpcRc : -ECANCELED;
    }
    if (rpcRc != 0) {
        if (sess->initMem && sess->guard.canReleaseDma()) {
            if (unmapComputeIova(sess->bank.handle, sess->initIova, sess->initSize) == 0) {
                __atomic_sub_fetch(&gMappedBytes, sess->initSize, __ATOMIC_RELAXED);
                sess->initMem->complete();
                sess->initMem->release();
                sess->initMem = nullptr;
                sess->initIova = 0U;
                sess->initDspAddr = 0ULL;
                sess->initSize = 0U;
            } else {
                sess->guard.smmuPoison = true;
            }
        }
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->fwdLock);
        return rpcRc;
    }

    resp->client_id = static_cast<uint32_t>(sess->clientId);
    resp->cb_reg = sess->bank.cbReg;
    resp->smmu_cb_idx = sess->bank.bank;
    resp->sid = sess->bank.sid;
    resp->dsp_retval = dspRv;
    resp->flags = (wantUnsigned ? GAOKUN_CDSP_SESSION_FLAG_UNSIGNED : 0U) |
                  (wantRoot ? GAOKUN_CDSP_SESSION_FLAG_ROOT_PD : 0U) |
                  (sess->bank.coherent ? GAOKUN_CDSP_SESSION_FLAG_COHERENT : 0U);

    if (dspRv == 0) {
        sess->pd = targetPd;
        sess->pdUnsigned = wantUnsigned;
        sess->pdRoot = wantRoot;
        sess->guard.attached = true;
        sess->guard.released = false;
        sess->releaseAttempted = false;
        __atomic_store_n(&sess->listenerStop, false, __ATOMIC_RELEASE);
        __atomic_store_n(&gLastPdUnsigned, wantUnsigned ? 1U : 0U, __ATOMIC_RELAXED);
    } else if (sess->initMem && sess->guard.canReleaseDma()) {
        // Synchronous DSP rejection (not timed out): reclaim init_mem immediately.
        if (unmapComputeIova(sess->bank.handle, sess->initIova, sess->initSize) == 0) {
            __atomic_sub_fetch(&gMappedBytes, sess->initSize, __ATOMIC_RELAXED);
            sess->initMem->complete();
            sess->initMem->release();
            sess->initMem = nullptr;
            sess->initIova = 0U;
            sess->initDspAddr = 0ULL;
            sess->initSize = 0U;
        } else {
            sess->guard.smmuPoison = true;
        }
    }

    IOLockUnlock(sess->lock);
    IOLockUnlock(sess->fwdLock);
    return 0;
}

extern "C" int gaokun_cdsp_session_teardown(void *opaque) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess) return -EINVAL;
    sess->teardownSession(false);
    IOLockLock(sess->lock);
    const bool safe = sess->lastTeardownSafe;
    const int32_t relRv = sess->lastReleaseRv;
    IOLockUnlock(sess->lock);
    if (safe) return 0;
    return (relRv == -ETIMEDOUT) ? -ETIMEDOUT : -EIO;
}

extern "C" int gaokun_cdsp_session_invoke(void *opaque,
                                          const gaokun_cdsp_invoke_req_t *req,
                                          gaokun_cdsp_invoke_resp_t *resp) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess || !req || !resp) return -EINVAL;
    memset(resp, 0, sizeof(*resp));

    const uint32_t nIn = scInBufs(req->sc);
    const uint32_t nOut = scOutBufs(req->sc);
    const uint32_t nTotal = scTotalArgs(req->sc);
    if (nTotal > GAOKUN_CDSP_MAX_INVOKE_ARGS || req->n_args != nTotal) return -EINVAL;
    // Block userspace from invoking kernel-only INIT handle (1) directly.
    if (req->handle == kFrpcHandleInit) return -EPERM;

    const uint64_t t0 = monotonicUs();
    IOLockLock(sess->fwdLock);

    // Stage inline input payloads from userland BEFORE taking sess->lock.
    uint8_t *inlineStage = nullptr;
    uint32_t inlineOffs[GAOKUN_CDSP_MAX_INVOKE_ARGS]{};
    uint32_t inlineTotal = 0U;
    for (uint32_t i = 0U; i < nIn; ++i) {
        if (req->args[i].buf_handle == 0U && req->args[i].length > 0ULL) {
            if (req->args[i].length > kFrpcFwdBytes ||
                req->args[i].length > kFrpcFwdBytes - inlineTotal) {
                IOLockUnlock(sess->fwdLock);
                return -E2BIG;
            }
            inlineOffs[i] = inlineTotal;
            inlineTotal += static_cast<uint32_t>(req->args[i].length);
        }
    }
    if (inlineTotal > 0U) {
        inlineStage = static_cast<uint8_t *>(IOMallocData(inlineTotal));
        if (!inlineStage) {
            IOLockUnlock(sess->fwdLock);
            return -ENOMEM;
        }
        for (uint32_t i = 0U; i < nIn; ++i) {
            if (req->args[i].buf_handle == 0U && req->args[i].length > 0ULL) {
                if (req->args[i].ptr == 0ULL ||
                    copyin(req->args[i].ptr, inlineStage + inlineOffs[i],
                           static_cast<size_t>(req->args[i].length)) != 0) {
                    IOFreeData(inlineStage, inlineTotal);
                    IOLockUnlock(sess->fwdLock);
                    return -EFAULT;
                }
            }
        }
    }

    IOLockLock(sess->lock);
    if (sess->closing || !sess->bankBound || !sess->guard.attached ||
        !sess->guard.isHealthy()) {
        IOLockUnlock(sess->lock);
        if (inlineStage) IOFreeData(inlineStage, inlineTotal);
        IOLockUnlock(sess->fwdLock);
        return -EIO;
    }

    FrpcArgSpec specs[GAOKUN_CDSP_MAX_INVOKE_ARGS]{};
    SessionBuf *pinned[GAOKUN_CDSP_MAX_INVOKE_ARGS]{};
    uint32_t nPinned = 0U;
    int err = 0;

    for (uint32_t i = 0U; i < nTotal; ++i) {
        const auto &a = req->args[i];
        if (a.length > kFrpcMaxBufBytes) {
            err = -EINVAL;
            break;
        }
        specs[i].len = static_cast<uint32_t>(a.length);
        if (a.buf_handle != 0U) {
            SessionBuf *b = sess->findBuf(a.buf_handle);
            if (!b || a.offset > b->mappedSize ||
                a.length > static_cast<uint64_t>(b->mappedSize - a.offset)) {
                err = -EINVAL;
                break;
            }
            // Enforce RO protection on output buffer & output DMA handle args!
            const uint32_t nInHdl = scInHandles(req->sc);
            if (((i >= nIn && i < nIn + nOut) || (i >= nIn + nOut + nInHdl)) && b->readOnly) {
                err = -EACCES;
                break;
            }
            specs[i].external = true;
            specs[i].extHandle = b->handle;
            specs[i].extOffset = a.offset;
            specs[i].extDspAddr = b->dspAddr;
            specs[i].extMappedLen = b->mappedSize;
            ++b->pinCount;
            pinned[nPinned++] = b;
        } else {
            if (i >= nIn + nOut) {
                // DMA handle args MUST reference a valid mapped buf_handle.
                err = -EINVAL;
                break;
            }
            if (i < nIn && a.length > 0ULL) {
                specs[i].inlineIn = inlineStage + inlineOffs[i];
            } else if (i >= nIn && a.length > 0ULL && a.ptr == 0ULL) {
                err = -EFAULT;
                break;
            }
        }
    }

    FrpcMsg msg{};
    FrpcPackedLayout lay{};
    if (err == 0) {
        if (!packInvoke(sess->scratchVa + kFrpcFwdOff, sess->scratchDspAddr + kFrpcFwdOff,
                        kFrpcFwdBytes, sess->clientId, sess->clientId, false, 0ULL,
                        req->handle, req->sc, specs, nTotal, msg, lay)) {
            err = -EINVAL;
        }
    }

    if (err != 0) {
        for (uint32_t k = 0U; k < nPinned; ++k) {
            if (pinned[k]->pinCount > 0U) --pinned[k]->pinCount;
        }
        IOLockUnlock(sess->lock);
        if (inlineStage) IOFreeData(inlineStage, inlineTotal);
        IOLockUnlock(sess->fwdLock);
        return err;
    }

    if (!sess->scratchCoherent) {
        cleanRangeToPoc(sess->scratchVa + kFrpcFwdOff, lay.msgSize);
    }
    const uint32_t curPd = sess->pd;
    ++sess->inflight;
    IOLockUnlock(sess->lock);
    if (inlineStage) {
        IOFreeData(inlineStage, inlineTotal);
        inlineStage = nullptr;
    }

    int32_t dspRv = 0;
    bool timedOut = false;
    const int rpcRc = submitAndWaitRpc(curPd, msg, req->timeout_ms, dspRv, timedOut);

    __atomic_add_fetch(&gInvokeCount, 1ULL, __ATOMIC_RELAXED);
    if (rpcRc != 0 || dspRv != 0) {
        __atomic_add_fetch(&gInvokeErrCount, 1ULL, __ATOMIC_RELAXED);
    }

    // Copy inline output arguments to a temporary buffer before unlocking sess->lock,
    // then copyout to userland with no locks held.
    uint8_t *outStage = nullptr;
    uint32_t outStageOffs[GAOKUN_CDSP_MAX_INVOKE_ARGS]{};
    uint32_t outStageTotal = 0U;

    IOLockLock(sess->lock);
    if (sess->inflight > 0U) --sess->inflight;
    thread_wakeup(reinterpret_cast<event_t>(&sess->inflight));
    int effectiveRc = rpcRc;
    if (timedOut) {
        sess->guard.timedOut = true;
        if (sess->bankBound) {
            CdspBankFault flt{};
            if (readComputeBankFault(sess->bank.handle, flt)) recordBankFault(flt);
        }
        // Leave pinned buffers pinned & session quarantined until reboot!
    } else if (!sess->bankBound || !sess->scratchVa || sess->closing) {
        // Concurrent SessionClose/clientClose tore down or quarantined the bank while
        // this Invoke was in flight: never dereference scratchVa or touch detached bufs!
        if (sess->bankBound) {
            for (uint32_t k = 0U; k < nPinned; ++k) {
                if (pinned[k]->inUse && pinned[k]->pinCount > 0U) --pinned[k]->pinCount;
            }
        }
        if (effectiveRc == 0) effectiveRc = -ECANCELED;
    } else {
        for (uint32_t k = 0U; k < nPinned; ++k) {
            if (pinned[k]->inUse && pinned[k]->pinCount > 0U) --pinned[k]->pinCount;
        }
        if (rpcRc == 0) {
            for (uint32_t oi = 0U; oi < nOut; ++oi) {
                if (!lay.outExternal[oi] && lay.outLen[oi] > 0U) {
                    outStageOffs[oi] = outStageTotal;
                    outStageTotal += lay.outLen[oi];
                }
            }
            if (outStageTotal > 0U) {
                outStage = static_cast<uint8_t *>(IOMallocData(outStageTotal));
                if (outStage) {
                    for (uint32_t oi = 0U; oi < nOut; ++oi) {
                        if (!lay.outExternal[oi] && lay.outLen[oi] > 0U) {
                            const uint8_t *src = sess->scratchVa + kFrpcFwdOff + lay.outOff[oi];
                            if (!sess->scratchCoherent) {
                                cleanRangeToPoc(src, lay.outLen[oi]);
                            }
                            memcpy(outStage + outStageOffs[oi], src, lay.outLen[oi]);
                        }
                    }
                }
            }
        }
    }
    const bool quar = !sess->guard.isHealthy();
    IOLockUnlock(sess->lock);

    int copyErr = 0;
    if (outStageTotal > 0U) {
        if (!outStage) {
            copyErr = -ENOMEM;
        } else {
            for (uint32_t oi = 0U; oi < nOut; ++oi) {
                if (!lay.outExternal[oi] && lay.outLen[oi] > 0U) {
                    if (copyout(outStage + outStageOffs[oi], req->args[nIn + oi].ptr,
                                lay.outLen[oi]) != 0) {
                        copyErr = -EFAULT;
                        break;
                    }
                }
            }
            IOFreeData(outStage, outStageTotal);
        }
    }

    resp->dsp_retval = dspRv;
    resp->flags = ((effectiveRc == -ETIMEDOUT) ? GAOKUN_CDSP_INVOKE_FLAG_TIMEOUT : 0U) |
                  (quar ? GAOKUN_CDSP_INVOKE_FLAG_QUARANT : 0U);
    resp->elapsed_us = monotonicUs() - t0;

    IOLockUnlock(sess->fwdLock);
    if (effectiveRc != 0) return effectiveRc;
    return copyErr;
}

extern "C" int gaokun_cdsp_session_listener_next(void *opaque,
                                                 const gaokun_cdsp_listener_req_t *req,
                                                 gaokun_cdsp_listener_resp_t *resp) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess || !req || !resp) return -EINVAL;
    memset(resp, 0, sizeof(*resp));

    if ((req->flags & ~(GAOKUN_CDSP_LISTENER_FLAG_INIT2 | GAOKUN_CDSP_LISTENER_FLAG_CLOSE)) != 0U) {
        return -EINVAL;
    }
    if ((req->flags & GAOKUN_CDSP_LISTENER_FLAG_CLOSE) != 0U) {
        // Wake any parked ListenerNext(0) waiter immediately WITHOUT blocking on lstLock.
        __atomic_store_n(&sess->listenerStop, true, __ATOMIC_RELEASE);
        sess->wakeParkedListener();

        // If caller carries a final pending reverse-RPC reply (prev_ctx != 0),
        // flush it to DSP via next2 so the DSP caller does not wedge before SessionClose.
        if (req->prev_ctx != 0U) {
            if (req->in_buf_cap > kFrpcMaxListenerCap ||
                (req->out_buf_len > 0U && req->out_buf_handle == 0U)) {
                return -EINVAL;
            }
            IOLockLock(sess->lstLock);
            IOLockLock(sess->lock);
            if (!sess->closing && sess->bankBound && sess->guard.attached &&
                sess->guard.isHealthy() && sess->listenerSlotId == 0U) {
                SessionBuf *inBuf = req->in_buf_handle ? sess->findBuf(req->in_buf_handle) : nullptr;
                SessionBuf *outBuf = req->out_buf_len ? sess->findBuf(req->out_buf_handle) : nullptr;
                const bool inOk = (!req->in_buf_handle) ||
                                  (inBuf && !inBuf->readOnly && req->in_buf_cap <= inBuf->mappedSize);
                const bool outOk = (req->out_buf_len == 0U) ||
                                   (outBuf && req->out_buf_len <= outBuf->mappedSize);
                if (inOk && outOk) {
                    const uint32_t inCap = inBuf ? req->in_buf_cap : 0U;
                    uint8_t primIn[16]{};
                    writeLe32(primIn + 0U, req->prev_ctx);
                    writeLe32(primIn + 4U, req->prev_result);
                    writeLe32(primIn + 8U, req->out_buf_len);
                    writeLe32(primIn + 12U, inCap);

                    FrpcArgSpec specs[4]{};
                    specs[0].inlineIn = primIn;
                    specs[0].len = sizeof(primIn);
                    if (outBuf) {
                        specs[1].external = true;
                        specs[1].extHandle = outBuf->handle;
                        specs[1].extOffset = 0U;
                        specs[1].extDspAddr = outBuf->dspAddr;
                        specs[1].extMappedLen = outBuf->mappedSize;
                        specs[1].len = req->out_buf_len;
                    }
                    specs[2].len = 16U;
                    if (inBuf && inCap > 0U) {
                        specs[3].external = true;
                        specs[3].extHandle = inBuf->handle;
                        specs[3].extOffset = 0U;
                        specs[3].extDspAddr = inBuf->dspAddr;
                        specs[3].extMappedLen = inBuf->mappedSize;
                        specs[3].len = inCap;
                    }
                    FrpcMsg msg{};
                    FrpcPackedLayout lay{};
                    if (packInvoke(sess->scratchVa + kFrpcLstOff,
                                   sess->scratchDspAddr + kFrpcLstOff,
                                   kFrpcLstBytes, sess->clientId, sess->listenerTid(), false, 0ULL,
                                   kFrpcHandleListener, frpcScalars(kFrpcMidNext2, 2U, 2U),
                                   specs, 4U, msg, lay)) {
                        if (!sess->scratchCoherent) {
                            cleanRangeToPoc(sess->scratchVa + kFrpcLstOff, lay.msgSize);
                        }
                        uint32_t slotId = 0U;
                        uint64_t slotCtx = 0ULL;
                        const uint32_t curPd = sess->pd;
                        if (enqueueRpcSlot(curPd, msg, slotId, slotCtx) == 0) {
                            sess->listenerSlotId = slotId;
                            sess->listenerSlotCtx = slotCtx;
                            sess->listenerInBuf = inBuf;
                            sess->listenerOutBuf = outBuf;
                            sess->listenerInCap = inCap;
                            sess->listenerLay = lay;
                            if (inBuf) ++inBuf->pinCount;
                            if (outBuf) ++outBuf->pinCount;
                            ++sess->inflight;
                            IOLockUnlock(sess->lock);

                            // Brief drain window so cdspWorker pushes the reply to SMEM GLINK
                            // before FLAG_CLOSE returns; keep slot parked until SessionClose.
                            int32_t flushRv = 0;
                            bool flushInFlight = false;
                            const int wrc = waitRpcSlot(slotId, slotCtx, 20U, false, false,
                                                        &sess->closing, nullptr,
                                                        flushRv, flushInFlight);
                            IOLockLock(sess->lock);
                            if (sess->inflight > 0U) --sess->inflight;
                            thread_wakeup(reinterpret_cast<event_t>(&sess->inflight));
                            if (wrc == 0) {
                                if (sess->bankBound) {
                                    if (sess->listenerInBuf && sess->listenerInBuf->inUse &&
                                        sess->listenerInBuf->pinCount > 0U) {
                                        --sess->listenerInBuf->pinCount;
                                    }
                                    if (sess->listenerOutBuf && sess->listenerOutBuf->inUse &&
                                        sess->listenerOutBuf->pinCount > 0U) {
                                        --sess->listenerOutBuf->pinCount;
                                    }
                                }
                                sess->listenerSlotId = 0U;
                                sess->listenerSlotCtx = 0ULL;
                                sess->listenerInBuf = nullptr;
                                sess->listenerOutBuf = nullptr;
                                sess->listenerInCap = 0U;
                            } else if (flushInFlight) {
                                sess->guard.timedOut = true;
                                sess->listenerSlotId = 0U;
                                sess->listenerSlotCtx = 0ULL;
                            }
                        }
                    }
                }
            }
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
        }
        resp->status = GAOKUN_CDSP_LISTENER_CLOSED;
        return 0;
    }
    if (__atomic_load_n(&sess->listenerStop, __ATOMIC_ACQUIRE)) {
        resp->status = GAOKUN_CDSP_LISTENER_CLOSED;
        return 0;
    }
    if (req->in_buf_handle == 0U || req->in_buf_cap == 0U ||
        req->in_buf_cap > kFrpcMaxListenerCap) {
        return -EINVAL;
    }
    if (req->out_buf_len > 0U && req->out_buf_handle == 0U) return -EINVAL;

    IOLockLock(sess->lstLock);

    // Helper for small control invokes on Window 1 (adsp_default_listener open/register/init2).
    auto runLstCtrl = [&](uint32_t handle, uint32_t sc,
                          const FrpcArgSpec *specs, uint32_t nSpecs,
                          uint32_t *outFirstWord, int32_t &dspRv) -> int {
        IOLockLock(sess->lock);
        if (sess->closing || !sess->bankBound || !sess->guard.attached ||
            !sess->guard.isHealthy()) {
            IOLockUnlock(sess->lock);
            return -EIO;
        }
        FrpcMsg msg{};
        FrpcPackedLayout lay{};
        if (!packInvoke(sess->scratchVa + kFrpcLstOff, sess->scratchDspAddr + kFrpcLstOff,
                        kFrpcLstBytes, sess->clientId, sess->listenerTid(), false, 0ULL,
                        handle, sc, specs, nSpecs, msg, lay)) {
            IOLockUnlock(sess->lock);
            return -EINVAL;
        }
        if (!sess->scratchCoherent) {
            cleanRangeToPoc(sess->scratchVa + kFrpcLstOff, lay.msgSize);
        }
        const uint32_t curPd = sess->pd;
        ++sess->inflight;
        IOLockUnlock(sess->lock);

        bool timedOut = false;
        const int rc = submitAndWaitRpc(curPd, msg, req->timeout_ms, dspRv, timedOut);

        IOLockLock(sess->lock);
        if (sess->inflight > 0U) --sess->inflight;
        thread_wakeup(reinterpret_cast<event_t>(&sess->inflight));
        if (timedOut) {
            sess->guard.timedOut = true;
            if (sess->bankBound) {
                CdspBankFault flt{};
                if (readComputeBankFault(sess->bank.handle, flt)) recordBankFault(flt);
            }
            IOLockUnlock(sess->lock);
            return (rc != 0) ? rc : -ETIMEDOUT;
        }
        if (!sess->bankBound || !sess->scratchVa || sess->closing) {
            IOLockUnlock(sess->lock);
            return (rc != 0) ? rc : -ECANCELED;
        }
        if (rc == 0 && outFirstWord && lay.outLen[0] >= 4U) {
            const uint8_t *p = sess->scratchVa + kFrpcLstOff + lay.outOff[0];
            if (!sess->scratchCoherent) cleanRangeToPoc(p, 4U);
            *outFirstWord = readLe32(p);
        }
        IOLockUnlock(sess->lock);
        return rc;
    };

    // Optional one-shot INIT2 bootstrap: open & register adsp_default_listener + listener_init2.
    if ((req->flags & GAOKUN_CDSP_LISTENER_FLAG_INIT2) != 0U && !sess->listenerInit) {
        static constexpr char kDefName[] = "adsp_default_listener";
        uint8_t primIn[8]{};
        writeLe32(primIn + 0U, static_cast<uint32_t>(sizeof(kDefName)));
        writeLe32(primIn + 4U, 256U);
        FrpcArgSpec openSpecs[4]{};
        openSpecs[0].inlineIn = primIn;
        openSpecs[0].len = sizeof(primIn);
        openSpecs[1].inlineIn = reinterpret_cast<const uint8_t *>(kDefName);
        openSpecs[1].len = static_cast<uint32_t>(sizeof(kDefName));
        openSpecs[2].len = 8U;
        openSpecs[3].len = 256U;
        uint32_t defHdl = 0U;
        int32_t rv = 0;
        int rc = runLstCtrl(kFrpcHandleRemCtl, frpcScalars(0U, 2U, 2U), openSpecs, 4U, &defHdl, rv);
        if (rc != 0 || rv != 0 || defHdl == 0U) {
            resp->status = (rc == -ETIMEDOUT) ? GAOKUN_CDSP_LISTENER_TIMEOUT : GAOKUN_CDSP_LISTENER_ERR;
            IOLockUnlock(sess->lstLock);
            return rc ? rc : -EIO;
        }
        rc = runLstCtrl(defHdl, frpcScalars(0U, 0U, 0U), nullptr, 0U, nullptr, rv);
        if (rc != 0 || rv != 0) {
            resp->status = (rc == -ETIMEDOUT) ? GAOKUN_CDSP_LISTENER_TIMEOUT : GAOKUN_CDSP_LISTENER_ERR;
            IOLockUnlock(sess->lstLock);
            return rc ? rc : -EIO;
        }
        rc = runLstCtrl(kFrpcHandleListener, frpcScalars(kFrpcMidInit2, 0U, 0U), nullptr, 0U, nullptr, rv);
        if (rc != 0 || rv != 0) {
            resp->status = (rc == -ETIMEDOUT) ? GAOKUN_CDSP_LISTENER_TIMEOUT : GAOKUN_CDSP_LISTENER_ERR;
            IOLockUnlock(sess->lstLock);
            return rc ? rc : -EIO;
        }
        sess->listenerDefHdl = defHdl;
        sess->listenerInit = true;
    }

    // Issue or resume listener_next2 (handle=3, method=4, 2-in, 2-out) using
    // userland's pre-allocated zero-copy out_buf_handle & in_buf_handle!
    IOLockLock(sess->lock);
    if (sess->closing || !sess->bankBound || !sess->guard.attached ||
        !sess->guard.isHealthy()) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        resp->status = GAOKUN_CDSP_LISTENER_CLOSED;
        return -EIO;
    }
    if (__atomic_load_n(&sess->listenerStop, __ATOMIC_ACQUIRE)) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        resp->status = GAOKUN_CDSP_LISTENER_CLOSED;
        return 0;
    }

    uint32_t slotId = 0U;
    uint64_t slotCtx = 0ULL;
    FrpcPackedLayout lay{};
    uint32_t inCap = req->in_buf_cap;

    if (sess->listenerSlotId != 0U) {
        // Resume waiting on an already-parked next2 (after a prior finite timeout).
        if (req->prev_ctx != 0U || req->out_buf_len != 0U ||
            !sess->listenerInBuf || sess->listenerInBuf->handle != req->in_buf_handle) {
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return -EBUSY;
        }
        slotId = sess->listenerSlotId;
        slotCtx = sess->listenerSlotCtx;
        lay = sess->listenerLay;
        inCap = sess->listenerInCap;
    } else {
        SessionBuf *inBuf = sess->findBuf(req->in_buf_handle);
        if (!inBuf || inBuf->readOnly || req->in_buf_cap > inBuf->mappedSize) {
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return -EINVAL;
        }
        SessionBuf *outBuf = nullptr;
        if (req->out_buf_len > 0U) {
            outBuf = sess->findBuf(req->out_buf_handle);
            if (!outBuf || req->out_buf_len > outBuf->mappedSize) {
                IOLockUnlock(sess->lock);
                IOLockUnlock(sess->lstLock);
                return -EINVAL;
            }
        }

        uint8_t primIn[16]{};
        writeLe32(primIn + 0U, req->prev_ctx);
        writeLe32(primIn + 4U, req->prev_ctx ? req->prev_result : 0xFFFFFFFFU);
        writeLe32(primIn + 8U, req->out_buf_len);
        writeLe32(primIn + 12U, req->in_buf_cap);

        FrpcArgSpec specs[4]{};
        specs[0].inlineIn = primIn;
        specs[0].len = sizeof(primIn);
        if (outBuf) {
            specs[1].external = true;
            specs[1].extHandle = outBuf->handle;
            specs[1].extOffset = 0U;
            specs[1].extDspAddr = outBuf->dspAddr;
            specs[1].extMappedLen = outBuf->mappedSize;
            specs[1].len = req->out_buf_len;
        }
        specs[2].len = 16U; // inline primOut: {ctx, handle, sc, in_buf_len}
        specs[3].external = true;
        specs[3].extHandle = inBuf->handle;
        specs[3].extOffset = 0U;
        specs[3].extDspAddr = inBuf->dspAddr;
        specs[3].extMappedLen = inBuf->mappedSize;
        specs[3].len = req->in_buf_cap;

        FrpcMsg msg{};
        if (!packInvoke(sess->scratchVa + kFrpcLstOff, sess->scratchDspAddr + kFrpcLstOff,
                        kFrpcLstBytes, sess->clientId, sess->listenerTid(), false, 0ULL,
                        kFrpcHandleListener, frpcScalars(kFrpcMidNext2, 2U, 2U),
                        specs, 4U, msg, lay)) {
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return -EINVAL;
        }

        if (!sess->scratchCoherent) {
            cleanRangeToPoc(sess->scratchVa + kFrpcLstOff, lay.msgSize);
        }
        const int eqRc = enqueueRpcSlot(sess->pd, msg, slotId, slotCtx);
        if (eqRc != 0) {
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return eqRc;
        }
        sess->listenerSlotId = slotId;
        sess->listenerSlotCtx = slotCtx;
        sess->listenerInBuf = inBuf;
        sess->listenerOutBuf = outBuf;
        sess->listenerInCap = req->in_buf_cap;
        sess->listenerLay = lay;
        ++inBuf->pinCount;
        if (outBuf) ++outBuf->pinCount;
    }

    ++sess->inflight;
    IOLockUnlock(sess->lock);

    int32_t dspRv = 0;
    bool linkFailed = false;
    // timeout_ms == 0 blocks until reverse-RPC or SessionClose/FLAG_CLOSE.
    // Finite timeout_ms > 0 parks the slot cleanly (no duplicate TX, no quarantine).
    const bool infiniteWait = (req->timeout_ms == 0U);
    const int rpcRc = waitRpcSlot(slotId, slotCtx, req->timeout_ms, infiniteWait,
                                  /*releaseOnEarlyExit=*/false,
                                  &sess->closing, &sess->listenerStop,
                                  dspRv, linkFailed);

    IOLockLock(sess->lock);
    if (sess->inflight > 0U) --sess->inflight;
    thread_wakeup(reinterpret_cast<event_t>(&sess->inflight));

    int retRc = 0;
    if (rpcRc == 0) {
        if (sess->bankBound) {
            if (sess->listenerInBuf && sess->listenerInBuf->inUse &&
                sess->listenerInBuf->pinCount > 0U) {
                --sess->listenerInBuf->pinCount;
            }
            if (sess->listenerOutBuf && sess->listenerOutBuf->inUse &&
                sess->listenerOutBuf->pinCount > 0U) {
                --sess->listenerOutBuf->pinCount;
            }
        }
        sess->listenerSlotId = 0U;
        sess->listenerSlotCtx = 0ULL;
        sess->listenerInBuf = nullptr;
        sess->listenerOutBuf = nullptr;
        sess->listenerInCap = 0U;
        if (!sess->bankBound || !sess->scratchVa || sess->closing) {
            resp->status = GAOKUN_CDSP_LISTENER_CLOSED;
        } else if (dspRv != 0 || lay.outLen[0] < 16U) {
            resp->status = GAOKUN_CDSP_LISTENER_ERR;
        } else {
            const uint8_t *out0 = sess->scratchVa + kFrpcLstOff + lay.outOff[0];
            if (!sess->scratchCoherent) cleanRangeToPoc(out0, 16U);
            resp->ctx = readLe32(out0 + 0U);
            resp->handle = readLe32(out0 + 4U);
            resp->sc = readLe32(out0 + 8U);
            resp->in_buf_len = readLe32(out0 + 12U);
            if (resp->in_buf_len > inCap) resp->in_buf_len = inCap;
            resp->status = GAOKUN_CDSP_LISTENER_OK;
        }
    } else if (rpcRc == -ETIMEDOUT) {
        // Keep listenerSlotId + pinned buffers parked cleanly for next poll or SessionClose!
        resp->status = GAOKUN_CDSP_LISTENER_TIMEOUT;
        retRc = 0;
    } else if (rpcRc == -ECANCELED || rpcRc == -EINTR) {
        // Keep listenerSlotId + pinned buffers parked until SessionClose confirms INIT_RELEASE == 0!
        resp->status = GAOKUN_CDSP_LISTENER_CLOSED;
        retRc = 0;
    } else {
        // Link broke while next2 was in flight -> PR #135 quarantine!
        if (linkFailed) {
            sess->guard.timedOut = true;
            if (sess->bankBound) {
                CdspBankFault flt{};
                if (readComputeBankFault(sess->bank.handle, flt)) recordBankFault(flt);
            }
        }
        sess->listenerSlotId = 0U;
        sess->listenerSlotCtx = 0ULL;
        resp->status = GAOKUN_CDSP_LISTENER_CLOSED;
        retRc = rpcRc;
    }
    IOLockUnlock(sess->lock);
    IOLockUnlock(sess->lstLock);
    return retRc;
}

extern "C" int gaokun_cdsp_session_req_mmap(void *opaque,
                                            const gaokun_cdsp_req_mmap_req_t *req,
                                            gaokun_cdsp_req_mmap_resp_t *resp) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess || !req || !resp) return -EINVAL;
    memset(resp, 0, sizeof(*resp));
    if (req->flags != GAOKUN_CDSP_MMAP_ADD_PAGES || req->reserved != 0U ||
        req->vaddrin != 0ULL || req->size == 0ULL || req->size > kFrpcMaxMmapBytes) {
        return -EINVAL;
    }

    const uint32_t rawBytes = static_cast<uint32_t>(req->size);
    const uint32_t dspMapSize = frpcAlignUp(rawBytes, kFrpcPageSize);
    uint32_t alignedSize = 0U;
    if (dspMapSize < rawBytes || dspMapSize > kFrpcMaxMmapBytes ||
        !IovaAllocator<256U>::alignUp16K(rawBytes, alignedSize) ||
        alignedSize < dspMapSize) {
        return -EINVAL;
    }
    const uint32_t mmapAlign = computeMmapAlign(alignedSize);
    const bool forceNoCoh = (__atomic_load_n(&gForceNoCoh, __ATOMIC_RELAXED) != 0U);

    // Runs on Window 1 (sess->lstLock, tid = listenerTid()) so apps_mem
    // reverse-RPCs NEVER deadlock against an in-flight forward Invoke on Window 0.
    IOLockLock(sess->lstLock);
    IOLockLock(sess->lock);
    if (sess->closing || !sess->bankBound || !sess->guard.attached ||
        !sess->guard.isHealthy()) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -EIO;
    }
    if (sess->listenerSlotId != 0U) {
        // Window 1 is currently owned by a parked ListenerNext call!
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -EBUSY;
    }
    if (sess->mmapTotalBytes > kFrpcMaxMmapTotal ||
        alignedSize > kFrpcMaxMmapTotal - sess->mmapTotalBytes) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -ENOSPC;
    }
    MmapBuf *slot = sess->allocMmapSlot();
    if (!slot) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -ENOSPC;
    }

    IOOptionBits opts = IOOptionBits(kIODirectionInOut) | IOOptionBits(kIOMemoryMapperNone);
    if (forceNoCoh) opts |= IOOptionBits(kIOMapWriteCombineCache);
    IOBufferMemoryDescriptor *mem = IOBufferMemoryDescriptor::inTaskWithOptions(
        kernel_task, opts, alignedSize, PAGE_SIZE);
    if (!mem || mem->prepare() != kIOReturnSuccess) {
        OSSafeReleaseNULL(mem);
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -ENOMEM;
    }
    if (forceNoCoh) {
        IOMemoryMap *kmap = mem->createMappingInTask(
            kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
        if (!kmap || !kmap->getVirtualAddress()) {
            OSSafeReleaseNULL(kmap);
            mem->complete();
            mem->release();
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return -ENOMEM;
        }
        memset(reinterpret_cast<void *>(kmap->getVirtualAddress()), 0, alignedSize);
        kmap->release();
    } else {
        void *kva = mem->getBytesNoCopy();
        if (!kva) {
            mem->complete();
            mem->release();
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return -ENOMEM;
        }
        memset(kva, 0, alignedSize);
    }
    __asm__ volatile("dsb sy" ::: "memory");

    // Hexagon dlw loads .so .text pages into ADSP_MMAP_ADD_PAGES -> MUST clear
    // SMMU Stage-1 PXN|UXN (ArmSmmu4KExecute) just like User PD init_mem!
    uint32_t iova = 0U, mapped = 0U;
    uint64_t dsp = 0ULL;
    bool coh = true;
    const int mrc = mapComputeDescriptor(
        sess->bank.handle, mem, 0ULL, alignedSize,
        false, forceNoCoh, mmapAlign,
        iova, dsp, mapped, coh, /*executable=*/true);
    if (mrc != 0) {
        if (mrc == -EIO) {
            sess->guard.smmuPoison = true;
            // Keep DMA descriptor wired until reboot on SMMU poison!
        } else {
            mem->complete();
            mem->release();
        }
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return mrc;
    }

    // Build FASTRPC_RMID_INIT_MMAP (method 4, 2-in 1-out) wire payload matching
    // Linux gaokun3-linux/drivers/misc/fastrpc.c:2282-2301 (num = sizeof(FrpcPhyPage) == 16).
    FrpcMmapReqMsg reqMsg{};
    reqMsg.client_id = sess->clientId;
    reqMsg.flags = req->flags;
    reqMsg.vaddr = 0ULL;
    reqMsg.num = static_cast<int32_t>(sizeof(FrpcPhyPage));
    reqMsg.pad0 = 0U;

    FrpcPhyPage phyPage{dsp, dspMapSize};
    FrpcArgSpec specs[3]{};
    specs[0].inlineIn = reinterpret_cast<const uint8_t *>(&reqMsg);
    specs[0].len = static_cast<uint32_t>(sizeof(reqMsg));
    specs[1].inlineIn = reinterpret_cast<const uint8_t *>(&phyPage);
    specs[1].len = static_cast<uint32_t>(sizeof(phyPage));
    specs[2].len = static_cast<uint32_t>(sizeof(FrpcMmapRspMsg));

    FrpcMsg msg{};
    FrpcPackedLayout lay{};
    if (!packInvoke(sess->scratchVa + kFrpcLstOff, sess->scratchDspAddr + kFrpcLstOff,
                    kFrpcLstBytes, sess->clientId, sess->listenerTid(), true, 0ULL,
                    kFrpcHandleInit, frpcScalars(kFrpcRmidMmap, 2U, 1U),
                    specs, 3U, msg, lay)) {
        if (unmapComputeIova(sess->bank.handle, iova, mapped) != 0) {
            sess->guard.smmuPoison = true;
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return -EIO;
        }
        mem->complete();
        mem->release();
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -EINVAL;
    }

    // Track DMA in sess->mmaps[] BEFORE unlocking so teardownSession() can
    // cleanly reclaim or quarantine it if SessionClose races this RPC!
    *slot = {};
    slot->inUse = true;
    slot->unmapping = true; // invisible to ReqMunmap until DSP returns vaddrout
    slot->reqSize = req->size;
    slot->dspMapSize = dspMapSize;
    slot->iova = iova;
    slot->mappedSize = mapped;
    slot->dspAddr = dsp;
    slot->mem = mem;
    sess->mmapTotalBytes += mapped;
    __atomic_add_fetch(&gMappedBytes, mapped, __ATOMIC_RELAXED);

    if (!sess->scratchCoherent) {
        cleanRangeToPoc(sess->scratchVa + kFrpcLstOff, lay.msgSize);
    }
    const uint32_t curPd = sess->pd;
    ++sess->inflight;
    IOLockUnlock(sess->lock);

    int32_t dspRv = 0;
    bool timedOut = false;
    const int rpcRc = submitAndWaitRpc(curPd, msg, kFrpcDefaultTimeoutMs, dspRv, timedOut);

    IOLockLock(sess->lock);
    if (sess->inflight > 0U) --sess->inflight;
    thread_wakeup(reinterpret_cast<event_t>(&sess->inflight));

    if (timedOut) {
        sess->guard.timedOut = true;
        if (sess->bankBound) {
            CdspBankFault flt{};
            if (readComputeBankFault(sess->bank.handle, flt)) recordBankFault(flt);
        }
        // PR #135: leave slot tracked & DMA wired until reboot!
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return (rpcRc != 0) ? rpcRc : -ETIMEDOUT;
    }
    if (sess->closing || !sess->bankBound || !sess->scratchVa || !sess->guard.isHealthy()) {
        if (rpcRc == 0 && dspRv == 0 && !sess->guard.released) {
            sess->guard.timedOut = true;
        }
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return (rpcRc != 0) ? rpcRc : -ECANCELED;
    }
    if (rpcRc != 0 || dspRv != 0) {
        // Synchronous rejection (not timed out): reclaim SMMU IOVA & DMA immediately.
        if (unmapComputeIova(sess->bank.handle, slot->iova, slot->mappedSize) != 0) {
            sess->guard.smmuPoison = true;
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return -EIO;
        }
        __atomic_sub_fetch(&gMappedBytes, slot->mappedSize, __ATOMIC_RELAXED);
        if (sess->mmapTotalBytes >= slot->mappedSize) sess->mmapTotalBytes -= slot->mappedSize;
        else sess->mmapTotalBytes = 0ULL;
        slot->mem->complete();
        slot->mem->release();
        *slot = {};
        if (rpcRc != 0) {
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return rpcRc;
        }
        resp->dsp_retval = dspRv;
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return 0;
    }

    if (lay.outLen[0] < sizeof(FrpcMmapRspMsg)) {
        // DSP returned rv == 0 with truncated rsp: keep slot tracked for safe teardown!
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -EIO;
    }
    const uint8_t *out0 = sess->scratchVa + kFrpcLstOff + lay.outOff[0];
    if (!sess->scratchCoherent) {
        cleanRangeToPoc(out0, sizeof(FrpcMmapRspMsg));
    }
    const uint64_t vaddrout = readLe64(out0);
    if (vaddrout == 0ULL) {
        // DSP returned rv == 0 with null VA: keep slot tracked (never unmap under live PD!).
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -EIO;
    }

    slot->raddr = vaddrout;
    slot->unmapping = false;
    resp->vaddrout = vaddrout;
    resp->mapped_size = dspMapSize;
    resp->dsp_retval = 0;
    resp->reserved = 0U;
    IOLockUnlock(sess->lock);
    IOLockUnlock(sess->lstLock);
    return 0;
}

extern "C" int gaokun_cdsp_session_req_munmap(void *opaque,
                                              const gaokun_cdsp_req_munmap_req_t *req,
                                              gaokun_cdsp_req_munmap_resp_t *resp) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess || !req || !resp) return -EINVAL;
    memset(resp, 0, sizeof(*resp));
    if (req->vaddrout == 0ULL || req->reserved != 0ULL) return -EINVAL;

    IOLockLock(sess->lstLock);
    IOLockLock(sess->lock);
    if (sess->closing || !sess->bankBound || !sess->guard.attached ||
        !sess->guard.isHealthy()) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -EIO;
    }
    if (sess->listenerSlotId != 0U) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -EBUSY;
    }
    MmapBuf *slot = sess->findMmapSlot(req->vaddrout, req->size);
    if (!slot) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -ENOENT;
    }

    // Build FASTRPC_RMID_INIT_MUNMAP (method 5, 1-in 0-out) matching
    // Linux gaokun3-linux/drivers/misc/fastrpc.c:2185-2211.
    FrpcMunmapReqMsg reqMsg{};
    reqMsg.client_id = sess->clientId;
    reqMsg.pad0 = 0U;
    reqMsg.vaddr = slot->raddr;
    reqMsg.size = slot->dspMapSize;

    FrpcArgSpec spec{};
    spec.inlineIn = reinterpret_cast<const uint8_t *>(&reqMsg);
    spec.len = static_cast<uint32_t>(sizeof(reqMsg));

    FrpcMsg msg{};
    FrpcPackedLayout lay{};
    if (!packInvoke(sess->scratchVa + kFrpcLstOff, sess->scratchDspAddr + kFrpcLstOff,
                    kFrpcLstBytes, sess->clientId, sess->listenerTid(), true, 0ULL,
                    kFrpcHandleInit, frpcScalars(kFrpcRmidMunmap, 1U, 0U),
                    &spec, 1U, msg, lay)) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -EINVAL;
    }

    slot->unmapping = true;
    if (!sess->scratchCoherent) {
        cleanRangeToPoc(sess->scratchVa + kFrpcLstOff, lay.msgSize);
    }
    const uint32_t curPd = sess->pd;
    ++sess->inflight;
    IOLockUnlock(sess->lock);

    int32_t dspRv = 0;
    bool timedOut = false;
    const int rpcRc = submitAndWaitRpc(curPd, msg, kFrpcDefaultTimeoutMs, dspRv, timedOut);

    IOLockLock(sess->lock);
    if (sess->inflight > 0U) --sess->inflight;
    thread_wakeup(reinterpret_cast<event_t>(&sess->inflight));

    if (timedOut) {
        sess->guard.timedOut = true;
        if (sess->bankBound) {
            CdspBankFault flt{};
            if (readComputeBankFault(sess->bank.handle, flt)) recordBankFault(flt);
        }
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return (rpcRc != 0) ? rpcRc : -ETIMEDOUT;
    }
    if (sess->closing || !sess->bankBound || !sess->scratchVa || !sess->guard.isHealthy()) {
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return (rpcRc != 0) ? rpcRc : -ECANCELED;
    }
    if (rpcRc != 0 || dspRv != 0) {
        // DSP did not confirm unmap -> restore visibility and KEEP DMA mapped!
        slot->unmapping = false;
        if (rpcRc != 0) {
            IOLockUnlock(sess->lock);
            IOLockUnlock(sess->lstLock);
            return rpcRc;
        }
        resp->dsp_retval = dspRv;
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return 0;
    }

    // DSP confirmed unmap (rv == 0): unmap SMMU IOVA and release host pages.
    if (unmapComputeIova(sess->bank.handle, slot->iova, slot->mappedSize) != 0) {
        sess->guard.smmuPoison = true;
        IOLockUnlock(sess->lock);
        IOLockUnlock(sess->lstLock);
        return -EIO;
    }
    __atomic_sub_fetch(&gMappedBytes, slot->mappedSize, __ATOMIC_RELAXED);
    if (sess->mmapTotalBytes >= slot->mappedSize) sess->mmapTotalBytes -= slot->mappedSize;
    else sess->mmapTotalBytes = 0ULL;
    slot->mem->complete();
    slot->mem->release();
    *slot = {};

    resp->dsp_retval = 0;
    resp->reserved = 0U;
    IOLockUnlock(sess->lock);
    IOLockUnlock(sess->lstLock);
    return 0;
}

extern "C" IOReturn gaokun_cdsp_session_memory(void *opaque, uint32_t bufHandle,
                                               IOOptionBits *options,
                                               IOMemoryDescriptor **memory) {
    auto *sess = static_cast<CdspSession *>(opaque);
    if (!sess || !options || !memory || bufHandle == 0U) return kIOReturnBadArgument;
    IOLockLock(sess->lock);
    if (sess->closing || !sess->guard.isHealthy()) {
        IOLockUnlock(sess->lock);
        return kIOReturnNotOpen;
    }
    SessionBuf *b = sess->findBuf(bufHandle);
    if (!b || !b->mem || b->isIOSurface) {
        IOLockUnlock(sess->lock);
        return kIOReturnBadArgument;
    }
    b->mem->retain();
    *options = b->coherent ? 0U : kIOMapWriteCombineCache;
    *memory = b->mem;
    IOLockUnlock(sess->lock);
    return kIOReturnSuccess;
}

// -----------------------------------------------------------------------------
// Kernel Startup & Sysctl Entry Points
// -----------------------------------------------------------------------------
extern "C" void gaokun_cdsp_start(void) {
    if (__atomic_exchange_n(&gStarted, true, __ATOMIC_ACQ_REL)) return;

    int32_t pre = -1;
    (void)PE_parse_boot_argn("gk-nsp0-pre", &pre, sizeof(pre));
    unsigned opt = 1U;
    (void)PE_parse_boot_argn("gk-cdsp", &opt, sizeof(opt));
    const uint32_t disabled = (opt == 0U) ? 1U : 0U;
    unsigned nocoh = 0U;
    (void)PE_parse_boot_argn("gk-npu-nocoh", &nocoh, sizeof(nocoh));

    __atomic_store_n(&gInitPre, pre, __ATOMIC_RELEASE);
    __atomic_store_n(&gInitDisabled, disabled, __ATOMIC_RELEASE);
    __atomic_store_n(&gForceNoCoh, (nocoh == 1U) ? 1U : 0U, __ATOMIC_RELEASE);

    // Strict attach-only opt-in: zero MMIO, zero locks, zero threads unless
    // UEFI Nsp0Trial.efi reported gk-nsp0-pre=0 AND gk-cdsp != 0.
    if (pre != 0 || disabled != 0U) return;

    IOLock *snapLk = IOLockAlloc();
    IOLock *rpcLk = IOLockAlloc();
    IOLock *probeLk = IOLockAlloc();
    IOLock *poolLk = IOLockAlloc();
    if (!snapLk || !rpcLk || !probeLk || !poolLk) {
        if (snapLk) IOLockFree(snapLk);
        if (rpcLk) IOLockFree(rpcLk);
        if (probeLk) IOLockFree(probeLk);
        if (poolLk) IOLockFree(poolLk);
        return;
    }

    gRouter.reset();
    gPublished.pre = pre;
    gPublished.phase = 1U;
    __atomic_store_n(&gPoolLock, poolLk, __ATOMIC_RELEASE);
    __atomic_store_n(&gProbeLock, probeLk, __ATOMIC_RELEASE);
    __atomic_store_n(&gRpcLock, rpcLk, __ATOMIC_RELEASE);
    __atomic_store_n(&gSnapLock, snapLk, __ATOMIC_RELEASE);

    thread_t t = nullptr;
    if (kernel_thread_start_priority(
            cdspWorker, reinterpret_cast<void *>(static_cast<intptr_t>(pre)),
            kGaokunPriUtility, &t) == KERN_SUCCESS) {
        thread_deallocate(t);
    } else {
        IOLockLock(snapLk);
        gPublished.error = -EAGAIN;
        IOLockUnlock(snapLk);
    }
}

extern "C" int gaokun_cdsp_info_read(char *out, size_t cap) {
    if (!out || cap < 64U) return 0;
    CdspSnapshot local{};
    IOLock *lk = __atomic_load_n(&gSnapLock, __ATOMIC_ACQUIRE);
    if (!lk) {
        local.pre = __atomic_load_n(&gInitPre, __ATOMIC_ACQUIRE);
        local.disabled = __atomic_load_n(&gInitDisabled, __ATOMIC_ACQUIRE);
        local.phase = 0U;
        local.error = 0;
        return formatCdspInfo(local, out, cap);
    }
    IOLockLock(lk);
    local = gPublished;
    IOLockUnlock(lk);
    local.lastProbe = __atomic_load_n(&gLastProbe, __ATOMIC_RELAXED);
    local.activeSessions = __atomic_load_n(&gActiveSessions, __ATOMIC_RELAXED);
    local.totalSessions = __atomic_load_n(&gTotalSessions, __ATOMIC_RELAXED);
    local.quarantinedBanks = __atomic_load_n(&gQuarantinedCnt, __ATOMIC_RELAXED);
    local.cbReg = __atomic_load_n(&gLastCbReg, __ATOMIC_RELAXED);
    local.smmuBank = __atomic_load_n(&gLastBank, __ATOMIC_RELAXED);
    local.smmuSlot = __atomic_load_n(&gLastSlot, __ATOMIC_RELAXED);
    local.sid = __atomic_load_n(&gLastSid, __ATOMIC_RELAXED);
    local.smmuFault = __atomic_load_n(&gLastFsr, __ATOMIC_RELAXED);
    local.smmuFar = __atomic_load_n(&gLastFar, __ATOMIC_RELAXED);
    local.smmuFsynr0 = __atomic_load_n(&gLastFsynr0, __ATOMIC_RELAXED);
    local.smmuGfsr = __atomic_load_n(&gLastGfsr, __ATOMIC_RELAXED);
    local.lastRxCtx = __atomic_load_n(&gLastRxCtx, __ATOMIC_RELAXED);
    local.lastRxRv = __atomic_load_n(&gLastRxRv, __ATOMIC_RELAXED);
    local.pdUnsigned = __atomic_load_n(&gLastPdUnsigned, __ATOMIC_RELAXED);
    local.rootPdRv = __atomic_load_n(&gRootPdRv, __ATOMIC_RELAXED);
    local.rootRelRv = __atomic_load_n(&gRootRelRv, __ATOMIC_RELAXED);
    local.dspArchVer = __atomic_load_n(&gDspArchVer, __ATOMIC_RELAXED);
    local.dspHvx128 = __atomic_load_n(&gDspHvx128, __ATOMIC_RELAXED);
    local.dspVtcmPage = __atomic_load_n(&gDspVtcmPage, __ATOMIC_RELAXED);
    local.dspVtcmCount = __atomic_load_n(&gDspVtcmCount, __ATOMIC_RELAXED);
    local.dspUnsignedCap = __atomic_load_n(&gDspUnsignedCap, __ATOMIC_RELAXED);
    local.dspHmxDepth = __atomic_load_n(&gDspHmxDepth, __ATOMIC_RELAXED);
    local.invokeCount = __atomic_load_n(&gInvokeCount, __ATOMIC_RELAXED);
    local.invokeErrCount = __atomic_load_n(&gInvokeErrCount, __ATOMIC_RELAXED);
    local.mappedBytes = __atomic_load_n(&gMappedBytes, __ATOMIC_RELAXED);
    local.iosurfaceHits = __atomic_load_n(&gIosurfaceHits, __ATOMIC_RELAXED);
    local.servicePublished = __atomic_load_n(&gServiceUp, __ATOMIC_ACQUIRE) ? 1U : 0U;
    return formatCdspInfo(local, out, cap);
}

extern "C" int gaokun_cdsp_probe_now(unsigned mode) {
    if (mode < 1U || mode > 4U) return -EINVAL;
    IOLock *plk = __atomic_load_n(&gProbeLock, __ATOMIC_ACQUIRE);
    if (!plk) return -ENXIO;

    IOLockLock(plk);
    __atomic_store_n(&gLastProbe, mode, __ATOMIC_RELAXED);
    int rc = -EINVAL;
    switch (mode) {
    case 1U:
        rc = waitTransportReady(false, 5000U);
        break;
    case 2U:
        rc = waitTransportReady(true, 5000U);
        break;
    case 3U:
        rc = runRootPdProbe(false);
        break;
    case 4U:
        rc = runRootPdProbe(true);
        break;
    default:
        rc = -EINVAL;
        break;
    }
    IOLockUnlock(plk);
    return rc;
}
