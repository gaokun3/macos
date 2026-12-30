// SPDX-License-Identifier: BSD-2-Clause-Patent
// Late-initialized IOService ("GaokunCdsp") + GaokunCdspUserClient for
// SC8280XP CDSP0 (remoteproc_nsp0).
//
// Compiled with `late=True` (static initializer stripped from __mod_init_func
// and invoked on demand via OSMetaClass::preModLoad/postModLoad ONLY when
// gk-nsp0-pre=0, gk-cdsp != 0, and GLINK "fastrpcglink-apps-dsp" is live).
// Zero impact on daily boots without Nsp0Trial.efi preload.

#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOUserClient.h>
#include <kern/task.h>
#include <libkern/c++/OSMetaClass.h>
#include <mach/kmod.h>
#include <sys/errno.h>

#include "GaokunCdspAbi.h"

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
int proc_selfpid(void);
void gaokun_cdsp_service_static_init(void) __asm__("__GLOBAL__sub_I_GaokunCdspService.cpp");
int  gaokun_cdsp_service_publish(void);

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

IOReturn errnoToIOReturn(int rc) {
    if (rc == 0) return kIOReturnSuccess;
    switch (rc) {
    case -EINVAL:    return kIOReturnBadArgument;
    case -ENOMEM:    return kIOReturnNoMemory;
    case -EBUSY:     return kIOReturnBusy;
    case -ENOSPC:    return kIOReturnNoSpace;
    case -ENOENT:    return kIOReturnNotFound;
    case -ENODEV:
    case -ENXIO:     return kIOReturnNotReady;
    case -EPERM:
    case -EACCES:    return kIOReturnNotPermitted;
    case -EFAULT:    return kIOReturnVMError;
    case -ETIMEDOUT: return kIOReturnTimeout;
    case -ENOTSUP:   return kIOReturnUnsupported;
    case -E2BIG:     return kIOReturnMessageTooLarge;
    case -EEXIST:    return kIOReturnExclusiveAccess;
    case -ECANCELED: return kIOReturnAborted;
    default:         return kIOReturnIOError;
    }
}

bool gServicePublished = false;

} // namespace

class GaokunCdsp : public IOService {
    OSDeclareDefaultStructors(GaokunCdsp)
public:
    bool publishCdsp() {
        setProperty("IOUserClientClass", "GaokunCdspUserClient");
        registerService(kIOServiceSynchronous);
        return true;
    }
};
OSDefineMetaClassAndStructors(GaokunCdsp, IOService)

class GaokunCdspUserClient : public IOUserClient {
    OSDeclareDefaultStructors(GaokunCdspUserClient)
    typedef IOUserClient super;
    task_t   owner       = nullptr;
    int      ownerPid    = 0;
    IOLock  *clientLock  = nullptr;
    void    *session     = nullptr;
    uint32_t activeCalls = 0U;
    bool     closed      = false;

    void *acquireSession() {
        if (!clientLock) return nullptr;
        IOLockLock(clientLock);
        if (closed || !session) {
            IOLockUnlock(clientLock);
            return nullptr;
        }
        ++activeCalls;
        void *s = session;
        IOLockUnlock(clientLock);
        return s;
    }

    void releaseSession() {
        if (!clientLock) return;
        IOLockLock(clientLock);
        if (activeCalls > 0U) --activeCalls;
        const bool wake = (activeCalls == 0U && closed);
        IOLockUnlock(clientLock);
        if (wake) thread_wakeup(reinterpret_cast<event_t>(&activeCalls));
    }

    void closeSessionSync() {
        if (!clientLock) return;
        IOLockLock(clientLock);
        if (closed) {
            IOLockUnlock(clientLock);
            return;
        }
        closed = true;
        void *s = session;
        IOLockUnlock(clientLock);

        if (s) gaokun_cdsp_session_begin_close(s);

        IOLockLock(clientLock);
        while (activeCalls > 0U) {
            assert_wait(reinterpret_cast<event_t>(&activeCalls), THREAD_UNINT);
            IOLockUnlock(clientLock);
            thread_block(THREAD_CONTINUE_NULL);
            IOLockLock(clientLock);
        }
        s = session;
        session = nullptr;
        IOLockUnlock(clientLock);

        if (s) gaokun_cdsp_session_close_and_free(s);
    }

public:
    bool initWithTask(task_t task, void *security, UInt32 type, OSDictionary *properties) override {
        if (type != 0U || task != current_task()) return false;
        if (!super::initWithTask(task, security, type, properties)) return false;
        owner = task;
        ownerPid = proc_selfpid();
        clientLock = IOLockAlloc();
        return clientLock != nullptr;
    }

    bool start(IOService *provider) override {
        if (!OSDynamicCast(GaokunCdsp, provider) || !super::start(provider)) return false;
        session = gaokun_cdsp_session_open(owner, ownerPid);
        return session != nullptr;
    }

