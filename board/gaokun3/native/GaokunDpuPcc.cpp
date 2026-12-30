// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP (gaokun3) DPU 8.0 DSPP_0/DSPP_1 PCC v4 hardware color matrix bridge.
//
// Boot-arg `gk-pcc` (0 B added to daily boot-args):
//   0 (default): disabled — swapSetColorMatrix returns kIOReturnSuccess and
//                setDisplayMatrix returns kIOReturnUnsupported without mapping MMIO.
//   1          : active hardware PCC — composes Accessibility swapSetColorMatrix
//                (slot 343) and Night Shift setDisplayMatrix(loc=9, slot 309) into
//                DSPP_0/1 PCC v4 (S3.15) and flushes via CTL_DSPP_0/1_FLUSH (0x10)
//                + CTL_FLUSH BIT(29).
//   2          : read-only probe — maps MDSS0/DPU0 with kIOMapReadOnly (hardware MMU
//                enforced, 0 MMIO writes), dumps CTL/DSPP/PCC topology at boot, and
//                records swapSetColorMatrix & setDisplayMatrix calls in `GaokunDpuPcc`.
#include "GaokunDpuPcc.h"
#include "GaokunBootArgs.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSString.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

extern "C" {
void gaokun_dpu_pcc_start(void);
IOReturn gaokun_dpu_set_color_matrix(const void *matrix, uint32_t function, uint32_t index);
IOReturn gaokun_dpu_set_display_matrix(uint32_t location, const void *matrix);
}

namespace {
using namespace gaokun::dpu_pcc;

struct ScopedMmio {
    IOMemoryMap *map = nullptr;
    uint32_t len = 0U;
    bool writable = false;

    bool open(uint32_t phys, uint32_t bytes, bool rw) {
        if (map) return true;
        IODeviceMemory *mem = IODeviceMemory::withRange(phys, bytes);
        if (!mem) return false;
        const IOOptionBits opts = kIOMapAnywhere | kIOMapInhibitCache |
                                  (rw ? 0U : kIOMapReadOnly);
        IOMemoryMap *m = mem->map(opts);
        mem->release();
        if (!m || !m->getVirtualAddress() || m->getPhysicalAddress() != phys ||
            m->getLength() != bytes ||
            (m->getMapOptions() & kIOMapCacheMask) != kIOMapInhibitCache ||
            (!rw && !(m->getMapOptions() & kIOMapReadOnly))) {
            if (m) m->release();
            return false;
        }
        map = m;
        len = bytes;
        writable = rw;
        return true;
    }

    void close() {
        if (map) {
            map->release();
            map = nullptr;
        }
        len = 0U;
        writable = false;
    }

