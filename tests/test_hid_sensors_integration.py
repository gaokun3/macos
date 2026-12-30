#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""End-to-end ASan/UBSan integration tests for GaokunHidSensors.cpp, GaokunPerf.cpp
raw TSENS snapshot export, device_package boot-arg whitelist, and 26C62 HID ABI fixture."""

import json
import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


class TestHidSensorsIntegration(unittest.TestCase):
    def test_real_gaokun_hid_sensors_cpp_under_asan(self):
        """Compile real GaokunHidSensors.cpp under ASan/UBSan and verify:
          - gaokun-hid-sensors=0 disables cleanly (0 kext loads, 0 workloops, 0 sensors, on=0).
          - IOHIDEventService ABI size mismatch fails closed before preModLoad / registration.
          - Default enabled mode starts 1 GaokunHidSensorBus + 1 shared IOWorkLoop + 14 sensors
            (13 temp 0xFF00/5 + 1 voltage 0xFF08/3), serves live Q16.16 events from copyEvent &
            copyMatchingEvent, delegates mismatched eventType to super, returns nullptr when
            samples are stale/absent (zero fabrication), and tears down with zero leaks.
        """
        stubs = {
            "mach/kmod.h": r"""#pragma once
struct kmod_info_t { const char *name; };
""",
            "mach/mach_time.h": r"""#pragma once