    IOReturn clientClose() override {
        closeSessionSync();
        if (!isInactive()) terminate();
        return kIOReturnSuccess;
    }

    void free() override {
        closeSessionSync();
        if (clientLock) {
            IOLockFree(clientLock);
            clientLock = nullptr;
        }
        super::free();
    }

    IOReturn clientMemoryForType(UInt32 type, IOOptionBits *options,
                                 IOMemoryDescriptor **memory) override {
        if (owner != current_task()) return kIOReturnNotPermitted;
        void *s = acquireSession();
        if (!s) return kIOReturnNotOpen;
        const IOReturn r = gaokun_cdsp_session_memory(s, type, options, memory);
        releaseSession();
        return r;
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *a,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        if (owner != current_task()) return kIOReturnNotPermitted;
        if (!a) return kIOReturnBadArgument;
        void *s = acquireSession();
        if (!s) return kIOReturnNotOpen;

        IOReturn result = kIOReturnUnsupported;
        switch (selector) {
        case GaokunCdspMethodGetInfo: {
            if (a->scalarInputCount != 0U || a->structureInputSize != 0U ||
                !a->structureOutput || a->structureOutputSize < sizeof(gaokun_cdsp_info_t)) {
                result = kIOReturnBadArgument;
                break;
            }
            gaokun_cdsp_info_t info{};
            const int rc = gaokun_cdsp_session_get_info(s, &info);
            if (rc == 0) {
                memcpy(a->structureOutput, &info, sizeof(info));
                a->structureOutputSize = sizeof(info);
                result = kIOReturnSuccess;
            } else {
                result = errnoToIOReturn(rc);
            }
            break;
        }
        case GaokunCdspMethodSessionInit: {
            if (a->scalarInputCount != 0U ||
                !a->structureInput || a->structureInputSize != sizeof(gaokun_cdsp_session_init_req_t) ||
                !a->structureOutput || a->structureOutputSize < sizeof(gaokun_cdsp_session_init_resp_t)) {
                result = kIOReturnBadArgument;
                break;
            }
            gaokun_cdsp_session_init_req_t req{};
            gaokun_cdsp_session_init_resp_t resp{};
            memcpy(&req, a->structureInput, sizeof(req));
            const int rc = gaokun_cdsp_session_init(s, &req, &resp);
            if (rc == 0) {
                memcpy(a->structureOutput, &resp, sizeof(resp));
                a->structureOutputSize = sizeof(resp);
                result = kIOReturnSuccess;
            } else {
                result = errnoToIOReturn(rc);
            }
            break;
        }
        case GaokunCdspMethodSessionClose: {
            if (a->scalarInputCount != 0U || a->structureInputSize != 0U) {
                result = kIOReturnBadArgument;
                break;
            }
            result = errnoToIOReturn(gaokun_cdsp_session_teardown(s));
            break;
        }
        case GaokunCdspMethodAllocDma: {
            if (a->scalarInputCount != 0U ||
                !a->structureInput || a->structureInputSize != sizeof(gaokun_cdsp_alloc_dma_req_t) ||
                !a->structureOutput || a->structureOutputSize < sizeof(gaokun_cdsp_buf_resp_t)) {
                result = kIOReturnBadArgument;
                break;
            }
            gaokun_cdsp_alloc_dma_req_t req{};
            gaokun_cdsp_buf_resp_t resp{};
            memcpy(&req, a->structureInput, sizeof(req));
            const int rc = gaokun_cdsp_session_alloc_dma(s, &req, &resp);
            if (rc == 0) {
                memcpy(a->structureOutput, &resp, sizeof(resp));
                a->structureOutputSize = sizeof(resp);
                result = kIOReturnSuccess;
            } else {
                result = errnoToIOReturn(rc);
            }
            break;
        }
        case GaokunCdspMethodImportIOSurface: {
            if (a->scalarInputCount != 0U ||
                !a->structureInput || a->structureInputSize != sizeof(gaokun_cdsp_import_iosurface_req_t) ||
                !a->structureOutput || a->structureOutputSize < sizeof(gaokun_cdsp_buf_resp_t)) {
                result = kIOReturnBadArgument;
                break;
            }
            gaokun_cdsp_import_iosurface_req_t req{};
            gaokun_cdsp_buf_resp_t resp{};
            memcpy(&req, a->structureInput, sizeof(req));
            const int rc = gaokun_cdsp_session_import_iosurface(s, &req, &resp);
            if (rc == 0) {
                memcpy(a->structureOutput, &resp, sizeof(resp));
                a->structureOutputSize = sizeof(resp);
                result = kIOReturnSuccess;
            } else {
                result = errnoToIOReturn(rc);
            }
            break;
        }
        case GaokunCdspMethodUnmapBuf: {
            if (a->scalarInputCount != 1U || a->structureInputSize != 0U ||
                a->scalarInput[0] == 0ULL || a->scalarInput[0] > UINT32_MAX) {
                result = kIOReturnBadArgument;
                break;
            }
            result = errnoToIOReturn(
                gaokun_cdsp_session_unmap_buf(s, static_cast<uint32_t>(a->scalarInput[0])));
            break;
        }
        case GaokunCdspMethodInvoke: {
            if (a->scalarInputCount != 0U ||
                !a->structureInput || a->structureInputSize != sizeof(gaokun_cdsp_invoke_req_t) ||
                !a->structureOutput || a->structureOutputSize < sizeof(gaokun_cdsp_invoke_resp_t)) {
                result = kIOReturnBadArgument;
                break;
            }
            gaokun_cdsp_invoke_req_t req{};
            gaokun_cdsp_invoke_resp_t resp{};
            memcpy(&req, a->structureInput, sizeof(req));
            const int rc = gaokun_cdsp_session_invoke(s, &req, &resp);
            if (rc == 0) {
                memcpy(a->structureOutput, &resp, sizeof(resp));
                a->structureOutputSize = sizeof(resp);
                result = kIOReturnSuccess;
            } else {
                result = errnoToIOReturn(rc);
            }
            break;
        }
        case GaokunCdspMethodListenerNext: {
            if (a->scalarInputCount != 0U ||
                !a->structureInput || a->structureInputSize != sizeof(gaokun_cdsp_listener_req_t) ||
                !a->structureOutput || a->structureOutputSize < sizeof(gaokun_cdsp_listener_resp_t)) {
                result = kIOReturnBadArgument;
                break;
            }
            gaokun_cdsp_listener_req_t req{};
            gaokun_cdsp_listener_resp_t resp{};
            memcpy(&req, a->structureInput, sizeof(req));
            const int rc = gaokun_cdsp_session_listener_next(s, &req, &resp);
            if (rc == 0) {
                memcpy(a->structureOutput, &resp, sizeof(resp));
                a->structureOutputSize = sizeof(resp);
                result = kIOReturnSuccess;
            } else {
                result = errnoToIOReturn(rc);
            }
            break;
        }
        case GaokunCdspMethodReqMmap: {
            if (a->scalarInputCount != 0U ||
                !a->structureInput || a->structureInputSize != sizeof(gaokun_cdsp_req_mmap_req_t) ||
                !a->structureOutput || a->structureOutputSize < sizeof(gaokun_cdsp_req_mmap_resp_t)) {
                result = kIOReturnBadArgument;
                break;
            }
            gaokun_cdsp_req_mmap_req_t req{};
            gaokun_cdsp_req_mmap_resp_t resp{};
            memcpy(&req, a->structureInput, sizeof(req));
            const int rc = gaokun_cdsp_session_req_mmap(s, &req, &resp);
            if (rc == 0) {
                memcpy(a->structureOutput, &resp, sizeof(resp));
                a->structureOutputSize = sizeof(resp);
                result = kIOReturnSuccess;
            } else {
                result = errnoToIOReturn(rc);
            }
            break;
        }
        case GaokunCdspMethodReqMunmap: {
            if (a->scalarInputCount != 0U ||
                !a->structureInput || a->structureInputSize != sizeof(gaokun_cdsp_req_munmap_req_t) ||
                !a->structureOutput || a->structureOutputSize < sizeof(gaokun_cdsp_req_munmap_resp_t)) {
                result = kIOReturnBadArgument;
                break;
            }
            gaokun_cdsp_req_munmap_req_t req{};
            gaokun_cdsp_req_munmap_resp_t resp{};
            memcpy(&req, a->structureInput, sizeof(req));
            const int rc = gaokun_cdsp_session_req_munmap(s, &req, &resp);
            if (rc == 0) {
                memcpy(a->structureOutput, &resp, sizeof(resp));
                a->structureOutputSize = sizeof(resp);
                result = kIOReturnSuccess;
            } else {
                result = errnoToIOReturn(rc);
            }
            break;
        }
        default:
            result = kIOReturnUnsupported;
            break;
        }
        releaseSession();
        return result;
    }
};
OSDefineMetaClassAndStructors(GaokunCdspUserClient, IOUserClient)

extern "C" int gaokun_cdsp_service_publish(void) {
    if (__atomic_exchange_n(&gServicePublished, true, __ATOMIC_ACQ_REL)) return 0;

    void *mod = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!mod) return -ENOMEM;
    gaokun_cdsp_service_static_init();
    if (OSMetaClass::postModLoad(mod) != kOSReturnSuccess) return -EIO;

    IOService *platform = IOService::getPlatform();
    GaokunCdsp *svc = OSTypeAlloc(GaokunCdsp);
    if (!svc || !platform || !svc->init() || !svc->attach(platform)) {
        OSSafeReleaseNULL(svc);
        return -ENOMEM;
    }
    if (!svc->start(platform) || !svc->publishCdsp()) {
        svc->detach(platform);
        svc->release();
        return -EIO;
    }
    svc->release();
    return 0;
}
