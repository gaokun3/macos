// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "GaokunNvme.h"
#include <IOKit/storage/IOBlockStorageDevice.h>
#include "NativeIntegrity.h"
#include <IOKit/IOLocks.h>
#include <IOKit/storage/IOStorageDeviceCharacteristics.h>
#include <libkern/c++/OSString.h>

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
    bool online = false, rwEnabled = false;
    char model[41] = {};
    uint8_t writeScratch[8192] = {};
    thread_t worker = THREAD_NULL;

    void enqueueNvmeRequest(Request *req) {
        if (tail) tail->next = req;
        else head = req;
        tail = req;
        IOLockWakeup(lock, &head, false);
    }

public:
    bool configure(const GaokunNvme::Report &r) {
        worker = current_thread();
        lock = IOLockAlloc();
        capacity = r.blocks;
        sector = r.sector;
        rwEnabled = r.writeEnable;
        memcpy(model, r.model, sizeof(model));
        if (!model[0]) strlcpy(model, "Gaokun3 NVMe", sizeof(model));

        auto *props = OSDictionary::withCapacity(1);
        auto *loc = OSString::withCString(kIOPropertyInternalKey);
        if (props && loc && props->setObject(kIOPropertyPhysicalInterconnectLocationKey, loc)) {
            setProperty(kIOPropertyProtocolCharacteristicsKey, props);
        }
#if GK3_SHARED_APFS
        if (r.espWritable) setProperty("GaokunEspWritable",kOSBooleanTrue);
#endif
        OSSafeReleaseNULL(loc);
        OSSafeReleaseNULL(props);
        online = lock && capacity && sector && (4096 % sector == 0);
        return online;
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
    char *getRevisionString() override { return const_cast<char *>("1.0"); }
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

    template <typename Bus>
    const char *serve(GaokunNvme::Queue<Bus> &q, uint32_t &requests,
                      uint64_t &readBytes, uint64_t &writeBytes) {
        const char *failure = nullptr;
        for (;;) {
            IOLockLock(lock);
            while (!head && online) IOLockSleep(lock, &head, THREAD_UNINT);
            Request *req = head;
            if (!req) {
                IOLockUnlock(lock);
                return failure;
            }
            head = req->next;
            if (!head) tail = nullptr;
            IOLockUnlock(lock);

            if (req->op == Op::Flush) {
                if (!failure) failure = q.flush();
                IOLockLock(lock);
                if (failure) online = false;
                req->success = !failure;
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
        }
    }
};
