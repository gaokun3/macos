#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan/UBSan test for GaokunNvmeBlock.h IORegistry SSD/PCIe/Identify properties."""

from pathlib import Path
import subprocess
import sys
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import device_package as package

STUBS = {
    "GaokunImages.h": """#pragma once
#include <stdint.h>
namespace GkImages {
constexpr uint64_t storeSectors = (36ULL << 30) / 512;
template <typename Q>
inline const char *read(Q &q, uint64_t lba, uint64_t count, const uint8_t **src, unsigned &n) {
    return q.readImage(lba, count, src, n);
}
}
""",
    "NativeIntegrity.h": "#pragma once\n",
    "IOKit/IOLib.h": """#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
""",
    "IOKit/IOLocks.h": """#pragma once
#include <chrono>
#include <condition_variable>
#include <mutex>
struct IOLock {
    std::mutex mu;
    std::condition_variable cv;
    bool useRealCv = false;
};
enum { THREAD_UNINT = 0 };
inline IOLock *IOLockAlloc() { return new IOLock{}; }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { if (l->useRealCv) l->mu.lock(); }
inline void IOLockUnlock(IOLock *l) { if (l->useRealCv) l->mu.unlock(); }
inline void IOLockSleep(IOLock *l, void *, int) {
    if (l->useRealCv) {
        std::unique_lock<std::mutex> lk(l->mu, std::adopt_lock);
        l->cv.wait(lk);
        lk.release();
    }
}
inline void IOLockSleepMs(IOLock *l, unsigned ms) {
    if (l->useRealCv) {
        std::unique_lock<std::mutex> lk(l->mu, std::adopt_lock);
        l->cv.wait_for(lk, std::chrono::milliseconds(ms));
        lk.release();
    }
}
inline void IOLockWakeup(IOLock *l, void *, bool one) {
    if (l->useRealCv) {
        if (one) l->cv.notify_one();
        else l->cv.notify_all();
    }
}
inline void *IOMalloc(size_t n) { return ::operator new(n); }
inline void IOFree(void *p, size_t) { ::operator delete(p); }
""",
    "IOKit/storage/IOStorageDeviceCharacteristics.h": """#pragma once
#define kIOPropertyProtocolCharacteristicsKey "Protocol Characteristics"
#define kIOPropertyPhysicalInterconnectLocationKey "Physical Interconnect Location"
#define kIOPropertyPhysicalInterconnectTypeKey "Physical Interconnect"
#define kIOPropertyInternalKey "Internal"
#define kIOPropertyPhysicalInterconnectTypePCIExpress "PCI-Express"
#define kIOPropertyDeviceCharacteristicsKey "Device Characteristics"
#define kIOPropertyMediumTypeKey "Medium Type"
#define kIOPropertyMediumTypeSolidStateKey "Solid State"
#define kIOPropertyVendorNameKey "Vendor Name"
#define kIOPropertyProductNameKey "Product Name"
#define kIOPropertyProductRevisionLevelKey "Product Revision Level"
#define kIOPropertyProductSerialNumberKey "Serial Number"
""",
    "libkern/c++/OSString.h": """#pragma once
#include <cassert>
#include <map>
#include <string>

inline int gLiveObjects = 0;

class OSObject {
protected:
    int ref_ = 1;
public:
    OSObject() { ++gLiveObjects; }
    virtual ~OSObject() { --gLiveObjects; }
    void retain() { ++ref_; }
    void release() {
        assert(ref_ > 0);
        if (--ref_ == 0) delete this;
    }
};

class OSBoolean : public OSObject {};
inline OSBoolean gTrueBool;
#define kOSBooleanTrue (&gTrueBool)

class OSString : public OSObject {
public:
    std::string str;
    explicit OSString(const char *s) : str(s ? s : "") {}
    static OSString *withCString(const char *s) { return new OSString(s); }
};

class OSDictionary : public OSObject {
public:
    std::map<std::string, OSObject *> entries;
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary(); }
    ~OSDictionary() override {
        for (auto &kv : entries) kv.second->release();
    }
    bool setObject(const char *k, OSObject *v) {
        if (!k || !v) return false;
        v->retain();
        auto it = entries.find(k);
        if (it != entries.end()) it->second->release();
        entries[k] = v;
        return true;
    }
    OSObject *getObject(const char *k) const {
        auto it = entries.find(k);
        return it == entries.end() ? nullptr : it->second;
    }
};

#define OSSafeReleaseNULL(x) do { if (x) { (x)->release(); (x) = nullptr; } } while (0)
""",
    "IOKit/storage/IOBlockStorageDevice.h": """#pragma once
#include <stdint.h>
#include <stddef.h>
#include <string.h>
#include <map>
#include <string>
#include <libkern/c++/OSString.h>

typedef uint32_t UInt32;
typedef uint64_t UInt64;
typedef uint32_t IOOptionBits;
typedef int IOReturn;
typedef void *thread_t;
typedef void *task_t;
class IOUserClient {};
#define THREAD_NULL nullptr
inline thread_t current_thread() { return nullptr; }
enum {
    kIOReturnSuccess = 0,
    kIOReturnUnsupported = -1,
    kIOReturnNotWritable = -2,
    kIOReturnNotReady = -3,
    kIOReturnIOError = -4,
    kIOReturnBadArgument = -5,
    kIOReturnNoMemory = -6,
    kIOReturnNotPermitted = -7,
    kIOReturnVMError = -8,
};
enum IODirection { kIODirectionIn = 1, kIODirectionOut = 2 };
struct IOMemoryDescriptor {
    size_t len = 512;
    IODirection dir = kIODirectionIn;
    size_t getLength() const { return len; }
    IODirection getDirection() const { return dir; }
    void retain() {}
    void release() {}
    size_t writeBytes(uint64_t, const void *, size_t n) { return n; }
    size_t readBytes(uint64_t, void *, size_t n) { return n; }
};
struct IOStorageAttributes {};
struct IOStorageCompletion {
    void *target;
    void (*action)(void *, void *, IOReturn, uint64_t);
    void *parameter;
};
#define OSDeclareDefaultStructors(cls) public: cls() = default; ~cls() override = default;

class IOBlockStorageDevice {
public:
    std::map<std::string, OSObject *> props;
    virtual ~IOBlockStorageDevice() {
        for (auto &kv : props) kv.second->release();
    }
    virtual void free() {}
    bool setProperty(const char *k, OSObject *v) {
        if (!k || !v) return false;
        v->retain();
        auto it = props.find(k);
        if (it != props.end()) it->second->release();
        props[k] = v;
        return true;
    }
    virtual IOReturn doEjectMedia() { return kIOReturnUnsupported; }
    virtual IOReturn doFormatMedia(UInt64) { return kIOReturnNotWritable; }
    virtual UInt32 doGetFormatCapacities(UInt64 *, UInt32) const { return 0; }
    virtual char *getVendorString() { return nullptr; }
    virtual char *getProductString() { return nullptr; }
    virtual char *getRevisionString() { return nullptr; }
    virtual char *getAdditionalDeviceInfoString() { return nullptr; }
    virtual IOReturn reportBlockSize(UInt64 *) { return kIOReturnUnsupported; }
    virtual IOReturn reportMaxValidBlock(UInt64 *) { return kIOReturnUnsupported; }
    virtual IOReturn reportMediaState(bool *, bool *) { return kIOReturnUnsupported; }
    virtual IOReturn reportEjectability(bool *) { return kIOReturnUnsupported; }
    virtual IOReturn reportRemovability(bool *) { return kIOReturnUnsupported; }
    virtual IOReturn reportWriteProtection(bool *) { return kIOReturnUnsupported; }
    virtual IOReturn getWriteCacheState(bool *) { return kIOReturnUnsupported; }
    virtual IOReturn setWriteCacheState(bool) { return kIOReturnUnsupported; }
    virtual IOReturn doSynchronizeCache() { return kIOReturnUnsupported; }
    virtual IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) { return kIOReturnUnsupported; }
    virtual IOReturn doAsyncReadWrite(IOMemoryDescriptor *, UInt64, UInt64,
                                      IOStorageAttributes *, IOStorageCompletion *) { return kIOReturnUnsupported; }
    unsigned superNewUserClientCalls = 0u;
    UInt32 lastSuperUcType = 0u;
    virtual IOReturn newUserClient(task_t, void *, UInt32 type, OSDictionary *, IOUserClient **h) {
        ++superNewUserClientCalls;
        lastSuperUcType = type;
        if (h) *h = nullptr;
        return kIOReturnUnsupported;
    }
    virtual IOReturn newUserClient(task_t, void *, UInt32 type, IOUserClient **h) {
        ++superNewUserClientCalls;
        lastSuperUcType = type;
        if (h) *h = nullptr;
        return kIOReturnUnsupported;
    }
};
""",
}

