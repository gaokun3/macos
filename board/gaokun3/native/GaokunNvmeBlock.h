// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunNvme.h"
#include <IOKit/storage/IOBlockStorageDevice.h>
#include "NativeIntegrity.h"
#include <IOKit/IOLocks.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <libkern/c++/OSString.h>

#if GK3_MAIN
#include "GaokunSleepIo.h"
#include "GaokunNap.h"
extern "C" int gaokun_flush_check(void);
static GaokunNap gNap = {};
static GaokunSleepIo gSleepIo = {};
static void gaokun_pause_dispatch();
static bool gaokun_flush_begin();
static void gaokun_flush_end(bool);
#endif

class GaokunNvmeBlock : public IOBlockStorageDevice {
    OSDeclareDefaultStructors(GaokunNvmeBlock)
    enum class Op : uint8_t { Read, Write, Flush };
    struct Request {
        IOMemoryDescriptor *buffer;
        IOStorageCompletion completion;
        uint64_t block, count;
        Request *next;
        Op op;
        bool finished, success;
    };
    IOLock *lock = nullptr;
    Request *head = nullptr, *tail = nullptr;
    uint64_t capacity = 0;
    uint32_t sector = 0;
    bool online = false, rwEnabled = false, smartExposed = false;
    char model[41] = {};
    char firmware[9] = {};
    uint8_t writeScratch[8192] = {};
    thread_t worker = THREAD_NULL;

    void enqueueNvmeRequest(Request *req) {
#if GK3_MAIN
        gSleepIo.accept();
#endif
        if (tail) tail->next = req;
        else head = req;
        tail = req;
        IOLockWakeup(lock, &head, false);
    }

public:
    bool isSmartExposed() const { return smartExposed; }

    static IOReturn openSmartUserClient(GaokunNvmeBlock *provider, task_t owningTask,
                                        void *securityID, UInt32 type,
                                        OSDictionary *properties, IOUserClient **handler);

