#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end ASan/UBSan integration tests for GaokunSlpiAls.cpp (SLPI Step 4
TCS3701 -> IOHIDEventService 0xFF00/4 bridge) and static wiring/safety guards."""

import re
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
NATIVE = ROOT / "board/gaokun3/native"


def strip_comments(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", "", text, flags=re.S)
    text = re.sub(r"//.*", "", text)
    return text


class TestSlpiAlsIntegration(unittest.TestCase):
    def test_real_gaokun_slpi_als_cpp_under_asan(self):
        """Compile real GaokunSlpiAls.cpp under ASan/UBSan and verify:
          - Daily boot (gk-slpi-pre absent) & rollback (gk-slpi=0): 0 kext loads, 0 nodes.
          - SLPI boot before first sample: waits cleanly without publishing an empty node;
            once TCS3701 streams a real sample, publishes GaokunSlpiAlsNub + GaokunSlpiAlsHid.
          - IOHIDEventService ABI size mismatch fails closed before preModLoad.
          - Live operation publishes exact CoreBrightness properties, serves real integer
            lux + ch0 via copyEvent/copyMatchingEvent/dispatchEvent, respects ReportInterval
            pause/wake/64-bit clamping, expires cleanly past 10 s TTL and on SLPI fault
            (zero fabrication + CurrentLux removal), and tears down with zero leaks.
        """
        stubs = {
            "mach/kmod.h": r"""#pragma once
struct kmod_info_t { const char *name; };
""",
            "mach/mach_time.h": r"""#pragma once
#include <stdint.h>
extern "C" uint64_t mach_absolute_time(void);
""",
            "kern/clock.h": r"""#pragma once
#include <stdint.h>
extern "C" void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result);
""",
            "pexpert/pexpert.h": r"""#pragma once
#include <stdbool.h>
extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len);
""",
            "IOKit/IOTypes.h": r"""#pragma once
#include <stdint.h>
using UInt8 = uint8_t;
using UInt32 = uint32_t;
using SInt32 = int32_t;
using IOReturn = int;
using IOOptionBits = uint32_t;
using kern_return_t = int;
using task_t = void *;
struct IORPC { void *message; };
enum {
    kIOReturnSuccess = 0,
    kOSReturnSuccess = 0,
    kIOReturnOffline = -536870185,
};
""",
            "IOKit/IOLib.h": r"""#pragma once
#include <IOKit/IOTypes.h>
#include <stdio.h>
#include <string.h>
inline void IOLog(const char *, ...) {}
""",
            "libkern/c++/OSObject.h": r"""#pragma once
#include <stdint.h>
#include <IOKit/IOTypes.h>
class OSMetaClass;
class OSObject {
    mutable int ref_ = 1;
public:
    virtual ~OSObject() = default;
    virtual void retain() const { ++ref_; }
    virtual void release() const { if (--ref_ <= 0) { const_cast<OSObject *>(this)->free(); delete this; } }
    virtual void free() {}
    virtual const OSMetaClass *getMetaClass() const { return nullptr; }
    int getRetainCount() const { return ref_; }
};
#define OSSafeReleaseNULL(p) do { if (p) { (p)->release(); (p) = nullptr; } } while (0)
#define OSDynamicCast(cls, obj) dynamic_cast<cls *>(obj)
#define OSTypeAlloc(cls) (new cls())
""",
            "libkern/c++/OSMetaClass.h": r"""#pragma once
#include <libkern/c++/OSObject.h>
#include <string>
class OSSymbol;
class OSMetaClass {
    std::string name_;
    unsigned size_;
public:
    OSMetaClass(const char *name, unsigned size) : name_(name), size_(size) {}
    unsigned getClassSize() const { return size_; }
    const char *getClassName() const { return name_.c_str(); }
    static const OSMetaClass *getMetaClassWithName(const OSSymbol *sym);
    static void *preModLoad(const char *name);
    static kern_return_t postModLoad(void *handle);
};
#define OSDeclareAbstractStructors(cls) \
public: \
    static const OSMetaClass *const metaClass; \
    static OSMetaClass gMetaClass;
#define OSDeclareDefaultStructors(cls) \
public: \
    static OSMetaClass gMetaClass; \
    const OSMetaClass *getMetaClass() const override { return &gMetaClass; }
