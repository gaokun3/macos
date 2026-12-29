#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Offline contract and generated-driver ASan/UBSan recovery tests for display/lid standby."""

import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(ROOT / "tools/_lib"))
import board_drivers


STUB_HEADERS = {
    "IOKit/IOLib.h": r"""
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <stdarg.h>
typedef int IOReturn;
typedef int OSReturn;
enum { kIOReturnSuccess = 0, kIOReturnBadArgument = -536870206, kIOReturnNotReady = -536870184 };
enum { kIOMapAnywhere = 1, kIOMapInhibitCache = 2 };
inline void IOLog(const char *, ...) {}
void IOSleep(unsigned ms);
void IODelay(unsigned us);
""",
    "IOKit/IOLocks.h": r"""
#pragma once
#include <mutex>
struct IOLock { std::mutex mu; };
inline IOLock *IOLockAlloc() { return new IOLock(); }
inline void IOLockFree(IOLock *l) { delete l; }
inline void IOLockLock(IOLock *l) { if (l) l->mu.lock(); }
inline void IOLockUnlock(IOLock *l) { if (l) l->mu.unlock(); }
""",
    "mach/kmod.h": r"""
#pragma once
struct kmod_info_t { const char *name; };
""",
    "mach/mach_time.h": r"""
#pragma once
#include <stdint.h>
#ifndef NSEC_PER_MSEC
#define NSEC_PER_MSEC 1000000ULL
#endif
uint64_t mach_absolute_time(void);
inline void nanoseconds_to_absolutetime(uint64_t ns, uint64_t *abs) { *abs = ns; }
""",
    "pexpert/pexpert.h": r"""
#pragma once
#include <stdint.h>
#include <stddef.h>
bool PE_parse_boot_argn(const char *arg, void *out, int len);
""",
    "kern/thread.h": r"""
#pragma once
typedef int kern_return_t;
typedef int wait_result_t;
typedef void *thread_t;
typedef void (*thread_continue_t)(void *, wait_result_t);
enum { KERN_SUCCESS = 0 };
thread_t current_thread(void);
void thread_set_thread_name(thread_t, const char *);
kern_return_t kernel_thread_start(thread_continue_t fn, void *param, thread_t *out);
void thread_deallocate(thread_t);
void thread_terminate(thread_t);
""",
    "libkern/c++/OSMetaClass.h": r"""
#pragma once
#include <string.h>
class OSSymbol;
class OSObject {
public:
    mutable int refs = 1;
    virtual ~OSObject() = default;
    virtual void retain() const { ++refs; }
    virtual void release() const { if (--refs <= 0) delete this; }
};
class OSMetaClass {
public:
    const char *name;
    OSMetaClass(const char *n = "OSObject") : name(n) {}
    static void *preModLoad(const char *) { static int h = 1; return &h; }
    static int postModLoad(void *) { return 0; }
    static const OSMetaClass *getMetaClassWithName(const OSSymbol *);
};
#define OSSafeReleaseNULL(x) do { if (x) { (x)->release(); (x) = nullptr; } } while (0)
#define OSTypeAlloc(T) (new T())
#define OSDynamicCast(T, obj) dynamic_cast<T *>(obj)
#define OSDeclareDefaultStructors(T) \
public: \
    class MetaClass : public OSMetaClass { \
    public: \
        MetaClass(const char *n = #T) : OSMetaClass(n) {} \
    }; \
    static const OSMetaClass *const metaClass; \
    static const OSMetaClass *const superClass; \
    static MetaClass gMetaClass; \
    T(const OSMetaClass *m = &gMetaClass); \
    virtual ~T(); \
    virtual const OSMetaClass *getMetaClass() const;
#define OSMetaClassConstructorInit(T, S, _)
#define OSDefineDefaultStructors(T, S)
#define OSDefineMetaClassAndStructors(T, S) \
    const OSMetaClass *const T::metaClass = &T::gMetaClass; \
    const OSMetaClass *const T::superClass = &S::gMetaClass; \
    T::MetaClass T::gMetaClass(#T); \
    T::T(const OSMetaClass *m) : S(m) {} \
    T::~T() = default; \
    const OSMetaClass *T::getMetaClass() const { return &gMetaClass; }
""",
    "libkern/c++/OSSymbol.h": r"""
#pragma once
#include <libkern/c++/OSMetaClass.h>
#include <string>
class OSString : public OSObject {
public:
    std::string str;
    explicit OSString(const char *s) : str(s ? s : "") {}
    const char *getCStringNoCopy() const { return str.c_str(); }
    static OSString *withCString(const char *s) { return new OSString(s); }
};
class OSSymbol : public OSString {
public:
    explicit OSSymbol(const char *s) : OSString(s) {}
    static const OSSymbol *withCString(const char *s) { return new OSSymbol(s); }
};
inline const OSMetaClass *OSMetaClass::getMetaClassWithName(const OSSymbol *sym) {
    static OSMetaClass appleBl("AppleARMBacklight");
    if (sym && sym->str == "AppleARMBacklight") return &appleBl;
    return nullptr;
}
""",
    "libkern/c++/OSBoolean.h": r"""
#pragma once
#include <libkern/c++/OSMetaClass.h>
class OSBoolean : public OSObject {
public:
    bool val;
    explicit OSBoolean(bool v) : val(v) {}
    bool getValue() const { return val; }
    void release() const override {}
};
inline OSBoolean gTrueBool(true);
inline OSBoolean gFalseBool(false);
#define kOSBooleanTrue (&gTrueBool)
#define kOSBooleanFalse (&gFalseBool)
""",
    "libkern/c++/OSNumber.h": r"""
#pragma once
#include <libkern/c++/OSMetaClass.h>
#include <stdint.h>
class OSNumber : public OSObject {
public:
    uint64_t val;
    unsigned bits;
    OSNumber(uint64_t v, unsigned b) : val(v), bits(b) {}
    uint32_t unsigned32BitValue() const { return static_cast<uint32_t>(val); }
    static OSNumber *withNumber(uint64_t v, unsigned b) { return new OSNumber(v, b); }
};
""",
    "libkern/c++/OSData.h": r"""
#pragma once
#include <libkern/c++/OSMetaClass.h>
#include <vector>
#include <stdint.h>
class OSData : public OSObject {
public:
    std::vector<uint8_t> bytes;
    static OSData *withBytes(const void *p, unsigned len) {
        auto *d = new OSData();
        const auto *b = static_cast<const uint8_t *>(p);
        d->bytes.assign(b, b + len);
        return d;
    }
};
""",
    "libkern/c++/OSDictionary.h": r"""
#pragma once
#include <libkern/c++/OSSymbol.h>
#include <map>
#include <string>
class OSDictionary : public OSObject {
public:
    std::map<std::string, OSObject *> map;
    ~OSDictionary() override {
        for (auto &kv : map) if (kv.second) kv.second->release();
    }
    static OSDictionary *withCapacity(unsigned) { return new OSDictionary(); }
    bool setObject(const char *k, OSObject *v) {
        if (v) v->retain();
        auto it = map.find(k);
        if (it != map.end() && it->second) it->second->release();
        map[k] = v;
        return true;
    }
    bool setObject(const OSSymbol *k, OSObject *v) {
        if (k) return setObject(k->getCStringNoCopy(), v);
        return false;
    }
    OSObject *getObject(const char *k) const {
        auto it = map.find(k);
        return it == map.end() ? nullptr : it->second;
    }
    void removeObject(const char *k) {
        auto it = map.find(k);
        if (it != map.end()) {
            if (it->second) it->second->release();
            map.erase(it);
        }
    }
};
""",
    "IOKit/IODeviceMemory.h": r"""
#pragma once
#include <libkern/c++/OSMetaClass.h>
#include <stdint.h>
void *mock_map_range(uint64_t base, uint64_t size);
class IOMemoryMap : public OSObject {
public:
    void *va;
    explicit IOMemoryMap(void *p) : va(p) {}
    uintptr_t getVirtualAddress() const { return reinterpret_cast<uintptr_t>(va); }
};
class IODeviceMemory : public OSObject {
public:
    uint64_t base, size;
    IODeviceMemory(uint64_t b, uint64_t s) : base(b), size(s) {}
    static IODeviceMemory *withRange(uint64_t b, uint64_t s) { return new IODeviceMemory(b, s); }
    IOMemoryMap *map(unsigned = 0) {
        void *p = mock_map_range(base, size);
        return p ? new IOMemoryMap(p) : nullptr;
    }
};
""",
    "IOKit/IOWorkLoop.h": r"""
#pragma once
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
class IOTimerEventSource;
class IOWorkLoop : public OSObject {
public:
    using Action = IOReturn (*)(OSObject *, void *, void *, void *, void *);
    static IOWorkLoop *workLoop() { return new IOWorkLoop(); }
    IOReturn addEventSource(IOTimerEventSource *) { return kIOReturnSuccess; }
    IOReturn runAction(Action act, OSObject *owner, void *a0 = nullptr, void *a1 = nullptr,
                       void *a2 = nullptr, void *a3 = nullptr) {
        return act(owner, a0, a1, a2, a3);
    }
};
""",
    "IOKit/IOTimerEventSource.h": r"""
#pragma once
#include <IOKit/IOLib.h>
#include <libkern/c++/OSMetaClass.h>
#include <vector>
class IOTimerEventSource : public OSObject {
public:
    using Action = void (*)(OSObject *, IOTimerEventSource *);
    OSObject *owner;
    Action action;
    bool armed = false;
    uint64_t delayUs = 0;
    static inline std::vector<IOTimerEventSource *> all;
    IOTimerEventSource(OSObject *o, Action a) : owner(o), action(a) { all.push_back(this); }
    static IOTimerEventSource *timerEventSource(OSObject *o, Action a) {
        return new IOTimerEventSource(o, a);
    }
    IOReturn setTimeoutUS(uint32_t us) { armed = true; delayUs = us; return kIOReturnSuccess; }
    IOReturn setTimeoutMS(uint32_t ms) { armed = true; delayUs = uint64_t(ms) * 1000ULL; return kIOReturnSuccess; }
    void cancelTimeout() { armed = false; delayUs = 0; }
    bool fire() {
        if (!armed) return false;
        armed = false;
        delayUs = 0;
        action(owner, this);
        return true;
    }
};
""",
    "IOKit/pwr_mgt/IOPM.h": r"""
#pragma once
#include <stdint.h>
constexpr uint32_t kIOPMClamshellClosed = 1U << 0;
constexpr uint32_t kIOPMClamshellOpened = 1U << 1;
""",
    "IOKit/pwr_mgt/RootDomain.h": r"""
#pragma once
#include <stdint.h>
#include <vector>
class IOPMrootDomain {
public:
    std::vector<uint32_t> notifications;
    void receivePowerNotification(uint32_t msg) { notifications.push_back(msg); }
};
""",
    "IOKit/IOPlatformExpert.h": r"""
#pragma once
class IOPlatformExpert {};
""",
    "IOKit/IOService.h": r"""
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSData.h>
class IOService : public OSObject {
public:
    static inline OSMetaClass gMetaClass{"IOService"};
    static inline IOPlatformExpert gPlatform{};
    static inline IOPMrootDomain gRootDomain{};
    static inline IOService *gLastRegistered = nullptr;
    OSDictionary *props = OSDictionary::withCapacity(8);
    std::string name;
    explicit IOService(const OSMetaClass * = nullptr) {}
    ~IOService() override { if (props) props->release(); }
    virtual bool init(OSDictionary * = nullptr) { return true; }
    virtual bool attach(void *) { return true; }
    virtual void registerService() { gLastRegistered = this; }
    virtual IOReturn setProperties(OSObject *) { return kIOReturnSuccess; }
    void setName(const char *n) { name = n ? n : ""; }
    void setProperty(const char *k, OSObject *v) { props->setObject(k, v); }
    void setProperty(const char *k, bool v) { props->setObject(k, v ? kOSBooleanTrue : kOSBooleanFalse); }
    void setProperty(const char *k, const char *v) {
        auto *s = OSString::withCString(v);
        props->setObject(k, s);
        s->release();
    }
    void removeProperty(const char *k) { props->removeObject(k); }
    static IOPlatformExpert *getPlatform() { return &gPlatform; }
    static IOPMrootDomain *getPMRootDomain() { return &gRootDomain; }
};
""",
    "IOKit/pwr_mgt/IOPMPowerSource.h": r"""
#pragma once
#include <IOKit/IOService.h>
class IOPMPowerSource : public IOService {
public:
    static inline OSMetaClass gMetaClass{"IOPMPowerSource"};
    OSDictionary *properties = OSDictionary::withCapacity(16);
    bool installed = false, extConn = false, charging = false, critical = false;
    unsigned curCap = 0, maxCap = 0, voltage = 0, cycles = 0, timeRem = 0;
    int amperage = 0;
    unsigned updates = 0;
    explicit IOPMPowerSource(const OSMetaClass *m = nullptr) : IOService(m) {}
    ~IOPMPowerSource() override { if (properties) properties->release(); }
    void setPSProperty(const OSSymbol *k, OSObject *v) { properties->setObject(k, v); }
    void setBatteryInstalled(bool v) { installed = v; }
    void setExternalConnected(bool v) { extConn = v; }
    void setExternalChargeCapable(bool) {}
    void setIsCharging(bool v) { charging = v; }
    void setAtCriticalLevel(bool v) { critical = v; }
    void setCurrentCapacity(unsigned v) { curCap = v; }
    void setMaxCapacity(unsigned v) { maxCap = v; }
    void setVoltage(unsigned v) { voltage = v; }
    void setAmperage(int v) { amperage = v; }
    void setCycleCount(unsigned v) { cycles = v; }
    void setTimeRemaining(unsigned v) { timeRem = v; }
    void updateStatus() { ++updates; }
};
""",
}