    bool configure(const GaokunNvme::Report &r, bool isInternalNvme, bool smartEnabled = false) {
        worker = current_thread();
        lock = IOLockAlloc();
        capacity = r.blocks;
        sector = r.sector;
        rwEnabled = r.writeEnable;
        memcpy(model, r.model, sizeof(model));
        model[sizeof(model) - 1] = 0;
        if (!model[0]) strlcpy(model, "Gaokun3 NVMe", sizeof(model));
        if (isInternalNvme) {
            memcpy(firmware, r.firmware, sizeof(firmware));
            firmware[sizeof(firmware) - 1] = 0;
        } else {
            firmware[0] = 0;
        }
        if (!firmware[0]) strlcpy(firmware, "1.0", sizeof(firmware));

        auto setStr = [](OSDictionary *dict, const char *key, const char *val) {
            if (!dict || !val || !val[0]) return false;
            auto *s = OSString::withCString(val);
            if (!s) return false;
            const bool ok = dict->setObject(key, s);
            s->release();
            return ok;
        };

        if (auto *proto = OSDictionary::withCapacity(isInternalNvme ? 2 : 1)) {
            const bool locOk = setStr(proto, kIOPropertyPhysicalInterconnectLocationKey,
                                      kIOPropertyInternalKey);
            if (isInternalNvme) {
                (void)setStr(proto, kIOPropertyPhysicalInterconnectTypeKey,
                             kIOPropertyPhysicalInterconnectTypePCIExpress);
            }
            if (locOk) setProperty(kIOPropertyProtocolCharacteristicsKey, proto);
            proto->release();
        }
        if (isInternalNvme) {
            if (auto *dev = OSDictionary::withCapacity(5)) {
                const bool ssdOk = setStr(dev, kIOPropertyMediumTypeKey,
                                          kIOPropertyMediumTypeSolidStateKey);
                (void)setStr(dev, kIOPropertyVendorNameKey, "Gaokun3");
                (void)setStr(dev, kIOPropertyProductNameKey, model);
                (void)setStr(dev, kIOPropertyProductRevisionLevelKey, firmware);
                if (r.serial[0])
                    (void)setStr(dev, kIOPropertyProductSerialNumberKey, r.serial);
                if (ssdOk) setProperty(kIOPropertyDeviceCharacteristicsKey, dev);
                dev->release();
            }
        }
        smartExposed = false;
        if (isInternalNvme && smartEnabled) {
            if (auto *plugIns = OSDictionary::withCapacity(1)) {
                if (setStr(plugIns, GaokunNvmeSmart::kSmartPlugInTypeUuid,
                           GaokunNvmeSmart::kSmartPlugInName)) {
                    setProperty(GaokunNvmeSmart::kPropCfPlugInTypes, plugIns);
                    setProperty(GaokunNvmeSmart::kPropNvmeSmartCapable, kOSBooleanTrue);
                    smartExposed = true;
                }
                plugIns->release();
            }
        }
#if GK3_SHARED_APFS
        if (r.espWritable) setProperty("GaokunEspWritable",kOSBooleanTrue);
#endif
        online = lock && capacity && sector && (4096 % sector == 0);
        return online;
    }

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           OSDictionary *properties, IOUserClient **handler) override {
        if (smartExposed && type == GaokunNvmeSmart::kSmartUserClientType) {
            return openSmartUserClient(this, owningTask, securityID, type, properties, handler);
        }
        return IOBlockStorageDevice::newUserClient(owningTask, securityID, type, properties, handler);
    }

    IOReturn newUserClient(task_t owningTask, void *securityID, UInt32 type,
                           IOUserClient **handler) override {
        if (smartExposed && type == GaokunNvmeSmart::kSmartUserClientType) {
            return openSmartUserClient(this, owningTask, securityID, type, nullptr, handler);
        }
        return IOBlockStorageDevice::newUserClient(owningTask, securityID, type, handler);
    }

    void free() override {
        if (lock) IOLockFree(lock);
        IOBlockStorageDevice::free();
    }

    IOReturn doEjectMedia() override { return kIOReturnUnsupported; }
    IOReturn doFormatMedia(UInt64) override { return kIOReturnNotWritable; }
    UInt32 doGetFormatCapacities(UInt64 *, UInt32) const override { return 0; }
    char *getVendorString() override { return const_cast<char *>("Gaokun3"); }
    char *getProductString() override { return model; }
    char *getRevisionString() override { return firmware; }
    char *getAdditionalDeviceInfoString() override {
        return const_cast<char *>(rwEnabled ? (GK3_SHARED_APFS ? "NVMe APFS" : "NVMe p9-RW") : "NVMe RO");
    }
    IOReturn reportBlockSize(UInt64 *v) override { *v = sector; return kIOReturnSuccess; }
    IOReturn reportMaxValidBlock(UInt64 *v) override { *v = capacity - 1; return kIOReturnSuccess; }
    IOReturn reportMediaState(bool *v, bool *changed) override {
        IOLockLock(lock);
        *v = online;
        IOLockUnlock(lock);
        if (changed) *changed = false;
        return kIOReturnSuccess;
    }
    IOReturn reportEjectability(bool *v) override { *v = false; return kIOReturnSuccess; }
    IOReturn reportRemovability(bool *v) override { *v = false; return kIOReturnSuccess; }
    IOReturn reportWriteProtection(bool *v) override { *v = !rwEnabled; return kIOReturnSuccess; }
    IOReturn getWriteCacheState(bool *v) override { *v = false; return kIOReturnSuccess; }
    IOReturn setWriteCacheState(bool) override { return kIOReturnUnsupported; }

#if GK3_MAIN
private:
    // Device-owned storage remains valid if the caller times out. The
    // worker completes and releases the drain count under this same lock.
    Request sleepFlush = {};