#include <stdint.h>
extern "C" uint64_t mach_absolute_time(void);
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
enum { kIOReturnSuccess = 0, kOSReturnSuccess = 0 };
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
            "IOKit/IOWorkLoop.h": r"""#pragma once
#include <libkern/c++/OSObject.h>
class IOWorkLoop : public OSObject {
public:
    static IOWorkLoop *workLoop();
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
#include <map>
#include <string>

class IOUserClient;

class IOService : public OSObject {
    OSDictionary *props_ = nullptr;
    IOService *provider_ = nullptr;
public:
    IOService() : props_(OSDictionary::withCapacity(8)) {}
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
    virtual void stop(IOService *) {}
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
#include <set>
#include <string>
#include <vector>

#include <IOKit/IOService.h>
#include <IOKit/IOWorkLoop.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include "GaokunEcBus.h"
#include "GaokunHidSensorsModel.h"
#include "OriginalHidEventServiceABI.h"

extern "C" {
kmod_info_t g_kernel_kmod_info = {"com.apple.kernel"};
void gaokun_hid_sensors_start(void);
}

using namespace gaokun::hid_sensors;

// Fake IOHIDEvent payload carrying exact event fields for verification
struct FakeHidEvent : public IOHIDEvent {
    uint32_t eventType = 0;
    uint64_t ts = 0;
    int32_t  fixedVal = 0;
    uint32_t powerType = 0;
    uint32_t powerSubType = 0;
    IOOptionBits options = 0;
};

static uint32_t gBootArgEnable = 1u;
static bool     gBootArgPresent = false;
static unsigned gKextLoads = 0u;
static unsigned gPreModLoads = 0u;
static unsigned gPostModLoads = 0u;
static unsigned gWorkLoopAllocs = 0u;
static unsigned gSuperCopyEventCalls = 0u;
static unsigned gHidEventServiceSize = sizeof(IOHIDEventService);
static uint64_t gFakeTime = 123456789ULL;

static IOService *gPlatform = nullptr;
static std::vector<IOService *> gRegisteredBus;
static std::vector<IOHIDEventService *> gRegisteredSensors;

// Live sensor data providers (strong definitions overriding weak stubs in GaokunHidSensors.cpp)
static gaokun::thermal::TsensRaw46 gTsensRaw{};
static bool     gTsensValid = false;
static uint64_t gTsensUpdatedMs = 0ULL;
static bool     gUseClockTtl = false;
static uint64_t gClockMs = 0ULL;
static gaokun_ec::NtcSnapshot gEcNtcSnap{};
static uint32_t gEcNtcMask = 0u;
static int16_t  gEcNtcMedian = gaokun::thermal::kInvalidDeciC;
static bool     gEcBatPresent = false;
static uint64_t gEcBatUpdatedMs = 0ULL;
static int      gEcBatTemp = 0;
static bool     gEcBatTempOk = false;
static unsigned gEcBatMv = 0u;

extern "C" uint64_t mach_absolute_time(void) { return ++gFakeTime; }

extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (gBootArgPresent && arg && !strcmp(arg, "gaokun-hid-sensors") && out && len >= 4) {
        *static_cast<uint32_t *>(out) = gBootArgEnable;
        return true;
    }
    return false;
}

extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *id) {
    assert(id && !strcmp(id, "com.apple.iokit.IOHIDFamily"));
    ++gKextLoads;
    return kOSReturnSuccess;
}

extern "C" bool gaokun_tsens_snapshot_raw(gaokun::thermal::TsensRaw46 *out) {
    if (!out || !gTsensValid) return false;
    if (gUseClockTtl && gClockMs > gTsensUpdatedMs && (gClockMs - gTsensUpdatedMs) > 10000ULL) {
        return false;
    }
    *out = gTsensRaw;
    return (out->m0 | out->m1 | out->m2 | out->m3) != 0u;
}

extern "C" uint32_t gaokun_ec_ntc_telemetry(
    int16_t outDeciC[20], int16_t *outMaxDeciC, int16_t *outMedianDeciC) {
    if (gUseClockTtl) {
        return gEcNtcSnap.readFresh(gClockMs, outDeciC, outMaxDeciC, outMedianDeciC);
    }
    (void)outDeciC;
    if (outMaxDeciC) *outMaxDeciC = gEcNtcMedian;
    if (outMedianDeciC) *outMedianDeciC = gEcNtcMedian;
    return gEcNtcMask;
}

extern "C" bool gaokun_ec_battery_telemetry(
    int *tempDeciC, bool *tempValid, unsigned *voltageMv, int *currentMa,
    unsigned *percent, bool *acOnline, bool *charging) {
    (void)currentMa; (void)percent; (void)acOnline; (void)charging;
    if (gUseClockTtl) {
        if (!gaokun_ec::isBatteryTelemetryFresh(gEcBatPresent, gEcBatUpdatedMs, gClockMs)) {
            return false;
        }
    } else if (!gEcBatPresent) {
        return false;
    }
    if (tempDeciC) *tempDeciC = gEcBatTemp;
    if (tempValid) *tempValid = gEcBatTempOk;
    if (voltageMv) *voltageMv = gEcBatMv;
    return true;
}

// IOHIDEvent & IOHIDEventService fake implementations mirroring 26C62 IOHIDFamily
OSMetaClass IOHIDEventService::gMetaClass("IOHIDEventService", sizeof(IOHIDEventService));
const OSMetaClass *const IOHIDEventService::metaClass = &IOHIDEventService::gMetaClass;

IOHIDEvent *IOHIDEvent::temperatureEvent(uint64_t ts, IOHIDFixed temperature, IOOptionBits options) {
    auto *e = new FakeHidEvent();
    e->eventType = kEventTypeTemperature;
    e->ts = ts;
    e->fixedVal = temperature;
    e->options = options;
    return e;
}

IOHIDEvent *IOHIDEvent::powerEvent(uint64_t ts, int64_t measurement, uint32_t type,
                                   uint32_t subType, IOOptionBits options) {
    auto *e = new FakeHidEvent();
    e->eventType = kEventTypePower;
    e->ts = ts;
    e->fixedVal = static_cast<int32_t>(measurement);
    e->powerType = type;
    e->powerSubType = subType;
    e->options = options;
    return e;
}

IOReturn IOHIDEventService::Dispatch(const IORPC) { return kIOReturnSuccess; }
void IOHIDEventService::free() { IOService::free(); }
bool IOHIDEventService::init(OSDictionary *p) { return IOService::init(p); }
IOReturn IOHIDEventService::setProperties(OSObject *) { return kIOReturnSuccess; }
bool IOHIDEventService::start(IOService *provider) {
    if (!IOService::start(provider)) return false;
    if (!handleStart(provider)) return false;
    // Real IOHIDEventService::start() requires a non-null workloop!
    if (!getWorkLoop()) return false;
    if (OSString *s = getTransport()) setProperty("Transport", s);
    if (OSString *s = getManufacturer()) setProperty("Manufacturer", s);
    if (OSString *s = getProduct()) setProperty("Product", s);
    if (OSArray *a = getDeviceUsagePairs()) setProperty("DeviceUsagePairs", a);
    setProperty("LocationID", uint64_t(getLocationID()), 32u);
    setProperty("PrimaryUsagePage", uint64_t(getPrimaryUsagePage()), 32u);
    setProperty("PrimaryUsage", uint64_t(getPrimaryUsage()), 32u);
    gRegisteredSensors.push_back(this);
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
void IOHIDEventService::dispatchEvent(IOHIDEvent *, IOOptionBits) {}
UInt32 IOHIDEventService::getPrimaryUsagePage() { return 0u; }
UInt32 IOHIDEventService::getPrimaryUsage() { return 0u; }
IOHIDEvent *IOHIDEventService::copyEvent(IOHIDEventType, IOHIDEvent *, IOOptionBits) {
    ++gSuperCopyEventCalls;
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
    if (!sym) return nullptr;
    const char *n = sym->getCStringNoCopy();
    if (!strcmp(n, "IOHIDEventService")) {
        if (!gFakeEsMeta) gFakeEsMeta = new OSMetaClass("IOHIDEventService", gHidEventServiceSize);
        return gFakeEsMeta;
    }
    return nullptr;
}

void *OSMetaClass::preModLoad(const char *) {
    ++gPreModLoads;
    return reinterpret_cast<void *>(0x1234);
}

kern_return_t OSMetaClass::postModLoad(void *h) {
    assert(h == reinterpret_cast<void *>(0x1234));
    ++gPostModLoads;
    return kOSReturnSuccess;
}

IOWorkLoop *IOWorkLoop::workLoop() {
    ++gWorkLoopAllocs;
    return new IOWorkLoop();
}

IOService *IOService::getPlatform() { return gPlatform; }
void IOService::registerService(IOOptionBits opts) {
    if (opts == 0u) gRegisteredBus.push_back(this);
}

static void populateLiveSources() {
    gTsensRaw = {};
    gTsensValid = true;
    for (unsigned ch = 0u; ch < gaokun::thermal::kTsens0Channels; ++ch) {
        gTsensRaw.t0[ch] = int16_t(400 + ch * 5);
        gTsensRaw.m0 |= (1u << ch);
    }
    for (unsigned ch = 0u; ch < gaokun::thermal::kTsens1Channels; ++ch) {
        gTsensRaw.t1[ch] = int16_t(410 + ch * 5);
        gTsensRaw.m1 |= (1u << ch);
    }
    for (unsigned ch = 0u; ch < gaokun::thermal::kTsens2Channels; ++ch) {
        gTsensRaw.t2[ch] = int16_t(420 + ch * 5);
        gTsensRaw.m2 |= (1u << ch);
    }
    for (unsigned ch = 0u; ch < gaokun::thermal::kTsens3Channels; ++ch) {
        gTsensRaw.t3[ch] = int16_t(430 + ch * 5);
        gTsensRaw.m3 |= (1u << ch);
    }
    gEcNtcMask = 0xfffffu;
    gEcNtcMedian = 375;
    gEcBatPresent = true;
    gEcBatTemp = 345;
    gEcBatTempOk = true;
    gEcBatMv = 8463u;
}

int main(int argc, char **argv) {
    assert(argc == 2);
    const std::string mode = argv[1];
    gPlatform = new IOService();

    if (mode == "disabled") {
        gBootArgPresent = true;
        gBootArgEnable = 0u;
        gaokun_hid_sensors_start();
        assert(gKextLoads == 0u && gPreModLoads == 0u && gWorkLoopAllocs == 0u);
        assert(gRegisteredBus.empty() && gRegisteredSensors.empty());
        auto *st = OSDynamicCast(OSString, gPlatform->getProperty("GaokunHidSensors"));
        assert(st && !strcmp(st->getCStringNoCopy(), "on=0"));
        gPlatform->release();
        puts("PASS GaokunHidSensors.cpp gaokun-hid-sensors=0 disabled (ASan/UBSan)");
        return 0;
    }

    if (mode == "abi-mismatch") {
        gHidEventServiceSize = sizeof(IOHIDEventService) + 8u;
        gaokun_hid_sensors_start();
        assert(gKextLoads == 1u && gPreModLoads == 0u && gWorkLoopAllocs == 0u);
        assert(gRegisteredBus.empty() && gRegisteredSensors.empty());
        delete gFakeEsMeta;
        gPlatform->release();
        puts("PASS GaokunHidSensors.cpp ABI size mismatch fail-closed (ASan/UBSan)");
        return 0;
    }

    if (mode == "live") {
        populateLiveSources();
        gaokun_hid_sensors_start();
        // Idempotent second call must be a no-op!
        gaokun_hid_sensors_start();

        assert(gKextLoads == 1u && gPreModLoads == 1u && gPostModLoads == 1u);
        assert(gWorkLoopAllocs == 1u);
        assert(gRegisteredBus.size() == 1u);
        assert(gRegisteredSensors.size() == kSensorCount);

        auto *st = OSDynamicCast(OSString, gPlatform->getProperty("GaokunHidSensors"));
        assert(st && !strcmp(st->getCStringNoCopy(), "on=1 n=14 temp=13 volt=1"));
        auto *busSt = OSDynamicCast(OSString, gRegisteredBus[0]->getProperty("GaokunHidSensors"));
        assert(busSt && !strcmp(busSt->getCStringNoCopy(), "on=1 n=14 temp=13 volt=1"));

        IOWorkLoop *sharedWl = gRegisteredBus[0]->getWorkLoop();
        assert(sharedWl != nullptr);

        std::set<std::string> products;
        std::set<uint32_t> locIds;
        for (unsigned i = 0u; i < kSensorCount; ++i) {
            IOHIDEventService *s = gRegisteredSensors[i];
            const auto &spec = kSensors[i];
            assert(s->getWorkLoop() == sharedWl);
            assert(s->getLocationID() == spec.locationId);
            assert(s->getPrimaryUsagePage() == spec.usagePage);
            assert(s->getPrimaryUsage() == spec.usage);
            assert(!strcmp(s->getProduct()->getCStringNoCopy(), spec.product));
            assert(!strcmp(s->getTransport()->getCStringNoCopy(), spec.transport));
            assert(!strcmp(s->getManufacturer()->getCStringNoCopy(), spec.manufacturer));
            assert(products.insert(spec.product).second);
            assert(locIds.insert(spec.locationId).second);

            // Check Built-In / ReportInterval / QueueSize / DeviceUsagePairs properties
            auto *bi = OSDynamicCast(OSBoolean, s->getProperty("Built-In"));
            assert(bi && bi->getValue());
            auto *ri = OSDynamicCast(OSNumber, s->getProperty("ReportInterval"));
            assert(ri && ri->unsigned32BitValue() == 0u);
            auto *qs = OSDynamicCast(OSNumber, s->getProperty("QueueSize"));
            assert(qs && qs->unsigned32BitValue() == 0u);
            OSArray *pairs = s->getDeviceUsagePairs();
            assert(pairs && pairs->getCount() == 1u);
            auto *pair = OSDynamicCast(OSDictionary, pairs->getObject(0u));
            assert(pair);
            auto *up = OSDynamicCast(OSNumber, pair->getObject("DeviceUsagePage"));
            auto *uu = OSDynamicCast(OSNumber, pair->getObject("DeviceUsage"));
            assert(up && up->unsigned32BitValue() == spec.usagePage);
            assert(uu && uu->unsigned32BitValue() == spec.usage);

            // Live copyEvent() check
            IOHIDEvent *ev = s->copyEvent(spec.eventType, nullptr, 0u);
            assert(ev != nullptr);
            auto *fe = static_cast<FakeHidEvent *>(ev);
            assert(fe->eventType == spec.eventType);
            assert(fe->ts > 0u);
            if (spec.eventType == kEventTypePower) {
                int32_t wantMv = 0;
                assert(milliVoltsToFixedQ16(8463u, wantMv));
                assert(fe->fixedVal == wantMv);
                assert(fe->powerType == kPowerTypeVoltage);
                assert(fe->powerSubType == kPowerSubTypeNone);
            } else {
                assert(fe->fixedVal > (30 << 16) && fe->fixedVal < (70 << 16));
            }
            ev->release();

            // Live copyMatchingEvent() check (nullptr + matching EventType + mismatched EventType)
            IOHIDEvent *mev = s->copyMatchingEvent(nullptr);
            assert(mev != nullptr);
            mev->release();

            OSDictionary *matchOk = OSDictionary::withCapacity(1u);
            OSNumber *evNum = OSNumber::withNumber(spec.eventType, 32u);
            matchOk->setObject("EventType", evNum);
            evNum->release();
            IOHIDEvent *mev2 = s->copyMatchingEvent(matchOk);
            assert(mev2 != nullptr);
            mev2->release();
            matchOk->release();

            const uint32_t wrongType = (spec.eventType == kEventTypeTemperature)
                                           ? kEventTypePower
                                           : kEventTypeTemperature;
            const unsigned beforeSuper = gSuperCopyEventCalls;
            assert(s->copyEvent(wrongType, nullptr, 0u) == nullptr);
            assert(gSuperCopyEventCalls == beforeSuper + 1u);

            OSDictionary *matchWrong = OSDictionary::withCapacity(1u);
            OSNumber *wrongNum = OSNumber::withNumber(wrongType, 32u);
            matchWrong->setObject("EventType", wrongNum);
            wrongNum->release();
            assert(s->copyMatchingEvent(matchWrong) == nullptr);
            assert(gSuperCopyEventCalls == beforeSuper + 2u);
            matchWrong->release();
        }

        // Stale / absent sources -> EVERY sensor returns nullptr (zero fabrication!)
        gTsensValid = false;
        gEcNtcMask = 0u;
        gEcBatPresent = false;
        for (unsigned i = 0u; i < kSensorCount; ++i) {
            IOHIDEventService *s = gRegisteredSensors[i];
            assert(s->copyEvent(kSensors[i].eventType, nullptr, 0u) == nullptr);
            assert(s->copyMatchingEvent(nullptr) == nullptr);
        }

        // Clean teardown under ASan/LSan verifies zero leaks and clean bus_ + IORegistry refcounting
        for (auto *s : gRegisteredSensors) {
            s->stop(gRegisteredBus[0]);
            s->detach(gRegisteredBus[0]); // drops IORegistry retain -> frees sensor + releases bus_
        }
        gRegisteredBus[0]->stop(gPlatform);
        gRegisteredBus[0]->detach(gPlatform); // drops platform retain -> frees bus + shared IOWorkLoop
        delete gFakeEsMeta;
        gPlatform->release();
        puts("PASS GaokunHidSensors.cpp 14-sensor shared-WL live, stale-null & teardown (ASan/UBSan)");
        return 0;
    }

    if (mode == "ttl-stall") {
        // Producer-stall clock-advance regression across per-source TTLs:
        // TSENS 10 s, EC Battery 30 s (GaokunEcBus::isBatteryTelemetryFresh), EC NTC 45 s.
        populateLiveSources();
        gUseClockTtl = true;
        gClockMs = 1000ULL;
        gTsensUpdatedMs = 1000ULL;
        gEcBatUpdatedMs = 1000ULL;
        gEcNtcSnap.clear();
        for (size_t ch = 0U; ch < gaokun_ec::kNtcChannelCount; ++ch) {
            gEcNtcSnap.deciC[ch] = 375;
            gEcNtcSnap.sampleMs[ch] = 1000ULL;
            gEcNtcSnap.validMask |= (1U << ch);
        }
        gEcNtcSnap.recomputeSummary();

        gaokun_hid_sensors_start();
        assert(gRegisteredSensors.size() == kSensorCount);

        auto expectSensor = [](unsigned idx, bool wantValid) {
            IOHIDEventService *s = gRegisteredSensors[idx];
            IOHIDEvent *ev = s->copyEvent(kSensors[idx].eventType, nullptr, 0u);
            IOHIDEvent *mev = s->copyMatchingEvent(nullptr);
            if (wantValid) {
                assert(ev != nullptr && mev != nullptr);
                ev->release();
                mev->release();
            } else {
                assert(ev == nullptr && mev == nullptr);
            }
        };

        // 1. t = 11000 ms (age == 10000 ms): ALL 14 sensors fresh.
        gClockMs = 11000ULL;
        for (unsigned i = 0u; i < kSensorCount; ++i) expectSensor(i, true);

        // 2. t = 11001 ms (age == 10001 ms): 11 TSENS expire; 3 EC sensors stay fresh.
        gClockMs = 11001ULL;
        for (unsigned i = 0u; i <= kPcieNvme; ++i) expectSensor(i, false);
        expectSensor(kEcChassis, true);
        expectSensor(kEcBatTemp, true);
        expectSensor(kEcBatVolt, true);

        // 3. t = 31000 ms (age == 30000 ms): EC Battery exact 30 s boundary still fresh.
        gClockMs = 31000ULL;
        expectSensor(kEcChassis, true);
        expectSensor(kEcBatTemp, true);
        expectSensor(kEcBatVolt, true);

        // 4. t = 31001 ms (age == 30001 ms): stalled EC Battery expires -> nullptr
        //    (even while gEcBatPresent remains true!), EC Chassis NTC (45 s) stays fresh.
        gClockMs = 31001ULL;
        expectSensor(kEcChassis, true);
        expectSensor(kEcBatTemp, false);
        expectSensor(kEcBatVolt, false);

        // 5. t = 46000 ms (age == 45000 ms): EC Chassis NTC exact 45 s boundary still fresh.
        gClockMs = 46000ULL;
        expectSensor(kEcChassis, true);
        expectSensor(kEcBatTemp, false);
        expectSensor(kEcBatVolt, false);

        // 6. t = 46001 ms (age == 45001 ms): ALL 14 sensors expired -> nullptr.
        gClockMs = 46001ULL;
        for (unsigned i = 0u; i < kSensorCount; ++i) expectSensor(i, false);

        // 7. Fresh EC Battery publish at t = 46001 ms restores EC Battery Pack & Voltage immediately.
        gEcBatUpdatedMs = 46001ULL;
        expectSensor(kEcBatTemp, true);
        expectSensor(kEcBatVolt, true);
        expectSensor(kEcChassis, false);

        for (auto *s : gRegisteredSensors) {
            s->stop(gRegisteredBus[0]);
            s->detach(gRegisteredBus[0]);
        }
        gRegisteredBus[0]->stop(gPlatform);
        gRegisteredBus[0]->detach(gPlatform);
        delete gFakeEsMeta;
        gPlatform->release();
        puts("PASS GaokunHidSensors.cpp per-source TTL stall expiry (10s/30s/45s) & recovery (ASan/UBSan)");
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
            src = work / "hid_sensors_integration_host.cpp"
            exe = work / "hid_sensors_integration_host"
            src.write_text(harness)
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", stubs_dir,
                    "-I", ROOT / "board/gaokun3/native",
                    src,
                    ROOT / "board/gaokun3/native/GaokunHidSensors.cpp",
                    "-o", exe,
                ],
                check=True,
            )
            for mode in ("disabled", "abi-mismatch", "live", "ttl-stall"):
                subprocess.run([exe, mode], check=True)

    def test_real_gaokun_perf_tsens_snapshot_raw_under_asan(self):
        """Compile real GaokunPerf.cpp under ASan/UBSan and verify gaokun_tsens_snapshot_raw()
        reads all 46 channels cleanly and returns false with zeroed masks once >10s stale."""
        sys.path.insert(0, str(ROOT / "tests"))
        from test_thermal_integration import PERF_STUB_HEADERS

        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/thread.h>
#include <mach/host_info.h>
#include "GaokunHidSensorsModel.h"
#include "GaokunTouchStats.h"

GaokunTouchStats gTouch{};
extern "C" {
void gaokun_perf_start(void);
void gaokun_tsens_poll_all(void);
bool gaokun_tsens_snapshot_raw(gaokun::thermal::TsensRaw46 *out);
bool gaokun_cpu8_online(void) { return true; }
void gaokun_dcvs_notify_input(void) {}
void gaokun_dcvs_set_panel_off(bool) {}
volatile uint32_t native_legacy_swap_accepted_count = 0;
volatile uint32_t gk_ws_jit_seen = 0;
}

struct StopWorker {};
static uint32_t gEpssRegs[0x4000 / 4] = {};
static uint32_t gTsens0[0x200 / 4] = {};
static uint32_t gTsens1[0x200 / 4] = {};
static uint32_t gTsens23[0x4000 / 4] = {};
static uint64_t gNowNs = 1000ULL * 1000000ULL;
static thread_continue_t gWorkerFn = nullptr;
static void *gWorkerArg = nullptr;

void *mock_perf_map(uint64_t pa, uint64_t len, unsigned opts) {
    if (pa == 0x18590000ULL) return gEpssRegs;
    if (pa == 0x0c263000ULL) { assert((opts & kIOMapReadOnly) != 0); return gTsens0; }
    if (pa == 0x0c265000ULL) { assert((opts & kIOMapReadOnly) != 0 && len == 0x200ULL); return gTsens1; }
    if (pa == 0x0c250000ULL) { assert((opts & kIOMapReadOnly) != 0 && len == 0x4000ULL); return gTsens23; }
    assert(false && "unexpected MMIO base mapped");
    return nullptr;
}

bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gkfq") && len >= 4) { *(uint32_t *)out = 1u; return true; }
    return false;
}
uint64_t mach_absolute_time(void) { return gNowNs; }
thread_t current_thread(void) { return nullptr; }
void thread_set_thread_name(thread_t, const char *) {}
kern_return_t kernel_thread_start(thread_continue_t fn, void *param, thread_t *out) {
    gWorkerFn = fn; gWorkerArg = param;
    if (out) *out = reinterpret_cast<thread_t>(1);
    return KERN_SUCCESS;
}
void thread_deallocate(thread_t) {}
void thread_terminate(thread_t) {}
extern "C" host_t mock_host_self(void) { return nullptr; }
extern "C" kern_return_t mock_host_statistics(host_t, host_flavor_t, host_info_t info, mach_msg_type_number_t *cnt) {
    auto *cpu = reinterpret_cast<host_cpu_load_info_data_t *>(info);
    cpu->cpu_ticks[CPU_STATE_USER] = 250;
    cpu->cpu_ticks[CPU_STATE_SYSTEM] = 50;
    cpu->cpu_ticks[CPU_STATE_IDLE] = 700;
    cpu->cpu_ticks[CPU_STATE_NICE] = 0;
    *cnt = HOST_CPU_LOAD_INFO_COUNT;
    return KERN_SUCCESS;
}
void IOSleep(unsigned) { throw StopWorker{}; }
wait_result_t assert_wait_timeout(event_t, int, uint32_t, uint32_t) { return THREAD_WAITING; }
void clear_wait(thread_t, wait_result_t) {}
void thread_wakeup(event_t) {}
wait_result_t thread_block(thread_continue_t) { throw StopWorker{}; }

static uint32_t mkTsens(int dC) { return (1u << 21) | (static_cast<uint32_t>(dC) & 0xfffu); }

int main() {
    auto setupDom = [](uint32_t base, const uint32_t *m, unsigned n, bool perCore) {
        gEpssRegs[(base + 0x00u) / 4u] = 1u;
        gEpssRegs[(base + 0xb0u) / 4u] = perCore ? 1u : 0u;
        for (unsigned i = 0; i < n; ++i)
            gEpssRegs[(base + 0x100u + 4u * i) / 4u] = (1u << 30) | (4u << 16) | m[i];
        gEpssRegs[(base + 0x100u + 4u * n) / 4u] = (1u << 30) | (4u << 16) | m[n - 1];
        gEpssRegs[(base + 0x20u) / 4u] = m[0];
    };
    static constexpr uint32_t kL3[3] = {66u, 78u, 88u};
    static constexpr uint32_t kLit[6] = {43u, 58u, 76u, 87u, 110u, 125u};
    static constexpr uint32_t kBig[6] = {50u, 67u, 81u, 91u, 125u, 140u};
    setupDom(0x0000u, kL3, 3, false);
    setupDom(0x1000u, kLit, 6, true);
    setupDom(0x2000u, kBig, 6, true);

    assert(!gaokun_tsens_snapshot_raw(nullptr));

    gaokun::thermal::TsensRaw46 raw{};
    assert(!gaokun_tsens_snapshot_raw(&raw));
    assert((raw.m0 | raw.m1 | raw.m2 | raw.m3) == 0u);

    for (unsigned ch = 0u; ch < 14u; ++ch) gTsens0[(0x00a0u + ch * 4u) / 4u] = mkTsens(400 + int(ch) * 5);
    for (unsigned ch = 0u; ch < 16u; ++ch) gTsens1[(0x00a0u + ch * 4u) / 4u] = mkTsens(410 + int(ch) * 5);
    for (unsigned ch = 0u; ch < 11u; ++ch) gTsens23[(0x1000u + 0x00a0u + ch * 4u) / 4u] = mkTsens(420 + int(ch) * 5);
    for (unsigned ch = 0u; ch < 5u; ++ch)  gTsens23[(0x2000u + 0x00a0u + ch * 4u) / 4u] = mkTsens(430 + int(ch) * 5);

    // Start EPSS worker once to map tsens0..1 & poll, then poll all 46 channels via real GaokunPerf.cpp
    gaokun_perf_start();
    assert(gWorkerFn != nullptr);
    try { gWorkerFn(gWorkerArg, 0); } catch (const StopWorker &) {}
    gaokun_tsens_poll_all();

    assert(gaokun_tsens_snapshot_raw(&raw));
    assert(raw.m0 == ((1u << 14u) - 1u));
    assert(raw.m1 == ((1u << 16u) - 1u));
    assert(raw.m2 == ((1u << 11u) - 1u));
    assert(raw.m3 == ((1u << 5u) - 1u));
    assert(raw.t2[8] == 460); // Iris Video VPU (tsens2[8])
    assert(raw.t2[7] == 455); // LPASS Audio DSP (tsens2[7])
    assert(raw.t1[14] == 480); // PCIe NVMe (tsens1[14])
    assert(raw.t1[15] == 485); // LPDDR5 Ch0 (tsens1[15])
    assert(raw.t2[6] == 450);  // LPDDR5 Ch1 (tsens2[6])

    // Verify all 11 SoC HID sensors extract cleanly from real snapshot
    gaokun::hid_sensors::SensorSources src{};
    src.tsens = raw;
    src.tsensValid = true;
    for (unsigned i = 0u; i <= gaokun::hid_sensors::kPcieNvme; ++i) {
        const auto r = gaokun::hid_sensors::extractSensorReading(
            static_cast<gaokun::hid_sensors::SensorId>(i), src);
        assert(r.valid && r.fixedQ16 >= (40 << 16) && r.fixedQ16 <= (60 << 16));
    }

    // Advance clock past 10s staleness window -> snapshot MUST expire to false & 0 masks!
    gNowNs += 11000ULL * 1000000ULL;
    assert(!gaokun_tsens_snapshot_raw(&raw));
    assert((raw.m0 | raw.m1 | raw.m2 | raw.m3) == 0u);

    puts("PASS GaokunPerf.cpp gaokun_tsens_snapshot_raw 46-ch & >10s expiry (ASan/UBSan)");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as td:
            work = Path(td)
            stubs_dir = work / "stubs"
            for rel, text in PERF_STUB_HEADERS.items():
                p = stubs_dir / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)
            perf_src = (ROOT / "board/gaokun3/native/GaokunPerf.cpp").read_text()
            perf_src = perf_src.replace('__asm__ volatile("dsb ld" ::: "memory");',
                                        '__atomic_thread_fence(__ATOMIC_ACQUIRE);')
            perf_src = perf_src.replace('__asm__ volatile("dsb sy" ::: "memory");',
                                        '__atomic_thread_fence(__ATOMIC_SEQ_CST);')
            perf_copy = work / "GaokunPerfTest.cpp"
            perf_copy.write_text(perf_src)
            src = work / "perf_raw_snapshot_host.cpp"
            exe = work / "perf_raw_snapshot_host"
            src.write_text(harness)
            subprocess.run(
                [
                    "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                    "-Wno-unused-parameter", "-DGK3_MAIN=1",
                    "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                    "-I", stubs_dir,
                    "-I", ROOT / "board/gaokun3/native",
                    "-I", ROOT / "gpu/native",
                    src,
                    perf_copy,
                    "-o", exe,
                ],
                check=True,
            )
            subprocess.run([exe], check=True)

    def test_device_package_whitelists_hid_sensors_switch(self):
        env = dict(os.environ)
        if not (ROOT / ".build/26C62/layout.json").is_file():
            env.setdefault("GK3_OS", "26C5035r")
        subprocess.run(
            [
                sys.executable, "-c",
                f"import sys; sys.path.insert(0, {str(ROOT / 'tools/_lib')!r}); "
                "import device_package as dp\n"
                "assert dp.HID_SENSORS == 'gaokun-hid-sensors'\n"
                "for v in ('0', '1'):\n"
                "    assert dp.effective(f'gaokun-hid-sensors={v}').get('gaokun-hid-sensors') == v\n"
                "for bad in ('gaokun-hid-sensors=2', 'gaokun-hid-sensors=-1', 'gaokun-hid-sensors=01', "
                "            'gaokun-hid-sensors=abc', 'gaokun-hid-sensors=1 gaokun-hid-sensors=0'):\n"
                "    try:\n"
                "        dp.effective(bad)\n"
                "    except ValueError:\n"
                "        pass\n"
                "    else:\n"
                "        raise AssertionError(f'expected rejection for {bad}')\n",
            ],
            env=env,
            check=True,
        )

    def test_release_apfs_hid_event_service_fixture_326_slots(self):
        cai_candidates = [
            ROOT / ".build/upstream/UniXNU-caihong",
            ROOT.parents[1] / "gaokun3-macos/.build/upstream/UniXNU-caihong",
        ]
        cai = next((p for p in cai_candidates if (p / ".git").exists()), None)
        if cai is None:
            self.skipTest("UniXNU-caihong upstream repo not cached")
        env = dict(os.environ)
        env["GK3_OS"] = "26C5035r"
        env["GK3_UPSTREAM_DIR"] = str(cai.parent)
        out = subprocess.check_output(
            [
                sys.executable, "-c",
                f"import sys; sys.path.insert(0, {str(ROOT / 'tools/_lib')!r}); "
                "import release_apfs; print(release_apfs.fixture('hid-event-service'))",
            ],
            env=env,
            text=True,
        )
        spec = json.loads(out)
        self.assertEqual(len(spec["slots"]), 326)
        self.assertEqual(int(spec["instance_size"], 16), 0xC8)
        self.assertIn("__ZN10IOHIDEvent16temperatureEventEyij", spec["bindings"])
        self.assertIn("__ZN10IOHIDEvent10powerEventEyxjjj", spec["bindings"])


if __name__ == "__main__":
    unittest.main()