def write_stubs(stub_dir: Path):
    for rel, content in STUB_HEADERS.items():
        p = stub_dir / rel
        p.parent.mkdir(parents=True, exist_ok=True)
        p.write_text(content)


class TestLidStandby(unittest.TestCase):
    def test_backlight_and_battery_patches_apply_cleanly_to_pinned_r35(self):
        if not (board_drivers.R35 / ".git").exists():
            self.skipTest("pinned Gaokun3-UniXNU checkout not fetched in this offline tree")
        with tempfile.TemporaryDirectory() as tmp:
            out = Path(tmp)
            board_drivers.prepare(out)
            bl = (out / "GaokunBacklight.cpp").read_text()
            ec = (out / "GaokunEcBattery.cpp").read_text()
            self.assertIn('#include "GaokunLidStandby.h"', bl)
            self.assertIn("0x80150053U", bl)
            self.assertIn("0x80152453U", bl)
            self.assertIn("gaokun_backlight_set_lid", bl)
            self.assertIn("gaokun_bl_is_off", bl)
            self.assertIn("gaokun_perf_set_panel_off", bl)
            self.assertIn("wrUncertain", bl)
            self.assertIn("requestedTarget", bl)
            self.assertIn("Precheck::TransientBusy", bl)
            self.assertNotIn("NativeSandboxGrant", bl)
            self.assertNotIn("inject_power_tap", bl)

            self.assertIn('#include "GaokunLidStandby.h"', ec)
            self.assertIn("receivePowerNotification", ec)
            self.assertIn("kIOPMClamshellClosed", ec)
            self.assertIn("kIOPMClamshellOpened", ec)
            self.assertIn("gaokun_backlight_set_lid", ec)
            self.assertIn("gaokun_ec_is_lid_closed", ec)
            self.assertIn("ecBackoffMs", ec)
            self.assertNotIn("inject_power_tap", ec)
            self.assertNotIn("NativeSandboxGrant", ec)

    def test_generated_backlight_recovery_and_midfade_under_asan(self):
        if not (board_drivers.R35 / ".git").exists():
            self.skipTest("pinned Gaokun3-UniXNU checkout not fetched in this offline tree")
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            write_stubs(stubs)
            gen = work / "gen"
            gen.mkdir()
            board_drivers.prepare(gen)

            bl_src = (gen / "GaokunBacklight.cpp").read_text()
            # Route MMIO through mock hooks for deterministic DSI fault/busy injection on any host CPU.
            rd_orig = "uint32_t rd32(volatile uint32_t *base, uint32_t off) {\n    return base[off / 4U];\n}"
            wr_orig = 'void wr32(volatile uint32_t *base, uint32_t off, uint32_t val) {\n    base[off / 4U] = val;\n    __asm__ volatile("dsb sy" ::: "memory");\n}'
            self.assertIn(rd_orig, bl_src)
            self.assertIn(wr_orig, bl_src)
            bl_src = bl_src.replace(
                rd_orig,
                'extern "C" uint32_t mock_dsi_rd32(volatile uint32_t *, uint32_t);\n'
                'uint32_t rd32(volatile uint32_t *base, uint32_t off) { return mock_dsi_rd32(base, off); }',
                1,
            ).replace(
                wr_orig,
                'extern "C" void mock_dsi_wr32(volatile uint32_t *, uint32_t, uint32_t);\n'
                'void wr32(volatile uint32_t *base, uint32_t off, uint32_t val) { mock_dsi_wr32(base, off, val); }',
                1,
            )
            (gen / "GaokunBacklightTest.cpp").write_text(bl_src)

            harness = work / "harness_bl.cpp"
            harness.write_text(r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <vector>
#include <string>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>

kmod_info_t g_kernel_kmod_info = {"test"};
extern "C" int gaokun_backlight_sysctl_anchor(void) { return 0; }
extern "C" void gaokun_backlight_probe(void);
extern "C" void gaokun_backlight_set_lid(bool closed);
extern "C" uint32_t gaokun_bl_is_off(void);
extern "C" int gaokun_backlight_get_percent(void);
extern "C" void gaokun_bl_stats(char *s, size_t n);
extern "C" void gaokun_backlight_static_init(void) __asm__("__GLOBAL__sub_I_GaokunBacklight.cpp");
extern "C" void __GLOBAL__sub_I_GaokunBacklight_stub(void) {}
void gaokun_backlight_static_init(void) {}

static uint64_t gNowNs = 0;
uint64_t mach_absolute_time(void) { return gNowNs; }
void IOSleep(unsigned) {}
static unsigned gDelayCalls = 0;
void IODelay(unsigned) { ++gDelayCalls; }

bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gaokun-bl") && len >= 4) { *(uint32_t *)out = 1U; return true; }
    if (!strcmp(arg, "gaokun-bl-control") && len >= 4) { *(uint32_t *)out = 1U; return true; }
    return false;
}