public:
    bool postSleepFlush() {
        if (!rwEnabled || current_thread()==worker) return false;
        IOLockLock(lock);
        const bool ok=online && !head && gSleepIo.drain.idle() && !gaokun_flush_check();
        if (ok) {
            sleepFlush={nullptr, {}, 0, 0, nullptr, Op::Flush, false, false};
            enqueueNvmeRequest(&sleepFlush);
        }
        IOLockUnlock(lock);
        return ok;
    }
#endif

    IOReturn doSynchronizeCache() override {
        if (!rwEnabled) return kIOReturnSuccess;
        if (current_thread() == worker) return kIOReturnNotReady;
        Request req = {nullptr, {}, 0, 0, nullptr, Op::Flush, false, false};
        IOLockLock(lock);
        if (!online) { IOLockUnlock(lock); return kIOReturnNotReady; }
        enqueueNvmeRequest(&req);
        while (!req.finished) IOLockSleep(lock, &req, THREAD_UNINT);
        IOLockUnlock(lock);
        return req.success ? kIOReturnSuccess : kIOReturnIOError;
    }

    IOReturn doSynchronize(UInt64, UInt64, IOOptionBits) override {
        return doSynchronizeCache();
    }

    IOReturn doAsyncReadWrite(IOMemoryDescriptor *buffer, UInt64 block, UInt64 count,
                              IOStorageAttributes *, IOStorageCompletion *done) override {
        uint64_t lba = 0;
        if (!buffer || !done || !done->action || !GaokunNvme::mapRead(0, capacity, block, count, lba) ||
            count > buffer->getLength() / sector)
            return kIOReturnBadArgument;

        const IODirection dir = buffer->getDirection();
        Op op = Op::Read;
        if (dir == kIODirectionOut) {
            if (!rwEnabled || !GaokunNvme::writeAllowed(reportSnapshot(), lba, count))
                return kIOReturnNotWritable;
            op = Op::Write;
        } else if (dir != kIODirectionIn) {
            return kIOReturnBadArgument;
        }

        auto *req = static_cast<Request *>(IOMalloc(sizeof(Request)));
        if (!req) return kIOReturnNoMemory;
        *req = {buffer, *done, lba, count, nullptr, op, false, false};
        buffer->retain();
        IOLockLock(lock);
        if (!online) {
            IOLockUnlock(lock);
            buffer->release();
            IOFree(req, sizeof(Request));
            return kIOReturnNotReady;
        }
        enqueueNvmeRequest(req);
        IOLockUnlock(lock);
        return kIOReturnSuccess;
    }

    const GaokunNvme::Report &reportSnapshot() const;

    void wakeWorker() {
        if (!lock) return;
        IOLockLock(lock);
        if (online) IOLockWakeup(lock, &head, true);
        IOLockUnlock(lock);
    }

    struct NoopSmartPoller {
        static bool inFlight() { return false; }
        static bool dueNow() { return false; }
        static void sleep(IOLock *l, void *ev) { IOLockSleep(l, ev, THREAD_UNINT); }
        template <typename Q>
        static void submit(Q &) {}
        template <typename Q>
        static void reap(Q &) {}
    };

    template <typename QueueT, typename SmartPoller = NoopSmartPoller>
    const char *serve(QueueT &q, uint32_t &requests,
                      uint64_t &readBytes, uint64_t &writeBytes,
                      SmartPoller *smart = nullptr, bool internal = false) {
#if !GK3_MAIN
        (void)internal;
#endif
        const char *failure = nullptr;
        for (;;) {
            if (smart && !failure && smart->inFlight()) smart->reap(q);
            IOLockLock(lock);
            while (!head && online) {
                if (smart && !failure) {
                    if (smart->inFlight()) {
                        // Sleep at 1 ms cadence while Admin SMART CQE is in-flight;
                        // enqueueNvmeRequest() wakes us instantaneously via IOLockWakeup.
                        smart->sleep(lock, &head);
                        break;
                    }
                    if (smart->dueNow()) {
                        // Submit strictly when SQ1 queue is idle (O(1), zero sleeps).
                        IOLockUnlock(lock);
                        smart->submit(q);
                        IOLockLock(lock);
                        continue;
                    }
                    smart->sleep(lock, &head);
                } else {
                    IOLockSleep(lock, &head, THREAD_UNINT);
                }
            }
            Request *req = head;
            if (!req) {
                if (!online) {
                    IOLockUnlock(lock);
                    return failure;
                }
                IOLockUnlock(lock);
                continue;
            }
#if GK3_MAIN
            const unsigned sleepOp = req->op == Op::Read ? 1u : req->op == Op::Write ? 2u : 3u;
#endif
            head = req->next;
            if (!head) tail = nullptr;
            IOLockUnlock(lock);

#if GK3_MAIN
            if (gSleepIo.drain.armed()) gaokun_pause_dispatch();
            gSleepIo.begin(sleepOp);
#endif
            if (req->op == Op::Flush) {
#if GK3_MAIN
                const bool probe = internal && !failure && gSleepIo.drain.flushTicket() && gaokun_flush_begin();
#endif
                if (!failure) failure = q.flush();
#if GK3_MAIN
                if (internal && !failure) gNap.flushed();
                if (probe) gaokun_flush_end(!failure);
#endif
                IOLockLock(lock);
                if (failure) online = false;
                req->success = !failure;
#if GK3_MAIN
                gSleepIo.finish(sleepOp, !failure);
#endif
                req->finished = true;
                IOLockWakeup(lock, req, false);
                IOLockUnlock(lock);
                continue;
            }

            __atomic_add_fetch(&requests, 1U, __ATOMIC_RELAXED);
            uint64_t offset = 0;
            if (req->op == Op::Read) {
                while (!failure && req->count) {
                    const uint8_t *source=nullptr;
                    unsigned n=0;
                    failure=GkImages::read(q,req->block,req->count,&source,n);
                    if (failure) break;
                    const unsigned length=n*sector;
                    if (!source || !length || req->buffer->writeBytes(offset,source,length)!=length) {
                        failure="copy-error";
                        break;
                    }
                    offset += length;
                    req->block += n;
                    req->count -= n;
                    __atomic_add_fetch(&readBytes, length, __ATOMIC_RELAXED);
                }
            } else {
                const unsigned maxWrite = (q.r.fast ? 8192 : 4096) / sector;
                while (!failure && req->count) {
                    const unsigned n = req->count > maxWrite ? maxWrite : unsigned(req->count);
                    const unsigned length = n * sector;
                    if (req->buffer->readBytes(offset, writeScratch, length) != length) {
                        failure = "copy-error";
                        break;
                    }
#if GK3_MAIN
                    if (internal) gNap.writeStarted();
#endif
                    failure = q.write(req->block, n, writeScratch);
                    if (failure) break;
                    offset += length;
                    req->block += n;
                    req->count -= n;
                    __atomic_add_fetch(&writeBytes, length, __ATOMIC_RELAXED);
                }
            }
            // A blocked FAT metadata update is a request failure only. Do not
            // take the shared NVMe (including the root filesystem) offline.
            const bool denied=failure && !strcmp(failure,"read-only");
            if (failure && !denied) {
                IOLockLock(lock);
                online = false;
                IOLockUnlock(lock);
            }
            const auto done = req->completion;
            req->buffer->release();
            IOFree(req, sizeof(Request));
            const IOReturn st = !failure ? kIOReturnSuccess :
                                (strcmp(failure, "read-only") == 0 ? kIOReturnNotWritable : kIOReturnIOError);
            if (denied) failure=nullptr;
            done.action(done.target, done.parameter, st, offset);
#if GK3_MAIN
            gSleepIo.finish(sleepOp, st == kIOReturnSuccess);
#endif
        }
    }
};