#define OSDefineMetaClassAndStructors(cls, super) \
    OSMetaClass cls::gMetaClass(#cls, sizeof(cls));
""",
            "libkern/c++/OSString.h": r"""#pragma once
#include <libkern/c++/OSObject.h>
#include <string>
class OSString : public OSObject {
    std::string s_;
public:
    explicit OSString(const char *s) : s_(s ? s : "") {}
    static OSString *withCString(const char *s) { return new OSString(s); }
    const char *getCStringNoCopy() const { return s_.c_str(); }
};
""",
            "libkern/c++/OSSymbol.h": r"""#pragma once
#include <libkern/c++/OSString.h>
class OSSymbol : public OSString {
public:
    explicit OSSymbol(const char *s) : OSString(s) {}
    static const OSSymbol *withCString(const char *s) { return new OSSymbol(s); }
};
""",
            "libkern/c++/OSBoolean.h": r"""#pragma once
#include <libkern/c++/OSObject.h>
class OSBoolean : public OSObject {
    bool v_;
public:
    explicit OSBoolean(bool v) : v_(v) {}
    bool getValue() const { return v_; }
};
""",
            "libkern/c++/OSNumber.h": r"""#pragma once
#include <libkern/c++/OSObject.h>
class OSNumber : public OSObject {
    uint64_t v_;
public:
    OSNumber(uint64_t v, unsigned) : v_(v) {}
    static OSNumber *withNumber(uint64_t v, unsigned bits) { return new OSNumber(v, bits); }
    uint32_t unsigned32BitValue() const { return static_cast<uint32_t>(v_); }
    uint64_t unsigned64BitValue() const { return v_; }
};
""",
            "libkern/c++/OSDictionary.h": r"""#pragma once
#include <libkern/c++/OSObject.h>
#include <map>
#include <string>
class OSDictionary : public OSObject {
    std::map<std::string, OSObject *> m_;
public:
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary(); }
    bool setObject(const char *k, OSObject *v) {
        if (!k || !v) return false;
        v->retain();
        auto it = m_.find(k);
        if (it != m_.end()) it->second->release();
        m_[k] = v;
        return true;
    }
    void removeObject(const char *k) {
        if (!k) return;
        auto it = m_.find(k);
        if (it != m_.end()) {
            it->second->release();
            m_.erase(it);
        }
    }
    OSObject *getObject(const char *k) const {
        auto it = m_.find(k ? k : "");
        return it == m_.end() ? nullptr : it->second;
    }
    void free() override {
        for (auto &kv : m_) kv.second->release();
        m_.clear();
        OSObject::free();
    }
};
""",
            "libkern/c++/OSArray.h": r"""#pragma once
#include <libkern/c++/OSObject.h>
#include <vector>
class OSArray : public OSObject {
    std::vector<OSObject *> v_;
public:
    static OSArray *withCapacity(unsigned) { return new OSArray(); }
    bool setObject(OSObject *o) {
        if (!o) return false;
        o->retain();
        v_.push_back(o);
        return true;
    }
    unsigned getCount() const { return static_cast<unsigned>(v_.size()); }
    OSObject *getObject(unsigned i) const { return i < v_.size() ? v_[i] : nullptr; }
    void free() override {
        for (auto *o : v_) o->release();
        v_.clear();
        OSObject::free();
    }
};
""",
            "IOKit/IOTimerEventSource.h": r"""#pragma once
#include <libkern/c++/OSObject.h>
class IOTimerEventSource : public OSObject {
public:
    typedef void (*Action)(OSObject *owner, IOTimerEventSource *sender);
    OSObject *owner_ = nullptr;
    Action    action_ = nullptr;
    bool      armed_ = false;
    UInt32    lastTimeoutMs_ = 0u;
    unsigned  armCount_ = 0u;
    unsigned  cancelCount_ = 0u;

    static IOTimerEventSource *timerEventSource(OSObject *owner, Action action);
    virtual IOReturn setTimeoutMS(UInt32 ms) {
        armed_ = true;
        lastTimeoutMs_ = ms;
        ++armCount_;
        return kIOReturnSuccess;
    }
    virtual void cancelTimeout() {
        armed_ = false;
        ++cancelCount_;
    }
    void fire() {
        if (!armed_ || !action_) return;
        armed_ = false;
        action_(owner_, this);
    }
};
""",
            "IOKit/IOWorkLoop.h": r"""#pragma once
#include <libkern/c++/OSObject.h>
#include <IOKit/IOTimerEventSource.h>
#include <vector>
class IOWorkLoop : public OSObject {
public:
    typedef IOReturn (*Action)(OSObject *target, void *arg0, void *arg1, void *arg2, void *arg3);
    std::vector<IOTimerEventSource *> sources_;
    static IOWorkLoop *workLoop();
    virtual IOReturn addEventSource(IOTimerEventSource *src) {
        if (!src) return -1;
        src->retain();
        sources_.push_back(src);
        return kIOReturnSuccess;
    }
    virtual IOReturn removeEventSource(IOTimerEventSource *src) {
        for (auto it = sources_.begin(); it != sources_.end(); ++it) {
            if (*it == src) {
                (*it)->release();
                sources_.erase(it);
                return kIOReturnSuccess;
            }
        }
        return kIOReturnSuccess;
    }
    virtual IOReturn runAction(Action action, OSObject *target,
                               void *arg0 = nullptr, void *arg1 = nullptr,
                               void *arg2 = nullptr, void *arg3 = nullptr) {
        return action ? action(target, arg0, arg1, arg2, arg3) : kIOReturnSuccess;
    }
    void free() override {
        for (auto *s : sources_) s->release();
        sources_.clear();
        OSObject::free();
    }
};
""",
            "IOKit/IOService.h": r"""#pragma once
#include <IOKit/IOTypes.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSObject.h>
#include <libkern/c++/OSString.h>

class IOUserClient;