static std::vector<bool> gPerfPanelOffEvents;
extern "C" void gaokun_perf_set_panel_off(bool off) {
    gPerfPanelOffEvents.push_back(off);
}

struct MockDsiHost {
    uint32_t regs[0x400 / 4] = {};
    uint32_t fifo[4] = {};
    unsigned fifoPos = 0;
};
static MockDsiHost gHost[2];
struct DcsEvent { uint32_t w0, w1, dmaLen; };
static std::vector<DcsEvent> gDcsLog;
static int gPanelDbv = 0x4ff;
static bool gPanelWrOn = true;
// Inject transient STATUS0 busy on DSI0 precheck for N reads after trigger threshold.
static int gBusyAfterWrites = -1;
static int gBusyRemaining = 0;
static int gDsi0WrCount = 0;
static bool gInjectHardAckFault = false;

void *mock_map_range(uint64_t base, uint64_t) {
    if (base == 0x0AE94000ULL) return gHost[0].regs;
    if (base == 0x0AE96000ULL) return gHost[1].regs;
    return nullptr;
}

static int hostIndex(volatile uint32_t *base) {
    if (base == gHost[0].regs) return 0;
    if (base == gHost[1].regs) return 1;
    assert(false);
    return -1;
}

extern "C" uint32_t mock_dsi_rd32(volatile uint32_t *base, uint32_t off) {
    const int idx = hostIndex(base);
    if (off == 0x008U && idx == 0) { // kRegStatus0
        // Inject busy only on precheck reads (when TPG FIFO is not currently armed).
        if (gHost[0].regs[0x15CU / 4U] == 0U && gBusyRemaining > 0 &&
            (gBusyAfterWrites < 0 || gDsi0WrCount >= gBusyAfterWrites)) {
            --gBusyRemaining;
            return 0x9U; // bit 3 video busy | bit 0 cmd engine busy
        }
        return 0x8U; // normal active video mode
    }
    if (off == 0x068U && gInjectHardAckFault) return 0x1U; // kRegAckErrStatus
    return gHost[idx].regs[off / 4U];
}