HARNESS = r"""
#define GK3_SHARED_APFS 1
#include "GaokunNvmeBlock.h"
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

namespace GaokunNvme {
bool sharedMutable(uint64_t, uint64_t, uint64_t) { return false; }
}
const GaokunNvme::Report &GaokunNvmeBlock::reportSnapshot() const {
    static GaokunNvme::Report dummy{};
    return dummy;
}

static unsigned gSmartUcOpens = 0u;
static UInt32 gLastSmartUcType = 0u;
static IOUserClient gFakeSmartUc{};
IOReturn GaokunNvmeBlock::openSmartUserClient(GaokunNvmeBlock *provider, task_t, void *,
                                              UInt32 type, OSDictionary *, IOUserClient **handler) {
    assert(provider && provider->isSmartExposed() && type == GaokunNvmeSmart::kSmartUserClientType);
    ++gSmartUcOpens;
    gLastSmartUcType = type;
    if (handler) *handler = &gFakeSmartUc;
    return kIOReturnSuccess;
}

static std::string strOf(OSDictionary *d, const char *k) {
    auto *obj = d ? d->getObject(k) : nullptr;
    auto *s = dynamic_cast<OSString *>(obj);
    assert(s != nullptr);
    return s->str;
}

int main() {
    const int baseLive = gLiveObjects;
    // 1. Populated Identify strings (model, firmware, serial) + PCI-Express + Solid State
    {
        GaokunNvme::Report r{};
        r.blocks = 1048576ULL;
        r.sector = 512U;
        r.writeEnable = true;
        strlcpy(r.model, "YMTC PC300-512GB-B", sizeof(r.model));
        strlcpy(r.serial, "YM202600012345", sizeof(r.serial));
        strlcpy(r.firmware, "HPS0200", sizeof(r.firmware));

        GaokunNvmeBlock dev;
        assert(dev.configure(r, true, true));
        assert(dev.isSmartExposed());
        assert(strcmp(dev.getVendorString(), "Gaokun3") == 0);
        assert(strcmp(dev.getProductString(), "YMTC PC300-512GB-B") == 0);
        assert(strcmp(dev.getRevisionString(), "HPS0200") == 0);

        auto *proto = dynamic_cast<OSDictionary *>(dev.props[kIOPropertyProtocolCharacteristicsKey]);
        assert(proto != nullptr);
        assert(strOf(proto, kIOPropertyPhysicalInterconnectLocationKey) == "Internal");
        assert(strOf(proto, kIOPropertyPhysicalInterconnectTypeKey) == "PCI-Express");

        auto *dc = dynamic_cast<OSDictionary *>(dev.props[kIOPropertyDeviceCharacteristicsKey]);
        assert(dc != nullptr);
        assert(strOf(dc, kIOPropertyMediumTypeKey) == "Solid State");
        assert(strOf(dc, kIOPropertyVendorNameKey) == "Gaokun3");
        assert(strOf(dc, kIOPropertyProductNameKey) == "YMTC PC300-512GB-B");
        assert(strOf(dc, kIOPropertyProductRevisionLevelKey) == "HPS0200");
        assert(strOf(dc, kIOPropertyProductSerialNumberKey) == "YM202600012345");
        // Phase 2: NVMe SMART Capable + IOCFPlugInTypes advertised ONLY on internal NVMe with SMART enabled.
        assert(dev.props[GaokunNvmeSmart::kPropNvmeSmartCapable] == kOSBooleanTrue);
        auto *plugs = dynamic_cast<OSDictionary *>(dev.props[GaokunNvmeSmart::kPropCfPlugInTypes]);
        assert(plugs != nullptr);
        assert(strOf(plugs, GaokunNvmeSmart::kSmartPlugInTypeUuid) == GaokunNvmeSmart::kSmartPlugInName);
        // newUserClient routes type=0xc to SMART UC and forwards non-0xc to super::newUserClient!
        gSmartUcOpens = 0u;
        IOUserClient *uc = nullptr;
        assert(dev.newUserClient(reinterpret_cast<task_t>(0x1), nullptr, 0x0Cu, nullptr, &uc) == kIOReturnSuccess);
        assert(uc == &gFakeSmartUc && gSmartUcOpens == 1u && gLastSmartUcType == 0x0Cu && dev.superNewUserClientCalls == 0u);
        uc = nullptr;
        assert(dev.newUserClient(reinterpret_cast<task_t>(0x1), nullptr, 0x0Cu, &uc) == kIOReturnSuccess);
        assert(uc == &gFakeSmartUc && gSmartUcOpens == 2u && gLastSmartUcType == 0x0Cu && dev.superNewUserClientCalls == 0u);
        assert(dev.newUserClient(reinterpret_cast<task_t>(0x1), nullptr, 0u, nullptr, &uc) == kIOReturnUnsupported);
        assert(dev.superNewUserClientCalls == 1u && dev.lastSuperUcType == 0u && gSmartUcOpens == 2u);
        assert(dev.newUserClient(reinterpret_cast<task_t>(0x1), nullptr, 1u, &uc) == kIOReturnUnsupported);
        assert(dev.superNewUserClientCalls == 2u && dev.lastSuperUcType == 1u && gSmartUcOpens == 2u);
        dev.free();
    }
    assert(gLiveObjects == baseLive);

    // 1b. Internal NVMe with gaokun-nvme-smart=0 rollback (smartEnabled=false):
    //     MUST omit NVMe SMART Capable + IOCFPlugInTypes and forward type=0xc to super (refused)!
    {
        GaokunNvme::Report r{};
        r.blocks = 1048576ULL;
        r.sector = 512U;
        r.writeEnable = true;
        GaokunNvmeBlock dev;
        assert(dev.configure(r, true, false));
        assert(!dev.isSmartExposed());
        assert(dev.props.find(GaokunNvmeSmart::kPropNvmeSmartCapable) == dev.props.end());
        assert(dev.props.find(GaokunNvmeSmart::kPropCfPlugInTypes) == dev.props.end());
        gSmartUcOpens = 0u;
        IOUserClient *uc = nullptr;
        assert(dev.newUserClient(reinterpret_cast<task_t>(0x1), nullptr, 0x0Cu, nullptr, &uc) == kIOReturnUnsupported);
        assert(gSmartUcOpens == 0u && dev.superNewUserClientCalls == 1u && dev.lastSuperUcType == 0x0Cu);
        dev.free();
    }
    assert(gLiveObjects == baseLive);

    // 2. Empty model/firmware/serial on internal NVMe uses safe fallbacks and omits empty Serial Number
    {
        GaokunNvme::Report r{};
        r.blocks = 2048ULL;
        r.sector = 512U;

        GaokunNvmeBlock dev;
        assert(dev.configure(r, true));
        assert(strcmp(dev.getProductString(), "Gaokun3 NVMe") == 0);
        assert(strcmp(dev.getRevisionString(), "1.0") == 0);

        auto *proto = dynamic_cast<OSDictionary *>(dev.props[kIOPropertyProtocolCharacteristicsKey]);
        assert(proto != nullptr);
        assert(strOf(proto, kIOPropertyPhysicalInterconnectLocationKey) == "Internal");
        assert(strOf(proto, kIOPropertyPhysicalInterconnectTypeKey) == "PCI-Express");

        auto *dc = dynamic_cast<OSDictionary *>(dev.props[kIOPropertyDeviceCharacteristicsKey]);
        assert(dc != nullptr);
        assert(strOf(dc, kIOPropertyMediumTypeKey) == "Solid State");
        assert(strOf(dc, kIOPropertyProductNameKey) == "Gaokun3 NVMe");
        assert(strOf(dc, kIOPropertyProductRevisionLevelKey) == "1.0");
        assert(dc->getObject(kIOPropertyProductSerialNumberKey) == nullptr);
        dev.free();
    }
    assert(gLiveObjects == baseLive);

    // 3. USB Shared.raw virtual disk (isInternalNvme=false) with USB model string:
    //    preserves Internal location policy, omits PCI-Express and Solid State/Identify characteristics.
    {
        GaokunNvme::Report r{};
        r.blocks = 75497472ULL;
        r.sector = 512U;
        r.writeEnable = true;
        strlcpy(r.model, "Gaokun3 USB ExFAT (usb0-c0)", sizeof(r.model));
        // Even if firmware/serial buffers were non-empty, non-NVMe devices must not expose them.
        strlcpy(r.serial, "SHOULD_NOT_SHOW", sizeof(r.serial));
        strlcpy(r.firmware, "IGN9999", sizeof(r.firmware));

        GaokunNvmeBlock dev;
        // Even if smartEnabled=true were passed for USB, isInternalNvme=false MUST block SMART exposure!
        assert(dev.configure(r, false, true));
        assert(!dev.isSmartExposed());
        assert(strcmp(dev.getProductString(), "Gaokun3 USB ExFAT (usb0-c0)") == 0);
        assert(strcmp(dev.getRevisionString(), "1.0") == 0);

        auto *proto = dynamic_cast<OSDictionary *>(dev.props[kIOPropertyProtocolCharacteristicsKey]);
        assert(proto != nullptr);
        assert(strOf(proto, kIOPropertyPhysicalInterconnectLocationKey) == "Internal");
        assert(proto->getObject(kIOPropertyPhysicalInterconnectTypeKey) == nullptr);
        assert(dev.props.find(kIOPropertyDeviceCharacteristicsKey) == dev.props.end());
        assert(dev.props.find(GaokunNvmeSmart::kPropNvmeSmartCapable) == dev.props.end());
        assert(dev.props.find(GaokunNvmeSmart::kPropCfPlugInTypes) == dev.props.end());
        gSmartUcOpens = 0u;
        IOUserClient *uc = nullptr;
        assert(dev.newUserClient(reinterpret_cast<task_t>(0x1), nullptr, 0x0Cu, nullptr, &uc) == kIOReturnUnsupported);
        assert(gSmartUcOpens == 0u && dev.superNewUserClientCalls == 1u);
        dev.free();
    }
    assert(gLiveObjects == baseLive);

    // 4. USB Shared.raw with zero-initialized report (isInternalNvme=false)
    {
        GaokunNvme::Report r{};
        r.blocks = 2048ULL;
        r.sector = 512U;

        GaokunNvmeBlock dev;
        assert(dev.configure(r, false));
        assert(strcmp(dev.getProductString(), "Gaokun3 NVMe") == 0);
        assert(strcmp(dev.getRevisionString(), "1.0") == 0);

        auto *proto = dynamic_cast<OSDictionary *>(dev.props[kIOPropertyProtocolCharacteristicsKey]);
        assert(proto != nullptr);
        assert(strOf(proto, kIOPropertyPhysicalInterconnectLocationKey) == "Internal");
        assert(proto->getObject(kIOPropertyPhysicalInterconnectTypeKey) == nullptr);
        assert(dev.props.find(kIOPropertyDeviceCharacteristicsKey) == dev.props.end());
        dev.free();
    }
    assert(gLiveObjects == baseLive);

    // 5. Real GaokunNvmeBlock::serve() split-phase non-blocking SMART scheduling:
    //    - Timing Case 1: Pre-queued read runs BEFORE SMART submits (0 ms extra wait!).
    //    - Timing Case 2a: Read arriving while SMART CQE is delayed 250 ms completes
    //      immediately on SQ1 with 0 ms SMART wait, then CQE is reaped cleanly at 250 ms.
    //    - Timing Case 2b: Read arriving while SMART times out at 300 ms completes
    //      immediately on SQ1; timeout latches faulted permanently while media stays
    //      online, subsequent read succeeds, and late DMA to page 1 + 0x800 never touches page 2.
    //    - USB NoopSmartPoller performs zero SMART submit/reap calls.
    {
        struct SimBus {
            uint32_t pages[16 * 1024]{};
            uint8_t  smartPayload[512]{};
            bool     timeoutMode = false;
            bool     pendingCqe = false;
            unsigned pendingSlot = 0u;
            uint32_t pendingPhase = 0u;
            uint16_t pendingCid = 0u;
            uint64_t lastPrp1 = 0ULL;
            uint32_t adminSeqSeen = 8u;
            unsigned spinCalls = 0u;
            unsigned pauseCalls = 0u;

            void sync(uint32_t *p, unsigned bytes) {
                if (p == pages + 1536U && bytes >= 512U && !pendingCqe) {
                    // Post-CQE sync makes payload visible.
                }
            }
            void spin() { ++spinCalls; }
            void pause() { ++pauseCalls; }
            uint32_t read(unsigned) const { return 0u; }
            void write(unsigned off, uint32_t val) {
                if (off == 0x1000u) {
                    const unsigned idx = adminSeqSeen++;
                    const unsigned slot = idx & 15U;
                    assert(val == ((idx + 1U) & 15U));
                    const uint32_t *sq = pages + slot * 16U;
                    uint32_t *cq = pages + 1024U + slot * 4U;
                    const uint32_t phase = 1U ^ ((idx >> 4) & 1U);
                    const uint16_t cid = static_cast<uint16_t>(sq[0] >> 16);
                    lastPrp1 = sq[6] | (uint64_t(sq[7]) << 32);
                    // Initially NOT ready (simulating slow/delayed or timed-out Admin CQE).
                    cq[3] = ((phase ^ 1U) << 16) | cid;
                    pendingCqe = !timeoutMode;
                    pendingSlot = slot;
                    pendingPhase = phase;
                    pendingCid = cid;
                }
            }
            void deliverDelayedCqe() {
                assert(pendingCqe);
                memcpy(pages + 1536U, smartPayload, 512U);
                uint32_t *cq = pages + 1024U + pendingSlot * 4U;
                cq[0] = cq[1] = cq[2] = 0U;
                cq[3] = (pendingPhase << 16) | pendingCid;
                pendingCqe = false;
            }
        };
        struct SplitQueue : GaokunNvme::Queue<SimBus> {
            uint8_t readBuf[512]{};
            bool stopOnLba99 = false;
            std::vector<std::string> *events = nullptr;
            uint64_t *nowUs = nullptr;
            unsigned readCalls = 0u;
            SplitQueue(SimBus &b, GaokunNvme::Report &rep, uint32_t *pgs,
                       std::vector<std::string> *ev, uint64_t *clk)
                : GaokunNvme::Queue<SimBus>{b, rep, pgs}, events(ev), nowUs(clk) {}
            const char *readImage(uint64_t lba, uint64_t, const uint8_t **src, unsigned &n) {
                if (stopOnLba99 && lba == 99ULL) return "test-exit";
                ++readCalls;
                events->push_back("READ:" + std::to_string(lba) + "@" + std::to_string(*nowUs / 1000ULL));
                *src = readBuf;
                n = 1u;
                return nullptr;
            }
        };
        struct SplitSmartPoller {
            GaokunNvmeBlock *dev = nullptr;
            SimBus *bus = nullptr;
            SplitQueue *sq = nullptr;
            IOMemoryDescriptor *desc = nullptr;
            std::vector<std::string> *events = nullptr;
            uint64_t *nowUs = nullptr;
            GaokunNvmeSmart::PollState state{};
            int32_t lastCompDeciC = -32768;
            unsigned submits = 0u;
            unsigned okReaps = 0u;
            unsigned readCompletions = 0u;
            bool enqueuedInFlightRead1 = false;
            bool enqueuedInFlightRead2 = false;
            bool enqueuedPostFaultRead = false;
            bool enqueuedStop = false;
            uint64_t inFlightRead1DoneMs = UINT64_MAX;
            uint64_t inFlightRead2DoneMs = UINT64_MAX;

            static void onReadDone(void *target, void *param, IOReturn st, uint64_t bytes) {
                auto *self = static_cast<SplitSmartPoller *>(target);
                assert(st == kIOReturnSuccess && bytes == 512ULL);
                ++self->readCompletions;
                const uintptr_t tag = reinterpret_cast<uintptr_t>(param);
                if (tag == 10u) self->inFlightRead1DoneMs = *self->nowUs / 1000ULL;
                if (tag == 20u) self->inFlightRead2DoneMs = *self->nowUs / 1000ULL;
            }
            static void onIgnore(void *, void *, IOReturn, uint64_t) {}

            bool inFlight() const { return state.inFlight(); }
            bool dueNow() const { return state.due(*nowUs); }

            void sleep(IOLock *, void *) {
                bool mediaOnline = false;
                assert(dev->reportMediaState(&mediaOnline, nullptr) == kIOReturnSuccess && mediaOnline);
                const uint32_t ms = state.sleepMs(*nowUs);
                if (state.inFlight()) {
                    assert(ms == GaokunNvmeSmart::kSmartInFlightSleepMs);
                    if (submits == 1u) {
                        if (!enqueuedInFlightRead1) {
                            // Timing Case 2a: read arrives immediately while SMART #1 is in-flight!
                            // Zero sleep elapsed (*nowUs unchanged -> 0 ms SMART wait!).
                            enqueuedInFlightRead1 = true;
                            IOStorageCompletion c{this, &onReadDone, reinterpret_cast<void *>(10u)};
                            assert(dev->doAsyncReadWrite(desc, 10ULL, 1ULL, nullptr, &c) == kIOReturnSuccess);
                            return;
                        }
                        *nowUs += uint64_t(ms) * 1000ULL;
                        if (*nowUs - state.pending.submittedUs == 250000ULL) {
                            bus->deliverDelayedCqe();
                        }
                        return;
                    }
                    if (submits == 2u) {
                        if (!enqueuedInFlightRead2) {
                            // Timing Case 2b: read arrives immediately while SMART #2 (will timeout) is in-flight!
                            enqueuedInFlightRead2 = true;
                            IOStorageCompletion c{this, &onReadDone, reinterpret_cast<void *>(20u)};
                            assert(dev->doAsyncReadWrite(desc, 20ULL, 1ULL, nullptr, &c) == kIOReturnSuccess);
                            return;
                        }
                        *nowUs += uint64_t(ms) * 1000ULL;
                        return;
                    }
                }
                if (!state.active()) {
                    assert(ms == 0u);
                    if (!enqueuedPostFaultRead) {
                        enqueuedPostFaultRead = true;
                        IOStorageCompletion c{this, &onReadDone, reinterpret_cast<void *>(30u)};
                        assert(dev->doAsyncReadWrite(desc, 30ULL, 1ULL, nullptr, &c) == kIOReturnSuccess);
                        return;
                    }
                    assert(!enqueuedStop);
                    enqueuedStop = true;
                    sq->stopOnLba99 = true;
                    IOStorageCompletion c{this, &onIgnore, nullptr};
                    assert(dev->doAsyncReadWrite(desc, 99ULL, 1ULL, nullptr, &c) == kIOReturnSuccess);
                    return;
                }
                // Waiting for next 10 s poll interval -> jump simulated clock to nextPollUs!
                assert(ms > 0u);
                *nowUs += uint64_t(ms) * 1000ULL;
            }

            void submit(SplitQueue &q) {
                if (!state.due(*nowUs)) return;
                if (submits == 1u) bus->timeoutMode = true; // 2nd SMART command will time out at 300 ms
                const auto rc = q.submitSmartLog(state.pending, *nowUs);
                assert(rc == GaokunNvmeSmart::ReadStatus::Pending);
                ++submits;
                events->push_back("SMART_SUBMIT:" + std::to_string(submits) + "@" + std::to_string(*nowUs / 1000ULL));
            }

            void reap(SplitQueue &q) {
                if (!state.inFlight()) return;
                uint8_t raw[GaokunNvmeSmart::kSmartBytes]{};
                uint32_t cqe = 0u;
                const auto rc = q.reapSmartLog(state.pending, *nowUs, raw, &cqe);
                if (rc == GaokunNvmeSmart::ReadStatus::Pending) return;
                const bool halted = state.noteResult(rc, *nowUs);
                if (rc == GaokunNvmeSmart::ReadStatus::Ok) {
                    ++okReaps;
                    GaokunNvmeSmart::SmartSample s{};
                    assert(GaokunNvmeSmart::parseSmartLog(raw, *nowUs, s));
                    lastCompDeciC = s.compositeDeciC;
                    events->push_back("SMART_REAP:OK@" + std::to_string(*nowUs / 1000ULL));
                } else {
                    assert(rc == GaokunNvmeSmart::ReadStatus::Timeout && halted && state.faulted);
                    events->push_back("SMART_REAP:TIMEOUT@" + std::to_string(*nowUs / 1000ULL));
                }
            }
        };

        SimBus bus{};
        // Populate SMART payload with Composite = 314 K (41.0 C).
        bus.smartPayload[1] = uint8_t(314u & 0xFFu);
        bus.smartPayload[2] = uint8_t((314u >> 8) & 0xFFu);
        // Fill APFS page 2 with canary to prove SMART never writes to page 2.
        uint8_t page2Canary[4096];
        memset(page2Canary, 0xC3, sizeof(page2Canary));
        memcpy(bus.pages + 2048U, page2Canary, sizeof(page2Canary));

        GaokunNvme::Report r{};
        r.blocks = 2048ULL;
        r.sector = 512U;
        r.writeEnable = true;
        r.adminSeq = 8U;
        for (unsigned i = 0; i < 16U; ++i) r.dma[i] = 0x90000000ULL + uint64_t(i) * 4096ULL;

        GaokunNvmeBlock dev;
        assert(dev.configure(r, true));
        std::vector<std::string> events;
        uint64_t nowUs = 1000000ULL; // t = 1000 ms
        SplitQueue sq{bus, r, bus.pages, &events, &nowUs};
        IOMemoryDescriptor desc{};
        SplitSmartPoller sp{&dev, &bus, &sq, &desc, &events, &nowUs};
        sp.state.enabled = true;
        sp.state.nextPollUs = 0ULL; // SMART is ALREADY due at t = 1000 ms!

        // Timing Case 1: Pre-queue read LBA 0 BEFORE serve() starts!
        IOStorageCompletion preRead{&sp, &SplitSmartPoller::onReadDone, reinterpret_cast<void *>(0u)};
        assert(dev.doAsyncReadWrite(&desc, 0ULL, 1ULL, nullptr, &preRead) == kIOReturnSuccess);

        uint32_t reqs = 0u;
        uint64_t rBytes = 0ULL, wBytes = 0ULL;
        const char *exitWhy = dev.serve(sq, reqs, rBytes, wBytes, &sp);
        assert(exitWhy && strcmp(exitWhy, "test-exit") == 0);

        // Verify exact non-blocking sequence & 0 ms read latency!
        assert(events.size() == 8u);
        assert(events[0] == "READ:0@1000");                // Pre-queued read ran BEFORE SMART submit (0 ms wait)!
        assert(events[1] == "SMART_SUBMIT:1@1000");        // SMART #1 submitted only once queue went idle
        assert(events[2] == "READ:10@1000");               // Read during 250 ms delayed SMART ran at t=1000 (0 ms wait)!
        assert(events[3] == "SMART_REAP:OK@1250");         // Delayed 250 ms CQE reaped cleanly
        assert(events[4] == "SMART_SUBMIT:2@11250");       // SMART #2 submitted 10 s later when idle
        assert(events[5] == "READ:20@11250");              // Read during timing-out SMART ran at t=11250 (0 ms wait)!
        assert(events[6] == "SMART_REAP:TIMEOUT@11550");   // Monotonic 300 ms timeout latched faulted
        assert(events[7] == "READ:30@11550");              // Post-fault SQ1 read succeeded cleanly!
        assert(sp.inFlightRead1DoneMs == 1000ULL && sp.inFlightRead2DoneMs == 11250ULL);
        assert(sp.submits == 2u && sp.okReaps == 1u && sp.lastCompDeciC == 410);
        assert(sp.state.faulted && !sp.state.active() && !sp.state.inFlight());
        assert(sp.readCompletions == 4u && sq.readCalls == 4u && rBytes == 4ULL * 512ULL);
        assert(bus.spinCalls == 0u && bus.pauseCalls == 0u);
        // Simulate late SMART DMA arriving into quarantined page 1 + 0x800 after timeout:
        assert(bus.lastPrp1 == r.dma[1] + GaokunNvmeSmart::kSmartDmaOffset);
        memset(bus.pages + 1536U, 0xEE, GaokunNvmeSmart::kSmartBytes);
        assert(memcmp(bus.pages + 2048U, page2Canary, sizeof(page2Canary)) == 0);

        // USB NoopSmartPoller performs zero SMART submit/reap calls and never wakes on idle deadline.
        GaokunNvmeBlock::NoopSmartPoller noop{};
        assert(!noop.inFlight() && !noop.dueNow());
        noop.submit(sq);
        noop.reap(sq);
        assert(bus.adminSeqSeen == 10u);
        dev.free();
    }
    assert(gLiveObjects == baseLive);

    // 6. Real 2-thread IOLockWakeup preemption proof: while serve() is sleeping on an
    //    in-flight SMART command (which never completes for 300 ms), a read enqueued from
    //    a concurrent thread wakes serve() instantaneously via IOLockWakeup and finishes in < 50 ms!
    {
        struct RealWakeQueue {
            GaokunNvme::Report &r;
            uint8_t buf[512]{};
            bool stop = false;
            const char *flush() { return nullptr; }
            const char *write(uint64_t, unsigned, const void *) { return nullptr; }
            const char *readImage(uint64_t lba, uint64_t, const uint8_t **src, unsigned &n) {
                if (stop && lba == 99ULL) return "wake-exit";
                *src = buf;
                n = 1u;
                return nullptr;
            }
        };
        struct ThreadedSmartPoller {
            std::atomic<bool> submitted{false};
            bool pending = false;
            bool inFlight() const { return pending; }
            bool dueNow() const { return !pending && !submitted.load(std::memory_order_acquire); }
            void sleep(IOLock *l, void *) { IOLockSleepMs(l, 200u); }
            void submit(RealWakeQueue &) {
                pending = true;
                submitted.store(true, std::memory_order_release);
            }
            void reap(RealWakeQueue &) {} // stays in-flight to prove IOLockWakeup preempts sleep!
        };
        GaokunNvme::Report r{};
        r.blocks = 2048ULL;
        r.sector = 512U;
        r.writeEnable = true;
        GaokunNvmeBlock dev;
        assert(dev.configure(r, true));
        // Enable real std::mutex/std::condition_variable on dev's IOLock!
        struct LockAccess : GaokunNvmeBlock {
            void enableCv() { lock->useRealCv = true; }
        };
        static_cast<LockAccess *>(&dev)->enableCv();

        RealWakeQueue rq{r};
        ThreadedSmartPoller tp{};
        uint32_t reqs = 0u;
        uint64_t rBytes = 0ULL, wBytes = 0ULL;
        const char *exitWhy = nullptr;
        std::thread worker([&]() {
            exitWhy = dev.serve(rq, reqs, rBytes, wBytes, &tp);
        });
        while (!tp.submitted.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        std::this_thread::sleep_for(std::chrono::milliseconds(5));

        std::atomic<bool> readDone{false};
        IOMemoryDescriptor desc{};
        struct DoneCb {
            static void run(void *t, void *, IOReturn st, uint64_t bytes) {
                assert(st == kIOReturnSuccess && bytes == 512ULL);
                static_cast<std::atomic<bool> *>(t)->store(true, std::memory_order_release);
            }
            static void ignore(void *, void *, IOReturn, uint64_t) {}
        };
        const auto tStart = std::chrono::steady_clock::now();
        IOStorageCompletion c{&readDone, &DoneCb::run, nullptr};
        assert(dev.doAsyncReadWrite(&desc, 5ULL, 1ULL, nullptr, &c) == kIOReturnSuccess);
        while (!readDone.load(std::memory_order_acquire))
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        const auto elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - tStart).count();
        assert(elapsedMs < 80); // Woke immediately via IOLockWakeup, did NOT wait 200 ms!

        rq.stop = true;
        IOStorageCompletion stopC{nullptr, &DoneCb::ignore, nullptr};
        assert(dev.doAsyncReadWrite(&desc, 99ULL, 1ULL, nullptr, &stopC) == kIOReturnSuccess);
        worker.join();
        assert(exitWhy && strcmp(exitWhy, "wake-exit") == 0 && rBytes == 512ULL);
        dev.free();
    }
    assert(gLiveObjects == baseLive);
    puts("PASS GaokunNvmeBlock.h ASan/UBSan SSD/PCIe/Identify + split-phase non-blocking SMART + USB isolation");
    return 0;
}
"""