class IOService : public OSObject {
    OSDictionary *props_ = nullptr;
    IOService *provider_ = nullptr;
    bool inactive_ = false;
public:
    IOService() : props_(OSDictionary::withCapacity(16)) {}
    static IOService *getPlatform();
    virtual IOReturn Dispatch(const IORPC) { return kIOReturnSuccess; }
    void free() override {
        OSSafeReleaseNULL(props_);
        OSObject::free();
    }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual IOReturn setProperties(OSObject *) { return kIOReturnSuccess; }
    virtual bool attach(IOService *p) {
        if (!p) return false;
        provider_ = p;
        retain();
        return true;
    }
    virtual void detach(IOService *) {
        if (provider_) {
            provider_ = nullptr;
            release();
        }
    }
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) { inactive_ = true; }
    virtual void close(IOService *, IOOptionBits = 0) {}
    virtual bool open(IOService *, IOOptionBits = 0, void * = nullptr) { return true; }
    virtual bool handleOpen(IOService *, IOOptionBits, void *) { return true; }
    virtual void handleClose(IOService *, IOOptionBits) {}
    virtual bool handleIsOpen(const IOService *) const { return false; }
    virtual bool matchPropertyTable(OSDictionary *, SInt32 *) { return true; }
    virtual IOReturn message(UInt32, IOService *, void * = nullptr) { return kIOReturnSuccess; }
    virtual IOReturn newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) { return kIOReturnSuccess; }
    virtual IOWorkLoop *getWorkLoop() const { return nullptr; }
    virtual void registerService(IOOptionBits = 0);
    bool isInactive() const { return inactive_; }
    bool setProperty(const char *k, OSObject *v) { return props_ && props_->setObject(k, v); }
    bool setProperty(const char *k, bool v) {
        auto *b = new OSBoolean(v);
        bool ok = setProperty(k, static_cast<OSObject *>(b));
        b->release();
        return ok;
    }
    bool setProperty(const char *k, uint64_t v, unsigned bits) {
        auto *n = OSNumber::withNumber(v, bits);
        bool ok = setProperty(k, static_cast<OSObject *>(n));
        n->release();
        return ok;
    }
    void removeProperty(const char *k) { if (props_) props_->removeObject(k); }
    OSObject *getProperty(const char *k) const { return props_ ? props_->getObject(k) : nullptr; }
    IOService *getProvider() const { return provider_; }
};
""",
            "IOKit/IOPlatformExpert.h": "#pragma once\n#include <IOKit/IOService.h>\n",
        }

        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <string>
#include <vector>

#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include "GaokunSlpiAlsModel.h"
#include "OriginalHidEventServiceABI.h"

extern "C" {
kmod_info_t g_kernel_kmod_info = {"com.apple.kernel"};
void gaokun_slpi_als_poll_start(void);
void gaokun_slpi_als_get_diag(uint32_t *state, uint32_t *tx, uint32_t *cp,
                              uint32_t *sp, uint32_t *ri, int32_t *lux);
}

using namespace gaokun::slpi_als;

struct FakeAlsEvent : public IOHIDEvent {
    uint64_t ts = 0;
    uint32_t level = 0;
    uint32_t ch0 = 0, ch1 = 0, ch2 = 0, ch3 = 0;
    IOOptionBits options = 0;
};

static bool     gPrePresent = false;
static int32_t  gPreValue = -1;
static bool     gOptPresent = false;
static uint32_t gOptValue = 1u;
static unsigned gKextLoads = 0u;
static unsigned gPreModLoads = 0u;
static unsigned gPostModLoads = 0u;
static unsigned gWorkLoopAllocs = 0u;
static unsigned gSuperCopyCalls = 0u;
static unsigned gSuperSetPropsCalls = 0u;
static unsigned gHidEventServiceSize = sizeof(IOHIDEventService);
static uint64_t gClockMs = 10000ULL;

static bool      gSlpiReady = false;
static AlsSample gLiveSample{};

static IOService *gPlatform = nullptr;
static std::vector<IOService *> gRegisteredNubs;
static std::vector<IOHIDEventService *> gRegisteredAls;
static IOTimerEventSource *gLastTimer = nullptr;
struct DispatchedRecord {
    uint64_t ts;
    uint32_t level;
    uint32_t ch0, ch1, ch2, ch3;
};
static std::vector<DispatchedRecord> gDispatched;

extern "C" uint64_t mach_absolute_time(void) { return gClockMs * 1000000ULL; }
extern "C" void absolutetime_to_nanoseconds(uint64_t abstime, uint64_t *result) {
    if (result) *result = abstime;
}

extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!arg || !out || len < 4) return false;
    if (gPrePresent && !strcmp(arg, "gk-slpi-pre")) {
        *static_cast<int32_t *>(out) = gPreValue;
        return true;
    }
    if (gOptPresent && !strcmp(arg, "gk-slpi")) {
        *static_cast<uint32_t *>(out) = gOptValue;
        return true;
    }
    return false;
}

extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *id) {
    assert(id && !strcmp(id, "com.apple.iokit.IOHIDFamily"));
    ++gKextLoads;
    return kOSReturnSuccess;
}

extern "C" bool gaokun_slpi_als_ready(void) { return gSlpiReady; }

extern "C" bool gaokun_slpi_als_read_sample(AlsSample *out) {
    if (!out) return false;
    *out = gLiveSample;
    return !out->fault && out->seq != 0u && out->milliLux >= 0;
}

OSMetaClass IOHIDEventService::gMetaClass("IOHIDEventService", sizeof(IOHIDEventService));
const OSMetaClass *const IOHIDEventService::metaClass = &IOHIDEventService::gMetaClass;

IOHIDEvent *IOHIDEvent::ambientLightSensorEvent(uint64_t ts, uint32_t level,
                                                uint32_t ch0, uint32_t ch1,
                                                uint32_t ch2, uint32_t ch3,
                                                IOOptionBits options) {
    auto *e = new FakeAlsEvent();
    e->ts = ts;
    e->level = level;
    e->ch0 = ch0;
    e->ch1 = ch1;
    e->ch2 = ch2;
    e->ch3 = ch3;
    e->options = options;
    return e;
}

IOTimerEventSource *IOTimerEventSource::timerEventSource(OSObject *owner, Action action) {
    auto *t = new IOTimerEventSource();
    t->owner_ = owner;
    t->action_ = action;
    gLastTimer = t;
    return t;
}

IOReturn IOHIDEventService::Dispatch(const IORPC) { return kIOReturnSuccess; }
void IOHIDEventService::free() { IOService::free(); }
bool IOHIDEventService::init(OSDictionary *p) { return IOService::init(p); }
IOReturn IOHIDEventService::setProperties(OSObject *) {
    ++gSuperSetPropsCalls;
    return kIOReturnSuccess;
}
bool IOHIDEventService::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    if (!handleStart(provider)) return false;
    if (!getWorkLoop()) return false;
    if (OSString *s = getTransport()) setProperty("Transport", s);
    if (OSString *s = getManufacturer()) setProperty("Manufacturer", s);
    if (OSString *s = getProduct()) setProperty("Product", s);
    if (OSArray *a = getDeviceUsagePairs()) setProperty("DeviceUsagePairs", a);
    setProperty("LocationID", uint64_t(getLocationID()), 32u);
    setProperty("VendorID", uint64_t(getVendorID()), 32u);
    setProperty("ProductID", uint64_t(getProductID()), 32u);
    setProperty("PrimaryUsagePage", uint64_t(getPrimaryUsagePage()), 32u);
    setProperty("PrimaryUsage", uint64_t(getPrimaryUsage()), 32u);
    setProperty("ReportInterval", uint64_t(getReportInterval()), 32u);
    gRegisteredAls.push_back(this);
    registerService(8u);
    return true;
}
void IOHIDEventService::stop(IOService *p) { handleStop(p); IOService::stop(p); }
void IOHIDEventService::close(IOService *, IOOptionBits) {}
bool IOHIDEventService::handleOpen(IOService *, IOOptionBits, void *) { return true; }
void IOHIDEventService::handleClose(IOService *, IOOptionBits) {}
bool IOHIDEventService::handleIsOpen(const IOService *) const { return false; }
bool IOHIDEventService::matchPropertyTable(OSDictionary *, SInt32 *) { return true; }
IOReturn IOHIDEventService::message(UInt32, IOService *, void *) { return kIOReturnSuccess; }
IOReturn IOHIDEventService::newUserClient(task_t, void *, UInt32, OSDictionary *, IOUserClient **) { return kIOReturnSuccess; }
bool IOHIDEventService::handleStart(IOService *) { return true; }
void IOHIDEventService::handleStop(IOService *) {}
OSString *IOHIDEventService::getTransport() { return nullptr; }
UInt32 IOHIDEventService::getLocationID() { return 0u; }
UInt32 IOHIDEventService::getVendorID() { return 0u; }
UInt32 IOHIDEventService::getVendorIDSource() { return 0u; }
UInt32 IOHIDEventService::getProductID() { return 0u; }
UInt32 IOHIDEventService::getVersion() { return 0u; }
UInt32 IOHIDEventService::getCountryCode() { return 0u; }
OSString *IOHIDEventService::getManufacturer() { return nullptr; }
OSString *IOHIDEventService::getProduct() { return nullptr; }
OSString *IOHIDEventService::getSerialNumber() { return nullptr; }
OSArray *IOHIDEventService::getReportElements() { return nullptr; }
void IOHIDEventService::setElementValue(UInt32, UInt32, UInt32) {}
UInt32 IOHIDEventService::getElementValue(UInt32, UInt32) { return 0u; }
void IOHIDEventService::dispatchKeyboardEvent(uint64_t, UInt32, UInt32, UInt32, IOOptionBits) {}
void IOHIDEventService::dispatchRelativePointerEvent(uint64_t, SInt32, SInt32, UInt32, IOOptionBits) {}
void IOHIDEventService::dispatchAbsolutePointerEvent(uint64_t, SInt32, SInt32, IOGBounds *, UInt32, bool, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchScrollWheelEvent(uint64_t, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchTabletPointerEvent(uint64_t, UInt32, SInt32, SInt32, SInt32, IOGBounds *, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, UInt32, IOOptionBits) {}
void IOHIDEventService::dispatchTabletProximityEvent(uint64_t, UInt32, bool, bool, UInt32, UInt32, IOOptionBits) {}
void IOHIDEventService::setSystemProperties(OSDictionary *) {}
OSArray *IOHIDEventService::getDeviceUsagePairs() { return nullptr; }
UInt32 IOHIDEventService::getReportInterval() { return 0u; }
void IOHIDEventService::dispatchMultiAxisPointerEvent(uint64_t, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchDigitizerEvent(uint64_t, UInt32, UInt32, bool, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchDigitizerEventWithTiltOrientation(uint64_t, UInt32, UInt32, bool, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchDigitizerEventWithPolarOrientation(uint64_t, UInt32, UInt32, bool, UInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchUnicodeEvent(uint64_t, UInt8 *, UInt32, UInt32, SInt32, IOOptionBits) {}
bool IOHIDEventService::open(IOService *, IOOptionBits, void *, IOHIDEventServiceAction) { return true; }
void IOHIDEventService::dispatchEvent(IOHIDEvent *ev, IOOptionBits) {
    assert(ev != nullptr);
    auto *fe = static_cast<FakeAlsEvent *>(ev);
    gDispatched.push_back({fe->ts, fe->level, fe->ch0, fe->ch1, fe->ch2, fe->ch3});
}
UInt32 IOHIDEventService::getPrimaryUsagePage() { return 0u; }
UInt32 IOHIDEventService::getPrimaryUsage() { return 0u; }
IOHIDEvent *IOHIDEventService::copyEvent(IOHIDEventType, IOHIDEvent *, IOOptionBits) {
    ++gSuperCopyCalls;
    return nullptr;
}
void IOHIDEventService::dispatchStandardGameControllerEvent(uint64_t, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchExtendedGameControllerEvent(uint64_t, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchBiometricEvent(uint64_t, SInt32, UInt32, IOOptionBits) {}
IOHIDEvent *IOHIDEventService::copyEventForClient(OSObject *, IOOptionBits, void *) { return nullptr; }
OSObject *IOHIDEventService::copyPropertyForClient(const char *, void *) const { return nullptr; }
IOReturn IOHIDEventService::setPropertiesForClient(OSObject *, void *) { return kIOReturnSuccess; }
bool IOHIDEventService::openForClient(IOService *, IOOptionBits, OSDictionary *, void **) { return true; }
void IOHIDEventService::closeForClient(IOService *, void *, IOOptionBits) {}
void IOHIDEventService::dispatchExtendedGameControllerEventWithThumbstickButtons(uint64_t, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits) {}
IOHIDEvent *IOHIDEventService::copyMatchingEvent(OSDictionary *) { return nullptr; }
void IOHIDEventService::dispatchScrollWheelEventWithFixed(uint64_t, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchKeyboardEvent(uint64_t, UInt32, UInt32, UInt32, UInt8, UInt8, UInt8, IOOptionBits) {}
void IOHIDEventService::completeCopyEvent(OSAction *, IOHIDEvent *, uint64_t) {}
void IOHIDEventService::completeSetProperties(OSAction *, IOReturn, uint64_t) {}
void IOHIDEventService::completeSetLED(OSAction *, IOReturn, uint64_t) {}
void IOHIDEventService::dispatchExtendedGameControllerEventWithOptionalButtons(uint64_t, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::dispatchExtendedGameControllerEventWithOptionalBottomButtons(uint64_t, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, SInt32, IOOptionBits) {}
void IOHIDEventService::_RESERVEDIOHIDEventService29() {}
void IOHIDEventService::_RESERVEDIOHIDEventService30() {}
void IOHIDEventService::_RESERVEDIOHIDEventService31() {}

static OSMetaClass *gFakeEsMeta = nullptr;
const OSMetaClass *OSMetaClass::getMetaClassWithName(const OSSymbol *sym) {
    if (sym && !strcmp(sym->getCStringNoCopy(), "IOHIDEventService")) {
        if (!gFakeEsMeta) gFakeEsMeta = new OSMetaClass("IOHIDEventService", gHidEventServiceSize);
        return gFakeEsMeta;
    }
    return nullptr;
}
void *OSMetaClass::preModLoad(const char *) {
    ++gPreModLoads;
    return reinterpret_cast<void *>(0x5678);
}
kern_return_t OSMetaClass::postModLoad(void *h) {
    assert(h == reinterpret_cast<void *>(0x5678));
    ++gPostModLoads;
    return kOSReturnSuccess;
}
IOWorkLoop *IOWorkLoop::workLoop() {
    ++gWorkLoopAllocs;
    return new IOWorkLoop();
}
IOService *IOService::getPlatform() { return gPlatform; }
void IOService::registerService(IOOptionBits opts) {
    if (opts == 0u) gRegisteredNubs.push_back(this);
}

static uint32_t getU32Prop(IOService *s, const char *k) {
    auto *n = OSDynamicCast(OSNumber, s->getProperty(k));
    assert(n != nullptr);
    return n->unsigned32BitValue();
}

static bool getBoolProp(IOService *s, const char *k) {
    auto *b = OSDynamicCast(OSBoolean, s->getProperty(k));
    assert(b != nullptr);
    return b->getValue();
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const std::string mode = argv[1];
    gPlatform = new IOService();

    if (mode == "daily-disabled") {
        // Daily boot: gk-slpi-pre absent -> immediate disable, 0 kext loads, 0 nodes.
        gaokun_slpi_als_poll_start();
        gaokun_slpi_als_poll_start();
        assert(gKextLoads == 0u && gPreModLoads == 0u && gWorkLoopAllocs == 0u);
        assert(gRegisteredNubs.empty() && gRegisteredAls.empty());
        uint32_t st = 9u;
        gaokun_slpi_als_get_diag(&st, nullptr, nullptr, nullptr, nullptr, nullptr);
        assert(st == 0u);
        gPlatform->release();
        puts("PASS GaokunSlpiAls.cpp daily-disabled (ASan/UBSan)");
        return 0;
    }

    if (mode == "rollback-disabled") {
        // Explicit rollback: gk-slpi-pre=0 but gk-slpi=0 -> 0 kext loads, 0 nodes.
        gPrePresent = true; gPreValue = 0;
        gOptPresent = true; gOptValue = 0u;
        gSlpiReady = true;
        gaokun_slpi_als_poll_start();
        assert(gKextLoads == 0u && gPreModLoads == 0u && gWorkLoopAllocs == 0u);
        assert(gRegisteredNubs.empty() && gRegisteredAls.empty());
        gPlatform->release();
        puts("PASS GaokunSlpiAls.cpp rollback-disabled (ASan/UBSan)");
        return 0;
    }

    if (mode == "abi-mismatch") {
        gPrePresent = true; gPreValue = 0;
        gSlpiReady = true;
        gHidEventServiceSize = sizeof(IOHIDEventService) + 8u;
        gaokun_slpi_als_poll_start();
        assert(gKextLoads == 1u && gPreModLoads == 0u && gWorkLoopAllocs == 0u);
        assert(gRegisteredNubs.empty() && gRegisteredAls.empty());
        delete gFakeEsMeta;
        gPlatform->release();
        puts("PASS GaokunSlpiAls.cpp ABI size mismatch fail-closed (ASan/UBSan)");
        return 0;
    }

    if (mode == "live-and-stall") {
        gPrePresent = true; gPreValue = 0;
        gSlpiReady = false;

        // 1. Before SLPI streams a real sample: MUST NOT publish empty node!
        gaokun_slpi_als_poll_start();
        assert(gKextLoads == 0u && gRegisteredNubs.empty() && gRegisteredAls.empty());

        // 2. TCS3701 delivers live Batch 48v2 sample (68700 mlux -> 69 lux, raw 2953306 -> 2953)
        gSlpiReady = true;
        gLiveSample = {1u, 68700, 2953306, 3, gClockMs, gClockMs * 1000000ULL, false};
        gaokun_slpi_als_poll_start();
        // Idempotent second call must be a no-op
        gaokun_slpi_als_poll_start();

        assert(gKextLoads == 1u && gPreModLoads == 1u && gPostModLoads == 1u);
        assert(gWorkLoopAllocs == 1u);
        assert(gRegisteredNubs.size() == 1u && gRegisteredAls.size() == 1u);
        assert(gLastTimer != nullptr && gLastTimer->armed_ && gLastTimer->lastTimeoutMs_ == kInitialTickMs);

        IOHIDEventService *als = gRegisteredAls[0];
        assert(getU32Prop(als, "PrimaryUsagePage") == 0xff00u);
        assert(getU32Prop(als, "PrimaryUsage") == 4u);
        assert(getU32Prop(als, "LocationID") == kAlsLocationId);
        assert(getU32Prop(als, "VendorID") == 0u);
        assert(getU32Prop(als, "ProductID") == 0u);
        assert(getBoolProp(als, "Built-In"));
        assert(getBoolProp(als, "HIDServiceSupport"));
        assert(getBoolProp(als, "Calibrated"));
        assert(getU32Prop(als, "Placement") == 1u);
        assert(getU32Prop(als, "Orientation") == 1u);
        assert(getU32Prop(als, "IOHIDPlacementType") == 1u);
        assert(getU32Prop(als, "IOHIDOrientationType") == 1u);
        assert(getU32Prop(als, "ALSSensorType") == 1u);
        assert(getU32Prop(als, "SensorPropertySupported") == 1u);
        assert(getU32Prop(als, "QueueSize") == 16384u);
        assert(getU32Prop(als, "ReportInterval") == kDefaultReportIntervalUs);
        assert(getU32Prop(als, "CurrentLux") == 69u);
        assert(!strcmp(als->getTransport()->getCStringNoCopy(), "SLPI"));
        assert(!strcmp(als->getManufacturer()->getCStringNoCopy(), "Qualcomm"));
        assert(!strcmp(als->getProduct()->getCStringNoCopy(), "TCS3701 Ambient Light Sensor"));

        OSArray *pairs = als->getDeviceUsagePairs();
        assert(pairs && pairs->getCount() == 1u);
        auto *pair = OSDynamicCast(OSDictionary, pairs->getObject(0u));
        assert(pair);
        assert(OSDynamicCast(OSNumber, pair->getObject("DeviceUsagePage"))->unsigned32BitValue() == 0xff00u);
        assert(OSDynamicCast(OSNumber, pair->getObject("DeviceUsage"))->unsigned32BitValue() == 4u);

        // 3. copyEvent(12) & copyMatchingEvent()
        IOHIDEvent *ev = als->copyEvent(kEventTypeAmbientLight, nullptr, 0u);
        assert(ev != nullptr);
        auto *fe = static_cast<FakeAlsEvent *>(ev);
        assert(fe->level == 69u && fe->ch0 == 2953u && fe->ch1 == 0u && fe->ch2 == 0u && fe->ch3 == 0u);
        ev->release();

        IOHIDEvent *mev = als->copyMatchingEvent(nullptr);
        assert(mev != nullptr);
        mev->release();

        // Wrong EventType delegates to super
        assert(als->copyEvent(15u, nullptr, 0u) == nullptr && gSuperCopyCalls == 1u);
        OSDictionary *wrong = OSDictionary::withCapacity(1u);
        OSNumber *wrongNum = OSNumber::withNumber(25u, 32u);
        wrong->setObject("EventType", wrongNum);
        wrongNum->release();
        assert(als->copyMatchingEvent(wrong) == nullptr && gSuperCopyCalls == 2u);
        wrong->release();

        // 4. First timer tick dispatches initial event & re-arms at 500 ms
        gClockMs += 50ULL;
        gLastTimer->fire();
        assert(gDispatched.size() == 1u && gDispatched[0].level == 69u && gDispatched[0].ch0 == 2953u);
        assert(gLastTimer->armed_ && gLastTimer->lastTimeoutMs_ == 500u);

        // 5. Same seq after 500 ms (<1000 ms heartbeat) -> skipped; next 500 ms (1000 ms) -> heartbeat dispatch
        gClockMs += 500ULL;
        gLastTimer->fire();
        assert(gDispatched.size() == 1u);
        gClockMs += 500ULL;
        gLastTimer->fire();
        assert(gDispatched.size() == 2u && gDispatched[1].level == 69u);

        // 6. New pitch-dark sample (0 mlux, 0 raw) -> dispatches 0 lux & updates CurrentLux=0
        gClockMs += 500ULL;
        gLiveSample = {2u, 0, 0, 3, gClockMs, gClockMs * 1000000ULL, false};
        gLastTimer->fire();
        assert(gDispatched.size() == 3u && gDispatched[2].level == 0u && gDispatched[2].ch0 == 0u);
        assert(getU32Prop(als, "CurrentLux") == 0u);

        // 7. setProperties(ReportInterval=0) pauses timer; copyEvent(12) still works
        auto setRi = [&](uint64_t val) {
            OSDictionary *d = OSDictionary::withCapacity(1u);
            OSNumber *n = OSNumber::withNumber(val, 64u);
            d->setObject("ReportInterval", n);
            n->release();
            assert(als->setProperties(d) == kIOReturnSuccess);
            d->release();
        };
        setRi(0ULL);
        assert(!gLastTimer->armed_);
        assert(getU32Prop(als, "ReportInterval") == 0u);
        assert(als->getReportInterval() == 0u);
        ev = als->copyEvent(kEventTypeAmbientLight, nullptr, 0u);
        assert(ev != nullptr);
        ev->release();

        // 8. setProperties(ReportInterval=200000) wakes & rearms immediately
        setRi(200000ULL);
        assert(gLastTimer->armed_ && gLastTimer->lastTimeoutMs_ == kWakeTickMs);
        assert(getU32Prop(als, "ReportInterval") == 200000u);
        gClockMs += 10ULL;
        gLiveSample = {3u, 412499, 8000000, 3, gClockMs, gClockMs * 1000000ULL, false};
        gLastTimer->fire();
        assert(gDispatched.size() == 4u && gDispatched[3].level == 412u && gDispatched[3].ch0 == 8000u);
        assert(gLastTimer->armed_ && gLastTimer->lastTimeoutMs_ == 200u);
        assert(getU32Prop(als, "CurrentLux") == 412u);

        // 9. 64-bit overflow guard: 0x100000000ULL MUST clamp to 5000000 (NEVER wrap to 0!)
        setRi(0x100000000ULL);
        assert(getU32Prop(als, "ReportInterval") == kMaxReportIntervalUs);
        assert(gLastTimer->armed_);
        // Floor clamp: 1 us -> 50000 us
        setRi(1ULL);
        assert(getU32Prop(als, "ReportInterval") == kMinReportIntervalUs);

        // 10. Stall past 10 s TTL -> zero fabrication (copyEvent==nullptr & CurrentLux removed!)
        gClockMs = gLiveSample.sampleMs + kStaleTtlMs;
        ev = als->copyEvent(kEventTypeAmbientLight, nullptr, 0u);
        assert(ev != nullptr); // exact 10 s still fresh
        ev->release();

        gClockMs = gLiveSample.sampleMs + kStaleTtlMs + 1ULL;
        assert(als->copyEvent(kEventTypeAmbientLight, nullptr, 0u) == nullptr);
        assert(als->copyMatchingEvent(nullptr) == nullptr);
        gLastTimer->fire();
        assert(als->getProperty("CurrentLux") == nullptr);
        assert(gDispatched.size() == 4u); // no fabricated dispatch!

        // 11. Recovery & explicit SLPI fault immediate invalidation
        gLiveSample = {4u, 250000, 5000000, 3, gClockMs, gClockMs * 1000000ULL, false};
        gLastTimer->fire();
        assert(gDispatched.size() == 5u && gDispatched[4].level == 250u);
        assert(getU32Prop(als, "CurrentLux") == 250u);
        gLiveSample.fault = true;
        assert(als->copyEvent(kEventTypeAmbientLight, nullptr, 0u) == nullptr);
        gLastTimer->fire();
        assert(als->getProperty("CurrentLux") == nullptr);

        // Check diag counters
        uint32_t st = 0, tx = 0, cp = 0, sp = 0, ri = 0;
        int32_t lastLux = 0;
        gaokun_slpi_als_get_diag(&st, &tx, &cp, &sp, &ri, &lastLux);
        assert(st == 1u && tx == 5u && cp >= 5u && sp == 4u && ri == kMinReportIntervalUs && lastLux == -1);

        // 12. Clean stop + post-stop setProperties safety + zero-leak teardown under ASan/LSan
        als->stop(gRegisteredNubs[0]);
        setRi(250000ULL); // must not touch freed timer_!
        assert(gSuperSetPropsCalls == 5u);
        als->detach(gRegisteredNubs[0]);
        gRegisteredNubs[0]->stop(gPlatform);
        gRegisteredNubs[0]->detach(gPlatform);
        delete gFakeEsMeta;
        gPlatform->release();
        puts("PASS GaokunSlpiAls.cpp live, pause/wake, stall/fault expiry & teardown (ASan/UBSan)");
        return 0;
    }

    return 2;
}
"""
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            stubs_dir = work / "stubs"
            for rel, text in stubs.items():
                p = stubs_dir / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)
            src = work / "slpi_als_integration_host.cpp"
            exe = work / "slpi_als_integration_host"
            src.write_text(harness)
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", stubs_dir,
                    "-I", NATIVE,
                    src,
                    NATIVE / "GaokunSlpiAls.cpp",
                    "-o", exe,
                ],
                check=True,
            )
            for mode in ("daily-disabled", "rollback-disabled", "abi-mismatch", "live-and-stall"):
                subprocess.run([exe, mode], check=True)

    def test_static_guards_and_wiring(self):
        model = strip_comments((NATIVE / "GaokunSlpiAlsModel.h").read_text())
        als_cpp = strip_comments((NATIVE / "GaokunSlpiAls.cpp").read_text())
        abi_hdr = (NATIVE / "OriginalHidEventServiceABI.h").read_text()
        slpi_cpp = strip_comments((NATIVE / "GaokunSlpi.cpp").read_text())
        sess = (NATIVE / "GaokunSession.cpp").read_text()
        dev = (ROOT / "tools/_lib/device.py").read_text()
        dev_abi = (ROOT / "tools/_lib/device_abi.py").read_text()
        dev_pkg = (ROOT / "tools/_lib/device_package.py").read_text()
        daily = (ROOT / "board/gaokun3/configs/rework-daily.args").read_text()
        profile = (NATIVE / "GaokunProfile.def").read_text()

        # Zero daily boot-args growth
        self.assertNotIn("gk-slpi", daily)
        self.assertNotIn("gk-slpi", profile)

        # Strictly integer-only (no float/double types)
        for text in (model, als_cpp):
            self.assertNotRegex(text, r"\b(float|double)\b")
            for forbidden in ("PAS_INIT_IMAGE", "QcomScm", "smc #0", "NativeSandboxGrantProcess", "backboardd"):
                self.assertNotIn(forbidden, text)

        # ABI & build wiring
        self.assertIn("ambientLightSensorEvent", abi_hdr)
        self.assertIn("GaokunSlpiAls.cpp", dev)
        self.assertIn("slpi_als=slpi_als", dev)
        self.assertIn("__ZTV16GaokunSlpiAlsHid", dev_abi)
        self.assertIn("__ZN10IOHIDEvent23ambientLightSensorEventEyjjjjjj", dev_abi)
        self.assertIn("57bed192c0d0544cf1ca8d6b39c57fc12d139b43f4b7b4e851dd46eea2c5c921", dev_pkg)
        self.assertIn("gaokun_slpi_als_read_sample", slpi_cpp)
        self.assertIn("gaokun_slpi_als_ready", slpi_cpp)
        self.assertIn("gaokun_slpi_als_poll_start()", sess)


if __name__ == "__main__":
    unittest.main()