extern "C" void mock_dsi_wr32(volatile uint32_t *base, uint32_t off, uint32_t val) {
    const int idx = hostIndex(base);
    auto &h = gHost[idx];
    if (off == 0x110U) {
        // DSI_INTR_CTRL: mask bits RW, status bits W1C.
        h.regs[off / 4U] = (h.regs[off / 4U] & ~val & ~0x02220202U) | (val & 0x02220202U);
        return;
    }
    h.regs[off / 4U] = val;
    if (off == 0x1ECU && val == 1U) {
        h.fifoPos = 0;
    } else if (off == 0x17CU) {
        if (h.fifoPos < 4U) h.fifo[h.fifoPos++] = val;
    } else if (off == 0x090U && val == 1U) { // kRegTrigDma
        h.regs[0x110U / 4U] |= 1U; // kIntrCmdDmaDone
        if (idx == 0) {
            ++gDsi0WrCount;
            const uint32_t w0 = h.fifo[0], w1 = h.fifo[1], len = h.regs[0x048U / 4U];
            gDcsLog.push_back({w0, w1, len});
            if (w0 == 0x80150053U) gPanelWrOn = false;
            else if (w0 == 0x80152453U) gPanelWrOn = true;
            else if (w0 == 0xC0390003U && (w1 & 0xFFU) == 0x51U) {
                gPanelDbv = int(((w1 >> 8) & 0xFU) << 8 | ((w1 >> 16) & 0xFFU));
            }
        }
    }
}

static IOReturn sendBrightness(IOService *svc, int32_t level, uint32_t fadeMs = 0) {
    auto *dict = OSDictionary::withCapacity(2);
    auto *b = OSNumber::withNumber(static_cast<uint64_t>(uint32_t(level)), 32);
    dict->setObject("brightness", b);
    if (fadeMs > 0) {
        auto *fp = OSNumber::withNumber((uint64_t(fadeMs) << 16) / 1000ULL, 32);
        dict->setObject("FadePeriod", fp);
        fp->release();
    }
    IOReturn r = svc->setProperties(dict);
    b->release();
    dict->release();
    return r;
}

static void fireAllReady() {
    bool any = true;
    while (any) {
        any = false;
        for (auto *t : IOTimerEventSource::all) {
            if (t->armed && t->delayUs <= 1U) {
                t->fire();
                any = true;
            }
        }
    }
}

static IOTimerEventSource *findArmedByDelayMs(uint32_t ms) {
    for (auto *t : IOTimerEventSource::all) {
        if (t->armed && t->delayUs == uint64_t(ms) * 1000ULL) return t;
    }
    return nullptr;
}