class TestNvmeBlockProps(unittest.TestCase):
    def test_nvme_block_properties_under_asan(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            for rel, body in STUBS.items():
                p = stubs / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(body)
            for name in ("GaokunNvmeApst.h", "GaokunNvmeSmart.h", "GaokunNvme.h", "GaokunNvmeBlock.h"):
                (stubs / name).write_text((ROOT / "board/gaokun3/native" / name).read_text())
            src = work / "test_nvme_props.cpp"
            src.write_text(HARNESS)
            exe = work / "test_nvme_props"
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", stubs,
                    src, "-o", exe,
                ],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_nvme_smart_boot_arg_whitelist(self):
        self.assertIn("gaokun-nvme-smart", package.EXPERIMENTS)
        self.assertNotIn("gaokun-nvme-smart", package.effective(""))
        self.assertEqual(package.effective("gaokun-nvme-smart=0")["gaokun-nvme-smart"], "0")
        self.assertEqual(package.effective("gaokun-nvme-smart=1")["gaokun-nvme-smart"], "1")
        for bad in ("gaokun-nvme-smart=2", "gaokun-nvme-smart=-1", "gaokun-nvme-smart=yes"):
            with self.assertRaises(ValueError):
                package.effective(bad)

    def test_nvme_apst_boot_arg_whitelist_and_daily_zero_growth(self):
        self.assertIn("gk-nvme-apst", package.EXPERIMENTS)
        self.assertNotIn("gk-nvme-apst", package.effective(""))
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text()
        self.assertNotIn("gk-nvme-apst", daily)
        self.assertEqual(package.effective("gk-nvme-apst=0")["gk-nvme-apst"], "0")
        self.assertEqual(package.effective("gk-nvme-apst=1")["gk-nvme-apst"], "1")
        for bad in ("gk-nvme-apst=2", "gk-nvme-apst=-1", "gk-nvme-apst=yes"):
            with self.assertRaises(ValueError):
                package.effective(bad)
        install_text = (ROOT / "tools/_lib/device_install.py").read_text()
        self.assertIn("NVME_APST", install_text)
        self.assertIn('b"gk-nvme-apst\\0"', install_text)
        self.assertIn('b"GaokunNvmeApst\\0"', install_text)


if __name__ == "__main__":
    unittest.main()