    uint32_t read(uint32_t off) const {
        if (!map || (off & 3U) != 0U || uint64_t(off) + 4ULL > len) return UINT32_MAX;
        const uint32_t v = reinterpret_cast<volatile const uint32_t *>(map->getVirtualAddress())[off / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }

    void write(uint32_t off, uint32_t val) {
        if (!map || !writable || !pccWriteAllowed(off, val)) return;
        reinterpret_cast<volatile uint32_t *>(map->getVirtualAddress())[off / 4U] = val;
    }

    static void barrier() {
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

IOLock *gLock = nullptr;
volatile uint32_t gStarted = 0U;
volatile uint32_t gMode = 0U; // 0=off, 1=active, 2=read-only probe
ScopedMmio gMdss{};           // protected by gLock
ScopedMmio gDpu{};            // protected by gLock
ProbeSnapshot gProbe{};       // protected by gLock
Controller gCtrl{};           // protected by gLock

uint32_t gFaultLogs = 0U;     // protected by gLock

__attribute__((noinline)) void publishLocked(uint32_t mode) {
    IOService *plat = IOService::getPlatform();
    if (!plat) return;
    char buf[384];
    snprintf(buf, sizeof(buf),
             "m=%u ok=%u hw=%x ctl=%x/%x/%x l=%x/%x fl=%x df=%x/%x/%x/%x "
             "op=%x/%x d0=%x/%x/%x act=%u flt=%u b29=%u c=%u u=%u flsh=%u to=%u err=%u den=%u "
             "fn=%u idx=%u diag=%x/%x/%x off=%u "
             "ns=%u/%u/%u loc=%u nref=%u nd=%x/%x/%x noff=%u pd=%x/%x/%x",
             unsigned(mode),
             gProbe.topologyOk ? 1U : 0U,
             gProbe.mdssHwVer,
             gProbe.ctlIntfActive, gProbe.ctlDscActive, gProbe.ctlFetchPipe,
             gProbe.ctlLayer[0], gProbe.ctlLayer[1],
             gProbe.ctlFlush,
             gProbe.ctlDsppFlush[0], gProbe.ctlDsppFlush[1],
             gProbe.ctlDsppFlush[2], gProbe.ctlDsppFlush[3],
             gProbe.dsppPccOp[0], gProbe.dsppPccOp[1],
             gProbe.dsppPccDiag[0][0], gProbe.dsppPccDiag[0][1], gProbe.dsppPccDiag[0][2],
             gCtrl.active ? 1U : 0U,
             gCtrl.faultLatched ? 1U : 0U,
             gCtrl.lastBit29Resident ? 1U : 0U,
             gCtrl.calls, gCtrl.unityCalls, gCtrl.flushed,
             gCtrl.timeouts, gCtrl.readbackErrors, gCtrl.denied,
             gCtrl.lastFunc, gCtrl.lastIndex,
             gCtrl.lastDiag[0], gCtrl.lastDiag[1], gCtrl.lastDiag[2],
             gCtrl.lastOffDiag ? 1U : 0U,
             gCtrl.nsCalls, gCtrl.nsBlankCalls, gCtrl.nsOtherLocCalls,
             gCtrl.lastNsLoc, gCtrl.nsRefValid ? 1U : 0U,
             gCtrl.lastNsRawDiag[0], gCtrl.lastNsRawDiag[1], gCtrl.lastNsRawDiag[2],
             gCtrl.lastNsRawOffDiag ? 1U : 0U,
             gCtrl.composedDiag[0], gCtrl.composedDiag[1], gCtrl.composedDiag[2]);
    if (OSString *s = OSString::withCString(buf)) {
        plat->setProperty("GaokunDpuPcc", s);
        s->release();
    }
}

} // namespace

extern "C" void gaokun_dpu_pcc_start(void) {
    unsigned mode = 0U;
    (void)GK_BOOT_ARG("gk-pcc", &mode, sizeof(mode));
    if (mode != 1U && mode != 2U) return;

    uint32_t expected = 0U;
    if (!__atomic_compare_exchange_n(&gStarted, &expected, 1U, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        return;
    }

    gLock = IOLockAlloc();
    if (!gLock) return;

    IOLockLock(gLock);
    gCtrl = Controller{};
    gProbe = ProbeSnapshot{};
    gFaultLogs = 0U;
    const bool rw = (mode == 1U);
    const bool mapped = gMdss.open(kMdss0Base, kMdss0Len, false) &&
                        gDpu.open(kDpu0Base, kDpu0PccLen, rw);
    if (mapped) {
        (void)probeHardware(gMdss, gDpu, gProbe);
        if (rw && gProbe.topologyOk) (void)gCtrl.ensureSaved(gDpu);
    } else {
        gMdss.close();
        gDpu.close();
    }
    const ProbeSnapshot bootProbe = gProbe;
    publishLocked(mode);
    IOLockUnlock(gLock);

    if (!mapped) {
        IOLog("GaokunDpuPcc: mode=%u MMIO map failed\n", mode);
        return;
    }

    __atomic_store_n(&gMode, mode, __ATOMIC_RELEASE);
    IOLog("GaokunDpuPcc: mode=%u ok=%u hw=%x ctl=%x/%x/%x l=%x/%x fl=%x df=%x/%x/%x/%x op=%x/%x\n",
          mode,
          bootProbe.topologyOk ? 1U : 0U,
          bootProbe.mdssHwVer,
          bootProbe.ctlIntfActive, bootProbe.ctlDscActive, bootProbe.ctlFetchPipe,
          bootProbe.ctlLayer[0], bootProbe.ctlLayer[1],
          bootProbe.ctlFlush,
          bootProbe.ctlDsppFlush[0], bootProbe.ctlDsppFlush[1],
          bootProbe.ctlDsppFlush[2], bootProbe.ctlDsppFlush[3],
          bootProbe.dsppPccOp[0], bootProbe.dsppPccOp[1]);
}

extern "C" IOReturn gaokun_dpu_set_color_matrix(const void *matrix, uint32_t function, uint32_t index) {
    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    if (mode == 0U || !gLock) return kIOReturnSuccess;

    SwapMatrix local{};
    const SwapMatrix *input = nullptr;
    if (matrix) {
        memcpy(&local, matrix, sizeof(local));
        input = &local;
    }

    // Always return kIOReturnSuccess to IOMobileFramebuffer: returning an error
    // causes WindowServer to spin-retry swapSetColorMatrix every ~18 ms.
    bool logFault = false;
    ApplyStatus faultSt = ApplyStatus::Ok;
    uint32_t faultTo = 0U, faultErr = 0U, faultDen = 0U;
    bool faultLatched = false;

    IOLockLock(gLock);
    if (mode == 2U) {
        AffineMatrix parsed{};
        (void)gCtrl.parseAndRecord(input, function, index, parsed);
        (void)probeHardware(gMdss, gDpu, gProbe);
        publishLocked(mode);
    } else if (mode == 1U) {
        const ApplyStatus st = gCtrl.apply(gDpu, [](unsigned ms) { IOSleep(ms); },
                                           input, function, index);
        if (st != ApplyStatus::NoOp && st != ApplyStatus::FaultLatched) {
            (void)probeHardware(gMdss, gDpu, gProbe);
            publishLocked(mode);
            if (st != ApplyStatus::Ok && gFaultLogs < 4U) {
                ++gFaultLogs;
                logFault = true;
                faultSt = st;
                faultTo = gCtrl.timeouts;
                faultErr = gCtrl.readbackErrors;
                faultDen = gCtrl.denied;
                faultLatched = gCtrl.faultLatched;
            }
        }
    }
    IOLockUnlock(gLock);

    if (logFault) {
        IOLog("GaokunDpuPcc: apply status=%u to=%u err=%u den=%u latched=%u\n",
              unsigned(faultSt), faultTo, faultErr, faultDen, faultLatched ? 1U : 0U);
    }
    return kIOReturnSuccess;
}

extern "C" IOReturn gaokun_dpu_set_display_matrix(uint32_t location, const void *matrix) {
    const uint32_t mode = __atomic_load_n(&gMode, __ATOMIC_ACQUIRE);
    // Default gk-pcc=0 keeps unmodified IOMobileFramebufferLegacy::set_matrix behavior.
    if (mode == 0U || !gLock) return kIOReturnUnsupported;

    Matrix local{};
    const Matrix *input = nullptr;
    if (matrix) {
        memcpy(&local, matrix, sizeof(local));
        input = &local;
    }

    bool logFault = false;
    ApplyStatus faultSt = ApplyStatus::Ok;
    uint32_t faultTo = 0U, faultErr = 0U, faultDen = 0U;
    bool faultLatched = false;
    IOReturn ret = kIOReturnUnsupported;

    IOLockLock(gLock);
    if (mode == 2U) {
        AffineMatrix parsed{};
        (void)gCtrl.parseDisplayMatrix(location, input, parsed);
        (void)probeHardware(gMdss, gDpu, gProbe);
        publishLocked(mode);
        ret = kIOReturnUnsupported;
    } else if (mode == 1U) {
        const bool prevRef = gCtrl.nsRefValid;
        const uint32_t prevBlank = gCtrl.nsBlankCalls;
        const uint32_t prevOther = gCtrl.nsOtherLocCalls;
        const ApplyStatus st = gCtrl.applyDisplayMatrix(gDpu, [](unsigned ms) { IOSleep(ms); },
                                                        location, input);
        const bool metaChanged = (prevRef != gCtrl.nsRefValid) ||
                                 (prevBlank != gCtrl.nsBlankCalls) ||
                                 (prevOther != gCtrl.nsOtherLocCalls);
        if ((st != ApplyStatus::NoOp && st != ApplyStatus::FaultLatched) || metaChanged) {
            (void)probeHardware(gMdss, gDpu, gProbe);
            publishLocked(mode);
            if (st != ApplyStatus::Ok && st != ApplyStatus::NoOp &&
                st != ApplyStatus::FaultLatched && gFaultLogs < 4U) {
                ++gFaultLogs;
                logFault = true;
                faultSt = st;
                faultTo = gCtrl.timeouts;
                faultErr = gCtrl.readbackErrors;
                faultDen = gCtrl.denied;
                faultLatched = gCtrl.faultLatched;
            }
        }
        ret = (st == ApplyStatus::Ok || st == ApplyStatus::NoOp)
                  ? kIOReturnSuccess
                  : kIOReturnUnsupported;
    }
    IOLockUnlock(gLock);

    if (logFault) {
        IOLog("GaokunDpuPcc: set_matrix loc=%u status=%u to=%u err=%u den=%u latched=%u\n",
              location, unsigned(faultSt), faultTo, faultErr, faultDen,
              faultLatched ? 1U : 0U);
    }
    return ret;
}