int main() {
    for (int i = 0; i < 2; ++i) {
        gHost[i].regs[0x000U / 4U] = 0x20040000U; // kRegHwVersion
        gHost[i].regs[0x004U / 4U] = 0x3U;        // ENABLE | VID_MODE_EN
        gHost[i].regs[0x008U / 4U] = 0x8U;        // video engine active
    }

    gaokun_backlight_probe();
    IOService *svc = IOService::gLastRegistered;
    assert(svc != nullptr);
    assert(gaokun_bl_is_off() == 0U);

    // 1. Set brightness to 1800, then verify normal display sleep and wake + perf callback.
    assert(sendBrightness(svc, 1800) == kIOReturnSuccess);
    fireAllReady();
    assert(gPanelDbv == 1800 && gPanelWrOn && gaokun_bl_is_off() == 0U);
    assert(gPerfPanelOffEvents.empty());

    assert(sendBrightness(svc, 0) == kIOReturnSuccess);
    fireAllReady();
    assert(gPanelDbv == 0 && !gPanelWrOn && gaokun_bl_is_off() == 1U);
    assert(gPerfPanelOffEvents.size() == 1 && gPerfPanelOffEvents.back() == true);

    assert(sendBrightness(svc, 1800) == kIOReturnSuccess);
    fireAllReady();
    assert(gPanelDbv == 1800 && gPanelWrOn && gaokun_bl_is_off() == 0U);
    assert(gPerfPanelOffEvents.size() == 2 && gPerfPanelOffEvents.back() == false);

    // 2a. Partial DSI blank with a single transient busy precheck before WRCTRLD=0x00:
    // inline bounded retry recovers without failing or needing timer retry.
    gBusyAfterWrites = gDsi0WrCount + 1; // let DBV=0 succeed, inject 1 busy before WRCTRLD=0x00
    gBusyRemaining = 1;
    gaokun_backlight_set_lid(true);
    fireAllReady();
    assert(gDelayCalls >= 1U);
    assert(gPanelDbv == 0 && !gPanelWrOn && gaokun_bl_is_off() == 1U);
    assert(gPerfPanelOffEvents.size() == 3 && gPerfPanelOffEvents.back() == true);
    gaokun_backlight_set_lid(false);
    fireAllReady();
    assert(gPanelDbv == 1800 && gPanelWrOn && gaokun_bl_is_off() == 0U);
    assert(gPerfPanelOffEvents.size() == 4 && gPerfPanelOffEvents.back() == false);

    // 2b. KawaiiHachimi P1 repro: DBV=0 succeeds, then WRCTRLD=0x00 hits sustained busy
    // exceeding inline retries (4 polls). Panel DBV is 0, cached state must be invalidated,
    // retry timer armed, txFail stays 0, and reopening lid emits WRCTRLD=0x24 + DBV=1800!
    gBusyAfterWrites = gDsi0WrCount + 1; // let DBV=0 succeed, fail WRCTRLD with Busy
    gBusyRemaining = 4;
    const size_t logBefore = gDcsLog.size();
    gaokun_backlight_set_lid(true);
    fireAllReady();
    assert(gPanelDbv == 0);
    assert(gDcsLog.size() == logBefore + 1); // only DBV=0 went out before busy
    assert(findArmedByDelayMs(10U) != nullptr); // retryTimer armed for 10ms
    char stats[160] = {};
    gaokun_bl_stats(stats, sizeof(stats));
    assert(strstr(stats, "failed=0") != nullptr);

    // Reopen lid now (busy has cleared): MUST emit WRCTRLD=0x24 AND DBV=1800!
    const size_t logBeforeReopen = gDcsLog.size();
    gaokun_backlight_set_lid(false);
    fireAllReady();
    assert(gDcsLog.size() == logBeforeReopen + 2);
    assert(gDcsLog[logBeforeReopen].w0 == 0x80152453U);
    assert(gDcsLog[logBeforeReopen + 1].w0 == 0xC0390003U);
    assert(gPanelDbv == 1800 && gPanelWrOn && gaokun_bl_is_off() == 0U);
    // Subsequent brightness request MUST NOT return kIOReturnNotReady!
    assert(sendBrightness(svc, 2200) == kIOReturnSuccess);
    fireAllReady();
    assert(gPanelDbv == 2200);

    // 2c. Sustained busy on blank while lid stays closed: retryTimer finishes blanking cleanly.
    gBusyAfterWrites = gDsi0WrCount + 1;
    gBusyRemaining = 4;
    gaokun_backlight_set_lid(true);
    fireAllReady();
    IOTimerEventSource *retryT = findArmedByDelayMs(10U);
    assert(retryT != nullptr);
    retryT->fire();
    assert(gPanelDbv == 0 && !gPanelWrOn && gaokun_bl_is_off() == 1U);
    assert(gPerfPanelOffEvents.back() == true);
    gaokun_backlight_set_lid(false);
    fireAllReady();
    assert(gPanelDbv == 2200 && gPanelWrOn && gaokun_bl_is_off() == 0U);
    assert(gPerfPanelOffEvents.back() == false);

    // 3. KawaiiHachimi P2 repro: closing mid-fade (1800 -> 0 over 100ms, close at 50ms -> ~900)
    // and reopening after deadline MUST keep panel at 0, NOT restore 900!
    assert(sendBrightness(svc, 1800) == kIOReturnSuccess);
    fireAllReady();
    assert(gPanelDbv == 1800);
    gNowNs = 1000ULL * NSEC_PER_MSEC;
    assert(sendBrightness(svc, 0, 100U) == kIOReturnSuccess);
    fireAllReady();
    gNowNs += 50ULL * NSEC_PER_MSEC;
    IOTimerEventSource *fadeT = findArmedByDelayMs(16U);
    assert(fadeT != nullptr);
    fadeT->fire();
    assert(gPanelDbv > 800 && gPanelDbv < 1000); // mid-fade ~900
    gaokun_backlight_set_lid(true);
    fireAllReady();
    assert(gDelayCalls >= 1U);
    assert(gPanelDbv == 0 && !gPanelWrOn && gaokun_bl_is_off() == 1U);
    assert(findArmedByDelayMs(16U) == nullptr); // fade cancelled
    gNowNs += 150ULL * NSEC_PER_MSEC;
    gaokun_backlight_set_lid(false);
    fireAllReady();
    assert(gPanelDbv == 0 && !gPanelWrOn && gaokun_bl_is_off() == 1U);

    // Reverse mid-fade: 0 -> 1800 over 100ms, close at 50ms (~900), reopen -> restores 1800!
    assert(sendBrightness(svc, 1800, 100U) == kIOReturnSuccess);
    fireAllReady();
    gNowNs += 50ULL * NSEC_PER_MSEC;
    fadeT = findArmedByDelayMs(16U);
    assert(fadeT != nullptr);
    fadeT->fire();
    assert(gPanelDbv > 800 && gPanelDbv < 1000);
    gaokun_backlight_set_lid(true);
    fireAllReady();
    assert(gPanelDbv == 0 && !gPanelWrOn);
    gaokun_backlight_set_lid(false);
    fireAllReady();
    assert(gPanelDbv == 1800 && gPanelWrOn && gaokun_bl_is_off() == 0U);

    // 4. Genuine hard DSI fault latches txFail and blocks further requests.
    gInjectHardAckFault = true;
    assert(sendBrightness(svc, 1000) == kIOReturnSuccess);
    fireAllReady();
    assert(sendBrightness(svc, 1200) == kIOReturnNotReady);
    gaokun_bl_stats(stats, sizeof(stats));
    assert(strstr(stats, "failed=1") != nullptr);

    puts("PASS generated GaokunBacklight ASan/UBSan recovery & mid-fade suite");
    return 0;
}
""")
            exe = work / "test_bl"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Wno-unused-parameter",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "board/gaokun3/native",
                gen / "GaokunBacklightTest.cpp", harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)

    def test_generated_ec_recovery_and_lid_optout_under_asan(self):
        if not (board_drivers.R35 / ".git").exists():
            self.skipTest("pinned Gaokun3-UniXNU checkout not fetched in this offline tree")
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs = work / "stubs"
            write_stubs(stubs)
            gen = work / "gen"
            gen.mkdir()
            board_drivers.prepare(gen)

            ec_src = (gen / "GaokunEcBattery.cpp").read_text()
            rd_orig = (
                '  static inline uint32_t rd32(volatile uint32_t *base, uint32_t off) {\n'
                '    uint32_t v = base[off >> 2];\n'
                '    __asm__ volatile("dsb ld" ::: "memory");\n'
                '    return v;\n'
                '  }'
            )
            wr_orig = (
                '  static inline void wr32(volatile uint32_t *base, uint32_t off, uint32_t v) {\n'
                '    __asm__ volatile("dsb st" ::: "memory");\n'
                '    base[off >> 2] = v;\n'
                '  }'
            )
            self.assertIn(rd_orig, ec_src)
            self.assertIn(wr_orig, ec_src)
            ec_src = ec_src.replace(
                rd_orig,
                '  static uint32_t rd32(volatile uint32_t *base, uint32_t off);',
                1,
            ).replace(
                wr_orig,
                '  static void wr32(volatile uint32_t *base, uint32_t off, uint32_t v);',
                1,
            )
            # Define out-of-line forwarding inside the TU right after struct EcI2c.
            marker = "struct EcSnapshot {"
            self.assertIn(marker, ec_src)
            ec_src = ec_src.replace(
                marker,
                'extern "C" uint32_t mock_ec_rd32(volatile uint32_t *, uint32_t);\n'
                'extern "C" void mock_ec_wr32(volatile uint32_t *, uint32_t, uint32_t);\n'
                'uint32_t EcI2c::rd32(volatile uint32_t *b, uint32_t o) { return mock_ec_rd32(b, o); }\n'
                'void EcI2c::wr32(volatile uint32_t *b, uint32_t o, uint32_t v) { mock_ec_wr32(b, o, v); }\n'
                + marker,
                1,
            )
            (gen / "GaokunEcTest.cpp").write_text(ec_src)

            harness = work / "harness_ec.cpp"
            harness.write_text(r"""
#include <assert.h>
#include <atomic>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <thread>
#include <vector>
#include <IOKit/pwr_mgt/IOPM.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/thread.h>
#include <mach/kmod.h>

kmod_info_t g_kernel_kmod_info = {"test"};
extern "C" void gaokun_ec_battery_probe(void);
extern "C" uint32_t gaokun_ec_is_lid_closed(void);
extern "C" void gaokun_ec_stats(char *s, size_t n);
extern "C" bool gaokun_ec_battery_telemetry(int *, bool *, unsigned *, int *, unsigned *, bool *, bool *);
extern "C" void gaokun_ec_static_init(void) __asm__("__GLOBAL__sub_I_GaokunEcBattery.cpp");
void gaokun_ec_static_init(void) {}

static uint32_t gBootLidArg = 1U;
bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!strcmp(arg, "gaokun-ec") && len >= 4) { *(uint32_t *)out = 1U; return true; }
    if (!strcmp(arg, "gaokun-ec-info") && len >= 4) { *(uint32_t *)out = 1U; return true; }
    if (!strcmp(arg, "gaokun-lid") && len >= 4) { *(uint32_t *)out = gBootLidArg; return true; }
    return false;
}

static std::vector<bool> gBacklightLidEvents;
extern "C" void gaokun_backlight_set_lid(bool closed) {
    gBacklightLidEvents.push_back(closed);
}

enum class BatMode { ProfileA, ProfileB, Absent, InvalidVoltage };
struct StopLoop {};
struct LidSample {
    bool err;
    uint8_t val;
    BatMode mode = BatMode::ProfileA;
};
static std::vector<LidSample> gLidFeed;
static size_t gLidConsumed = 0;
static BatMode gBatMode = BatMode::ProfileA;
static std::vector<unsigned> gPollSleeps;
static bool gSawFaultClearedAll = false;
static bool gSawAbsentClearedAll = false;
static bool gSawInvalidClearedAll = false;
static bool gConcurrentMode = false;

static thread_continue_t gThreadFn = nullptr;
static void *gThreadArg = nullptr;
thread_t current_thread(void) { return nullptr; }
void thread_set_thread_name(thread_t, const char *) {}
kern_return_t kernel_thread_start(thread_continue_t fn, void *param, thread_t *out) {
    gThreadFn = fn; gThreadArg = param; if (out) *out = reinterpret_cast<thread_t>(1);
    return KERN_SUCCESS;
}
void thread_deallocate(thread_t) {}
void thread_terminate(thread_t) { assert(false && "EC worker must not terminate on transient errors"); }

static void assertNoSyntheticKeys(IOPMPowerSource *bat) {
    assert(bat->properties->getObject("DesignCycleCount") == nullptr);
    assert(bat->properties->getObject("DesignCycleCount9C") == nullptr);
    assert(bat->properties->getObject("Serial") == nullptr);
    assert(bat->properties->getObject("DeviceName") == nullptr);
    assert(bat->properties->getObject("BatteryHealth") == nullptr);
    assert(bat->properties->getObject("PermanentFailureStatus") == nullptr);
    assert(bat->properties->getObject("BatteryPackCount") == nullptr);
    if (auto *bd = dynamic_cast<OSDictionary *>(bat->properties->getObject("BatteryData"))) {
        assert(bd->getObject("PermanentFailureStatus") == nullptr);
        assert(bd->getObject("BatteryHealthMetric") == nullptr);
    }
}

static void assertMeasurementsCleared(IOPMPowerSource *bat) {
    assert(bat->properties->getObject("AppleRawBatteryVoltage") == nullptr);
    assert(bat->properties->getObject("AppleRawCurrentCapacity") == nullptr);
    assert(bat->properties->getObject("AppleRawMaxCapacity") == nullptr);
    assert(bat->properties->getObject("NominalChargeCapacity") == nullptr);
    assert(bat->properties->getObject("DesignCapacity") == nullptr);
    assert(bat->properties->getObject("InstantAmperage") == nullptr);
    assert(bat->properties->getObject("BatteryData") == nullptr);
    assert(bat->properties->getObject("GaokunBatteryDeciC") == nullptr);
    assert(bat->properties->getObject("CycleCount") == nullptr);
    auto *tv = dynamic_cast<OSBoolean *>(bat->properties->getObject("GaokunBatteryTempValid"));
    assert(tv != nullptr && !tv->getValue());
    assert(bat->timeRem == 0xffffU);
    int t = 0, ma = 0;
    bool tvOut = true, ac = true, chg = true;
    unsigned mv = 0, pct = 0;
    assert(!gaokun_ec_battery_telemetry(&t, &tvOut, &mv, &ma, &pct, &ac, &chg));
}

void IODelay(unsigned) {}
void IOSleep(unsigned ms) {
    if (ms <= 3U) return; // ignore 3ms EC pacing sleep
    if (!gConcurrentMode) {
        gPollSleeps.push_back(ms);
        auto *bat = dynamic_cast<IOPMPowerSource *>(IOService::gLastRegistered);
        if (gLidConsumed == 6U) { // right after 3rd consecutive error
            char stats[160] = {};
            gaokun_ec_stats(stats, sizeof(stats));
            assert(strstr(stats, "stage=-6") != nullptr);
            assert(gaokun_ec_is_lid_closed() == 1U);
            assert(bat != nullptr);
            assertNoSyntheticKeys(bat);
            assertMeasurementsCleared(bat);
            gSawFaultClearedAll = true;
        } else if (gLidConsumed == 21U) { // tick=20 with BatMode::Absent
            assert(bat != nullptr);
            assert(!bat->installed);
            assert(bat->extConn);
            assert(bat->curCap == 0U && bat->voltage == 0U && bat->amperage == 0 && bat->cycles == 0U);
            assertNoSyntheticKeys(bat);
            assertMeasurementsCleared(bat);
            gSawAbsentClearedAll = true;
        } else if (gLidConsumed == 61U) { // tick=60 with BatMode::InvalidVoltage
            assert(bat != nullptr);
            assertNoSyntheticKeys(bat);
            assertMeasurementsCleared(bat);
            gSawInvalidClearedAll = true;
        }
    }
    if (gLidConsumed >= gLidFeed.size()) throw StopLoop{};
}

static uint32_t gFakeGcc[0x1000 / 4] = {};
static uint32_t gFakeTlmm[0x1000 / 4] = {};
static uint32_t gFakeSe[0x1000 / 4] = {};
static uint8_t gLastReqReg = 0;
static uint8_t gPrevReqReg = 0;
static uint8_t gCurrentLidVal = 0x02;
static bool gFailCurrentXfer = false;
static bool gWriteDone = false;
static bool gCancelDone = false;
static uint8_t gRespVal = 0;

void *mock_map_range(uint64_t base, uint64_t) {
    if (base == 0x00100000ULL) return gFakeGcc;
    if (base == 0x0F100000ULL) return gFakeTlmm;
    if (base == 0x00A9C000ULL) return gFakeSe;
    return nullptr;
}

static uint8_t ecRegValue(uint8_t reg) {
    // EC_LID_STATE = 0x80: bit 1 set => open (0x02), cleared => closed (0x00).
    // readEcStatus() reads 0x81, 0x82, 0x80 in sequence; do not double-consume gLidFeed there.
    if (reg == 0x80U) {
        if (gPrevReqReg == 0x82U) return gCurrentLidVal;
        assert(gLidConsumed < gLidFeed.size());
        const auto s = gLidFeed[gLidConsumed++];
        gBatMode = s.mode;
        if (s.err) { gFailCurrentXfer = true; return 0; }
        gCurrentLidVal = s.val;
        return s.val;
    }
    if (gBatMode == BatMode::Absent) {
        if (reg == 0x81U) return 0x01; // AC online, battery absent (bit 1 clear)
        return 0;
    }
    if (gBatMode == BatMode::ProfileB) {
        // Consistent charging profile B: 45%, 10800 mV, +2100 mA, 3056 dK (32.5 C), AC on, charging.
        switch (reg) {
            case 0x81U: return 0x03; // battery present + AC online
            case 0x82U: return 0x02; // charging
            case 0x90U: return 45;   case 0x91U: return 0;
            case 0x92U: return 0x30; case 0x93U: return 0x2A; // 10800 mV
            case 0x94U: return 0xCA; case 0x95U: return 0x08; // 2250 mAh
            case 0x96U: return 0x88; case 0x97U: return 0x13; // 5000 mAh full
            case 0x9AU: return 0x34; case 0x9BU: return 0x08; // +2100 mA
            case 0x9CU: return 0xF0; case 0x9DU: return 0x0B; // 3056 dK (32.5 C)
            case 0xA2U: return 0x88; case 0xA3U: return 0x13; // 5000 mAh design
            case 0xA4U: return 0x38; case 0xA5U: return 0x2D;
            case 0xAAU: return 12;   case 0xABU: return 0;
            default: return 0;
        }
    }
    // Huawei EC register map (0x81..0x82, 0x90..0x9D status, 0xA0..0xAB info):
    switch (reg) {
        case 0x81U: return 0x02; // EC_ADP_STATUS: battery present, AC off
        case 0x82U: return 0x01; // EC_BAT_STATUS: discharging
        // EC_BAT_STATUS_START = 0x90 (14 bytes: pct, mV, cap, full, ?, mA, temp_dK)
        case 0x90U: return 80;   case 0x91U: return 0;    // 80%
        case 0x92U: return gBatMode == BatMode::InvalidVoltage ? 0 : 0x88;
        case 0x93U: return gBatMode == BatMode::InvalidVoltage ? 0 : 0x2C; // 11400 mV or 0 (invalid)
        case 0x94U: return 0xA0; case 0x95U: return 0x0F; // 4000 mAh
        case 0x96U: return 0x88; case 0x97U: return 0x13; // 5000 mAh full
        case 0x9AU: return 0x50; case 0x9BU: return 0xFB; // -1200 mA
        case 0x9CU: return 0xB8; case 0x9DU: return 0x0B; // 3000 dK (26.9 C)
        // EC_BAT_INFO_START = 0xA0 (12 bytes: +2 designMah, +4 designMv, +10 cycles)
        case 0xA2U: return 0x88; case 0xA3U: return 0x13; // 5000 mAh design
        case 0xA4U: return 0x38; case 0xA5U: return 0x2D; // 11576 mV design
        case 0xAAU: return 12;   case 0xABU: return 0;    // 12 cycles
        default: return 0;
    }
}

extern "C" uint32_t mock_ec_rd32(volatile uint32_t *b, uint32_t o) {
    if (b == gFakeGcc) {
        if (o == 0x00000U) return (1U << 31); // kGccGpll0Mode locked
        return 0;
    }
    if (b == gFakeSe) {
        if (o == 0x0068U) return (3U << 8);   // GENI_FW_REVISION_RO proto=3 (I2C)
        if (o == 0x0E24U) return (16U << 16); // SE_HW_PARAM_0 txFifoDepth=16
        if (o == 0x0040U) return 0U;          // SE_GENI_STATUS idle
        if (o == 0x0610U) {
            if (gCancelDone) return (1U << 4) | (1U << 5); // M_CMD_CANCEL_DN | M_CMD_ABORT_DN
            if (gFailCurrentXfer) return (1U << 6);        // M_GP_IRQ_1 (NACK)
            return gWriteDone ? 1U : 0U;                   // M_CMD_DONE
        }
        if (o == 0x0804U) return gFailCurrentXfer ? 0U : 1U; // RX FIFO 1 word ready
        if (o == 0x0780U) return uint32_t(gRespVal) << 16;   // {0x00, 0x00, val}
        return 0;
    }
    return 0;
}

extern "C" void mock_ec_wr32(volatile uint32_t *b, uint32_t o, uint32_t v) {
    if (b != gFakeSe) return;
    if (o == 0x0600U) { // SE_GENI_M_CMD0
        gCancelDone = false;
        const uint32_t op = v >> 27;
        if (op == 1U) gFailCurrentXfer = false; // new WRITE clears prior transfer error
        gWriteDone = (op == 2U); // I2C_OP_READ completes immediately; WRITE waits for TX FIFO
    } else if (o == 0x0604U) { // SE_GENI_M_CMD_CTRL_REG (cancel/abort)
        gCancelDone = true;
    } else if (o == 0x0700U) { // SE_GENI_TX_FIFOn: {0x02, EC_READ, 0x01, reg}
        gPrevReqReg = gLastReqReg;
        gLastReqReg = static_cast<uint8_t>((v >> 24) & 0xFFU);
        gFailCurrentXfer = false;
        gRespVal = ecRegValue(gLastReqReg);
        gWriteDone = true;
    }
}

int main(int argc, char **argv) {
    const bool optOut = (argc > 1 && !strcmp(argv[1], "--lid-off"));
    gConcurrentMode = (argc > 1 && !strcmp(argv[1], "--concurrent"));

    if (gConcurrentMode) {
        // 4000 ticks -> 200 status publishes cycling ProfileA -> ProfileB -> Absent -> InvalidVoltage
        // while two concurrent reader threads continuously read gaokun_ec_battery_telemetry().
        const BatMode modes[4] = {
            BatMode::ProfileA, BatMode::ProfileB, BatMode::Absent, BatMode::InvalidVoltage
        };
        gLidFeed.reserve(4000);
        for (size_t i = 0; i < 4000; ++i) {
            gLidFeed.push_back({false, 0x02, modes[(i / 20) % 4]});
        }
        gaokun_ec_battery_probe();
        assert(gThreadFn != nullptr);
        std::atomic<bool> done{false};
        std::atomic<uint64_t> sawA{0}, sawB{0}, sawEmpty{0};
        auto reader = [&]() {
            while (!done.load(std::memory_order_acquire)) {
                int t = 0, ma = 0;
                bool tv = false, ac = false, chg = false;
                unsigned mv = 0, pct = 0;
                if (gaokun_ec_battery_telemetry(&t, &tv, &mv, &ma, &pct, &ac, &chg)) {
                    const bool isA = (pct == 80U && mv == 11400U && ma == -1200 &&
                                      tv && t == 269 && !ac && !chg);
                    const bool isB = (pct == 45U && mv == 10800U && ma == 2100 &&
                                      tv && t == 325 && ac && chg);
                    assert((isA || isB) && "Torn EC telemetry snapshot observed!");
                    if (isA) sawA.fetch_add(1, std::memory_order_relaxed);
                    else sawB.fetch_add(1, std::memory_order_relaxed);
                } else {
                    sawEmpty.fetch_add(1, std::memory_order_relaxed);
                }
            }
        };
        std::thread r1(reader), r2(reader);
        try {
            gThreadFn(gThreadArg, 0);
        } catch (const StopLoop &) {}
        done.store(true, std::memory_order_release);
        r1.join();
        r2.join();
        assert(sawA.load() > 0 && sawB.load() > 0 && sawEmpty.load() > 0);
        printf("PASS generated GaokunEcBattery concurrent telemetry consistency (A=%llu B=%llu empty=%llu)\n",
               (unsigned long long)sawA.load(), (unsigned long long)sawB.load(),
               (unsigned long long)sawEmpty.load());
        return 0;
    }

    if (optOut) {
        gBootLidArg = 0U;
        gLidFeed = { {false, 0x02}, {false, 0x00}, {false, 0x00} };
    } else {
        // 0..7: open, closed, closed, err, err, err, open, open (EC fault recovery + lid)
        // 8..20: open; tick=20 (gLidConsumed=21) tests present -> absent transition
        // 21..40: tick=40 (gLidConsumed=41) tests absent -> present recovery
        // 41..60: tick=60 (gLidConsumed=61) tests present -> invalid voltage clearing
        // 61..80: tick=80 (gLidConsumed=81) tests invalid -> present final recovery
        gLidFeed = {
            {false, 0x02, BatMode::ProfileA}, {false, 0x00, BatMode::ProfileA}, {false, 0x00, BatMode::ProfileA},
            {true,  0x00, BatMode::ProfileA}, {true,  0x00, BatMode::ProfileA}, {true,  0x00, BatMode::ProfileA},
            {false, 0x02, BatMode::ProfileA}, {false, 0x02, BatMode::ProfileA},
        };
        for (int i = 8; i < 20; ++i) gLidFeed.push_back({false, 0x02, BatMode::ProfileA});
        gLidFeed.push_back({false, 0x02, BatMode::Absent});         // tick=20 (gLidConsumed=21)
        for (int i = 21; i < 40; ++i) gLidFeed.push_back({false, 0x02, BatMode::Absent});
        gLidFeed.push_back({false, 0x02, BatMode::ProfileA});       // tick=40 (gLidConsumed=41)
        for (int i = 41; i < 60; ++i) gLidFeed.push_back({false, 0x02, BatMode::ProfileA});
        gLidFeed.push_back({false, 0x02, BatMode::InvalidVoltage}); // tick=60 (gLidConsumed=61)
        for (int i = 61; i < 80; ++i) gLidFeed.push_back({false, 0x02, BatMode::InvalidVoltage});
        gLidFeed.push_back({false, 0x02, BatMode::ProfileA});       // tick=80 (gLidConsumed=81)
    }

    gaokun_ec_battery_probe();
    assert(gThreadFn != nullptr);
    try {
        gThreadFn(gThreadArg, 0);
    } catch (const StopLoop &) {}

    assert(gLidConsumed == gLidFeed.size());
    if (optOut) {
        assert(IOService::gRootDomain.notifications.empty());
        assert(gBacklightLidEvents.empty());
        assert(gaokun_ec_is_lid_closed() == 0U);
        puts("PASS generated GaokunEcBattery gaokun-lid=0 alignment");
    } else {
        assert(gSawFaultClearedAll);
        assert(gSawAbsentClearedAll);
        assert(gSawInvalidClearedAll);
        assert(gPollSleeps.size() == gLidFeed.size());
        assert(gPollSleeps[3] == 250U && gPollSleeps[4] == 250U && gPollSleeps[5] == 500U);
        // Clamshell closed then opened notifications delivered to IOPMrootDomain & GaokunBacklight.
        assert(IOService::gRootDomain.notifications.size() == 2U);
        assert(IOService::gRootDomain.notifications[0] == kIOPMClamshellClosed);
        assert(IOService::gRootDomain.notifications[1] == (kIOPMClamshellOpened | (1U << 16)));
        assert(gBacklightLidEvents.size() == 2U);
        assert(gBacklightLidEvents[0] == true && gBacklightLidEvents[1] == false);
        assert(gaokun_ec_is_lid_closed() == 0U);
        // Stage and measured battery properties recovered cleanly after fault, absence, and invalid read.
        char stats[160] = {};
        gaokun_ec_stats(stats, sizeof(stats));
        assert(strstr(stats, "stage=4") != nullptr);
        assert(strstr(stats, "lid=1") != nullptr);
        auto *bat = dynamic_cast<IOPMPowerSource *>(IOService::gLastRegistered);
        assert(bat != nullptr);
        assert(bat->name == "AppleSmartBattery");
        assert(bat->installed);
        assertNoSyntheticKeys(bat);
        auto *tv = dynamic_cast<OSBoolean *>(bat->properties->getObject("GaokunBatteryTempValid"));
        assert(tv != nullptr && tv->getValue());
        auto *cs = dynamic_cast<OSBoolean *>(bat->properties->getObject("AppleClamshellState"));
        assert(cs != nullptr && !cs->getValue());
        auto *rv = dynamic_cast<OSNumber *>(bat->properties->getObject("AppleRawBatteryVoltage"));
        assert(rv != nullptr && rv->unsigned32BitValue() == 11400U);
        auto *bd = dynamic_cast<OSDictionary *>(bat->properties->getObject("BatteryData"));
        assert(bd != nullptr);
        auto *bdNom = dynamic_cast<OSNumber *>(bd->getObject("NominalChargeCapacity"));
        assert(bdNom != nullptr && bdNom->unsigned32BitValue() == 5000U);
        auto *bdDes = dynamic_cast<OSNumber *>(bd->getObject("DesignCapacity"));
        assert(bdDes != nullptr && bdDes->unsigned32BitValue() == 5000U);
        int tDeciC = 0, curMa = 0;
        bool tValid = false, ac = true, chg = true;
        unsigned vMv = 0, pct = 0;
        assert(gaokun_ec_battery_telemetry(&tDeciC, &tValid, &vMv, &curMa, &pct, &ac, &chg));
        assert(tValid && tDeciC == 269 && vMv == 11400U && curMa == -1200 && pct == 80U && !ac && !chg);
        puts("PASS generated GaokunEcBattery ASan/UBSan EC fault, absent/invalid clear & recovery suite");
    }
    return 0;
}
""")
            exe = work / "test_ec"
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Wno-unused-parameter",
                "-pthread", "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", stubs, "-I", ROOT / "board/gaokun3/native",
                gen / "GaokunEcTest.cpp", harness, "-o", exe,
            ], check=True)
            subprocess.run([exe], check=True)
            subprocess.run([exe, "--lid-off"], check=True)
            subprocess.run([exe, "--concurrent"], check=True)


if __name__ == "__main__":
    unittest.main()
