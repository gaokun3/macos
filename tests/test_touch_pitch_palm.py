# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Host ASan/UBSan + TSan integration tests for Dim1 finger pitch remap and
stylus-aware directional fan-cone palm rejection on real GaokunTouch.cpp."""

import os
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def _find_touchref():
    candidates = [
        ROOT / ".build/touchref/package/PianoTouch",
        ROOT.parent / "gaokun3-macos/.build/touchref/package/PianoTouch",
    ]
    up = os.environ.get("GK3_UPSTREAM_DIR")
    if up:
        candidates.append(Path(up).parent / "touchref/package/PianoTouch")
        candidates.append(Path(up) / "touchref/package/PianoTouch")
    for c in candidates:
        if (c / "TouchNative.h").is_file() and (c / "TouchScreenHid.h").is_file():
            return c
    # Also check staged build dir in main repo read-only cache
    staged = Path("/Users/lordcasser/workspace/projects/gaokun3-macos/.build/gaokun3/gaokun3/macos-27.3-26C62/gaokun3_macos/tree/build/gaokun3")
    if (staged / "TouchNative.h").is_file() and (staged / "TouchScreenHid.h").is_file():
        return staged
    return None


def _stage_touch_native(touchref: Path, out: Path):
    screen = (touchref / "TouchScreenHid.h").read_text()
    (out / "TouchScreenHid.h").write_text(
        screen.replace(
            "kScreenPhysW = 2368, kScreenPhysH = 1581",
            "kScreenPhysW = 2660, kScreenPhysH = 1663",
        )
    )
    src = (touchref / "TouchNative.h").read_text()
    if "inline void nativeTrackFrame" in src:
        src = src.replace('#include "TouchTrack.h"', "").replace(
            '#include "../PianoAuto/TouchRotation.h"', ""
        )
        src = (
            src[: src.index("inline void nativeTrackFrame")]
            + "inline uint16_t le16(const uint8_t *p) {return uint16_t(p[0]|(unsigned(p[1])<<8));}\n"
            + src[src.index("// If a submission fails") :]
        )
    (out / "TouchNative.h").write_text(src)


class TestTouchPitchPalm(unittest.TestCase):
    def test_pure_header_under_asan_ubsan_and_tsan(self):
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            exe_asan = work / "gaokun_touch_pitch_palm_asan"
            exe_tsan = work / "gaokun_touch_pitch_palm_tsan"
            common = [
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-I", str(ROOT / "board/gaokun3/native"),
                str(ROOT / "tests/gaokun_touch_pitch_palm_host.cpp"),
            ]
            subprocess.run([*common, "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-o", str(exe_asan)], check=True)
            subprocess.run([str(exe_asan)], check=True)
            subprocess.run([*common, "-fsanitize=thread", "-o", str(exe_tsan)], check=True)
            subprocess.run([str(exe_tsan)], check=True)

    def test_real_gaokun_touch_pitch_and_directional_palm_under_asan(self):
        """Compile real GaokunTouch.cpp (with real gaokun::Digitizer +
        pianotouch::NativeDelivery + full EGO_PEN_HAS_PALM_SNAPSHOT) under
        ASan/UBSan and verify:
          1. CSOT & BOE Dim1 pitch remap reflected directly in emitted HID reports
             (x=427 -> 420 on CSOT, 440 on BOE; center x=1280 invariant; Y invariant).
          2. Pen hovering right-handed (+35, +25): non-writing left hand (500, 800)
             delivers normal HID reports uninterrupted while simultaneous right palm
             inside fan cone (1850, 1200) is silently excluded (palmFanRej > 0).
          3. Pre-existing contact inside fan cone when pen hovers in emits clean
             CANCEL (Untouch, zero phantom click) and stays suppressed until lift;
             reusing the same track ID outside fan after lift emits fresh DOWN.
          4. Active writing (tipDown) + 200 ms full withdraw -> 200..800 ms directional
             transition: left hand immediately unblocked at 200 ms while right wrist
             stays sticky-withdrawn past 800 ms until lift.
          5. Left-handed tilt (-35, +25) mirrors rejection to left side while allowing
             non-writing right hand (2060, 800).
        """
        touchref = _find_touchref()
        if touchref is None:
            self.skipTest("touchref/package/PianoTouch headers not cached locally")

        stubs = {
            "GaokunPen.inc": r"""#pragma once
#include "Himax/GaokunTouchPitchPalm.h"
namespace ego_pen {
inline gaokun::touch_opt::StylusPalmState mockPalm{};
inline unsigned blockedNotes = 0u;
#define EGO_PEN_HAS_PALM_SNAPSHOT 1
inline void notePalmBlocked() { ++blockedNotes; }
inline void palmSnapshot(gaokun::touch_opt::StylusPalmState &out) { out = mockPalm; }
inline bool palmActive() { return mockPalm.enabled && mockPalm.sinceRangeMs < 200ULL; }
inline bool recentForIdleHold() { return mockPalm.enabled && mockPalm.sinceRangeMs < 3000ULL; }
inline void setCascadeIdle(bool) {}
inline void forgetSlaveFrames() {}
inline void start() {}
}
""",
            "OriginalHidDeviceABI.h": r"""#pragma once
#include <stdint.h>
#include <string.h>
#include <new>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <libkern/c++/OSMetaClass.h>

enum { kIOHIDReportTypeInput = 0 };
struct IONotifier { void remove() {} };
using IOHIDReportType = int;
using IOOptionBits = uint32_t;

class IOService;
using IOServiceMatchingNotificationHandler = bool (*)(void *, void *, IOService *, IONotifier *);
inline void *gIOFirstPublishNotification = nullptr;

class OSIterator {
    IOService *item_;
    bool yielded_ = false;
public:
    explicit OSIterator(IOService *s) : item_(s) {}
    IOService *getNextObject() {
        if (yielded_) return nullptr;
        yielded_ = true;
        return item_;
    }
    void release() { delete this; }
};

class IOService {
    int refs_ = 1;
public:
    virtual ~IOService() = default;
    virtual bool init() { return true; }
    virtual bool attach(IOService *) { return true; }
    virtual void detach(IOService *) {}
    virtual bool start(IOService *) { return true; }
    virtual void stop(IOService *) {}
    virtual IOService *getProvider() { return nullptr; }
    virtual bool setProperty(const char *, bool) { return true; }
    virtual bool setProperty(const char *, const char *) { return true; }
    virtual bool setProperty(const char *, uint64_t, unsigned) { return true; }
    virtual bool setProperty(const char *, OSObject *) { return true; }
    virtual OSObject *getProperty(const char *) const { return nullptr; }
    virtual OSObject *copyProperty(const char *) const { return nullptr; }
    void retain() { ++refs_; }
    void release() { if (--refs_ <= 0) delete this; }
    static IOService *serviceMatching(const char *);
    static OSIterator *getMatchingServices(IOService *);
    static IOService *waitForMatchingService(IOService *, uint64_t);
    static IONotifier *addMatchingNotification(void *, IOService *, IOServiceMatchingNotificationHandler, void *, void *) {
        return nullptr;
    }
};

class IOHIDDevice : public IOService {
public:
    virtual OSString *newTransportString() const { return nullptr; }
    virtual OSString *newProductString() const { return nullptr; }
    virtual OSNumber *newVendorIDNumber() const { return nullptr; }
    virtual OSNumber *newProductIDNumber() const { return nullptr; }
    virtual OSNumber *newLocationIDNumber() const { return nullptr; }
    virtual OSNumber *newPrimaryUsagePageNumber() const { return nullptr; }
    virtual OSNumber *newPrimaryUsageNumber() const { return nullptr; }
    virtual IOReturn newReportDescriptor(IOMemoryDescriptor **) const { return kIOReturnSuccess; }
    virtual IOReturn handleReport(IOMemoryDescriptor *, IOHIDReportType, IOOptionBits);
};

#define OSDeclareDefaultStructors(cls)
#define OSDefineMetaClassAndStructors(cls, super)
#define OSTypeAlloc(cls) (new cls())
#define OSDynamicCast(cls, ptr) dynamic_cast<cls *>(ptr)
""",
            "IOKit/IOBufferMemoryDescriptor.h": r"""#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <libkern/c++/OSObject.h>

enum { kIODirectionNone = 0 };

class IOMemoryDescriptor : public OSObject {
public:
    virtual ~IOMemoryDescriptor() = default;
    virtual size_t getCapacity() const = 0;
    virtual size_t getLength() const = 0;
    virtual const void *getBytesNoCopy() const = 0;
};

class IOBufferMemoryDescriptor : public IOMemoryDescriptor {
    uint8_t *buf_ = nullptr;
    size_t cap_ = 0;
    size_t len_ = 0;
public:
    explicit IOBufferMemoryDescriptor(size_t cap) : buf_(new uint8_t[cap]()), cap_(cap), len_(cap) {}
    ~IOBufferMemoryDescriptor() override { delete[] buf_; }
    static IOBufferMemoryDescriptor *withCapacity(size_t cap, int) { return new IOBufferMemoryDescriptor(cap); }
    static IOBufferMemoryDescriptor *withBytes(const void *src, size_t n, int) {
        auto *d = new IOBufferMemoryDescriptor(n ? n : 1);
        if (n) memcpy(d->buf_, src, n);
        d->len_ = n;
        return d;
    }
    size_t getCapacity() const override { return cap_; }
    size_t getLength() const override { return len_; }
    void setLength(size_t n) { len_ = n; }
    void *getBytesNoCopy() { return buf_; }
    const void *getBytesNoCopy() const override { return buf_; }
};
""",
            "IOKit/IODeviceMemory.h": "#pragma once\n",
            "IOKit/IOLib.h": r"""#pragma once
#include <stdint.h>
using IOReturn = int;
enum { kIOReturnSuccess = 0, kIOReturnBadArgument = -536870206, kIOReturnNoMemory = -536870211 };
inline void IOLog(const char *, ...) {}
void IOSleep(unsigned ms);
""",
            "kern/clock.h": r"""#pragma once
#include <stdint.h>
inline uint64_t mach_absolute_time(void) { return 0; }
inline void absolutetime_to_nanoseconds(uint64_t t, uint64_t *r) { *r = t; }
""",
            "kern/thread.h": r"""#pragma once
#include <stdint.h>
using thread_t = void *;
using wait_result_t = int;
using integer_t = int;
using kern_return_t = int;
using thread_continue_t = void (*)(void *, wait_result_t);
enum { KERN_SUCCESS = 0 };
extern "C" {
inline thread_t current_thread(void) { return nullptr; }
inline void thread_set_thread_name(thread_t, const char *) {}
inline kern_return_t kernel_thread_start_priority(thread_continue_t, void *, integer_t, thread_t *) { return KERN_SUCCESS; }
inline void thread_deallocate(thread_t) {}
inline void thread_terminate(thread_t) {}
}
""",
            "libkern/c++/OSObject.h": r"""#pragma once
class OSObject {
    int refs_ = 1;
public:
    virtual ~OSObject() = default;
    void retain() { ++refs_; }
    void release() { if (--refs_ <= 0) delete this; }
};
template <typename T>
inline void OSSafeReleaseNULL(T *&p) { if (p) { p->release(); p = nullptr; } }
""",
            "libkern/c++/OSKext.h": r"""#pragma once
enum { kOSKextExcludeNone = 0 };
struct OSKext { static int loadKextWithIdentifier(const char *, bool, bool, int, int, void *) { return 0; } };
""",
            "libkern/c++/OSMetaClass.h": r"""#pragma once
#include <stddef.h>
class OSSymbol;
class OSMetaClass {
    size_t sz_;
public:
    explicit OSMetaClass(size_t s = 64) : sz_(s) {}
    size_t getClassSize() const { return sz_; }
    static void *preModLoad(const char *) { return reinterpret_cast<void *>(1); }
    static int postModLoad(void *) { return 0; }
    static const OSMetaClass *getMetaClassWithName(const OSSymbol *);
};
""",
            "libkern/c++/OSNumber.h": r"""#pragma once
#include <stdint.h>
#include <libkern/c++/OSObject.h>
class OSNumber : public OSObject {
    uint64_t v_;
public:
    explicit OSNumber(uint64_t v) : v_(v) {}
    static OSNumber *withNumber(uint64_t v, unsigned) { return new OSNumber(v); }
    uint64_t unsigned64BitValue() const { return v_; }
};
""",
            "libkern/c++/OSString.h": r"""#pragma once
#include <string>
#include <libkern/c++/OSObject.h>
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
    static OSSymbol *withCString(const char *s) { return new OSSymbol(s); }
};
""",
            "mach/kmod.h": "#pragma once\nstruct kmod_info_t { const char *name; };\n",
            "mach/mach_time.h": "#pragma once\n#include <kern/clock.h>\n",
            "pexpert/pexpert.h": r"""#pragma once
#include <stdbool.h>
extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len);
""",
            "sys/systm.h": "#pragma once\n#include <stdio.h>\n#include <string.h>\n",
            "GaokunGeni.inc": r"""#pragma once
#include <stdint.h>
#include <stddef.h>
struct BitField { bool valid = false; unsigned maxVal = 4096; };
struct TouchLayout {
    unsigned reportId = 1, reportBytes = 42, slotCount = 5;
    struct { BitField tip, conf, id, x, y; } slots[5]{};
    BitField contactCount{};
};
struct HidDesc {
    uint16_t wHIDDescLength = 0, wVendorID = 0, wProductID = 0;
    uint16_t wMaxInputLength = 0, wReportDescLength = 0, wCommandRegister = 0, wReportDescRegister = 0;
};
struct MockI2cBus {
    bool init(char *, size_t) { return false; }
    int writeRead(uint8_t, const uint8_t *, size_t, uint8_t *, size_t) { return -8; }
    int xferWrite(uint8_t, const uint8_t *, size_t, bool) { return -8; }
    int xferRead(uint8_t, uint8_t *, size_t) { return -8; }
    bool intLow() { return false; }
};
static MockI2cBus g_i2c{};
static char g_touch_diag[64]{};
static HidDesc g_hidDesc{};
static TouchLayout g_layout{};
static constexpr uint8_t kTouchAddr = 0x48;
static constexpr uint16_t kHidDescReg = 0x0001;
static inline bool parseTouchReportDescriptor(const uint8_t *, size_t, TouchLayout &) { return false; }
static inline unsigned extractBits(const uint8_t *, size_t, const BitField &) { return 0; }
""",
        }

        harness = r"""
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <vector>

#include "GaokunTouch.cpp"

extern "C" {
kmod_info_t g_kernel_kmod_info = {"gaokun3"};
kern_return_t OSKextLoadKextWithIdentifier(const char *) { return KERN_SUCCESS; }
void gaokun_touch_init_class(void) {}
void gaokun_input_activity(void) {}
uint32_t gaokun_ec_is_lid_closed(void) { return 0u; }
}

GaokunRuntimeRate gRuntimeRate{};
GaokunPanelHandoff gPanelHandoff{};
void gaokun_refresh_idle(bool (*)(void *), void *) {}
bool gaokun_refresh_lost_touch() { return false; }

namespace {

enum class Scenario {
    PitchCsotAndBoe,
    HoverNonWritingPassAndPalmBlock,
    PreExistingPalmCancelAndReuseSlot,
    Writing200msTo800msTransition,
    LeftHandedMirror,
};

struct FrameSpec {
    std::vector<GkContact> contacts;
    gaokun::touch_opt::StylusPalmState palm{};
};

struct HarnessState {
    Scenario scenario = Scenario::PitchCsotAndBoe;
    gaokun::touch_opt::PanelPitchKind panelKind = gaokun::touch_opt::PanelPitchKind::Even;
    std::vector<FrameSpec> frames;
    size_t frameIdx = 0;
    bool spiOpen = false;
    bool stopped = false;
    std::vector<std::vector<uint8_t>> reports;
};

static HarnessState gH{};

struct DisplayService : public IOService {
    OSObject *copyProperty(const char *key) const override {
        if (!strcmp(key, "IOMFBUUID"))
            return OSString::withCString("11111111-2222-3333-4444-555555555555");
        return nullptr;
    }
};
static DisplayService gDisplaySvc{};
static IOService gMatchToken{};
static OSMetaClass gHidMeta(sizeof(IOHIDDevice));

struct DecodedSlot {
    uint8_t flags;
    uint8_t id;
    uint16_t x;
    uint16_t y;
};

static DecodedSlot decodeSlot(const std::vector<uint8_t> &rep, unsigned s) {
    // TouchScreenHid.h report format: [reportId(1)] + 10 * [flags(1), id(1), x_lo, x_hi, y_lo, y_hi]
    // Verify via pianotouch::kScreenReportBytes layout (offset 1 + s * 6).
    const size_t off = 1u + s * 6u;
    assert(off + 6u <= rep.size());
    return {
        rep[off],
        rep[off + 1u],
        uint16_t(rep[off + 2u] | (uint16_t(rep[off + 3u]) << 8)),
        uint16_t(rep[off + 4u] | (uint16_t(rep[off + 5u]) << 8)),
    };
}

static unsigned countTouchingSlots(const std::vector<uint8_t> &rep) {
    unsigned n = 0;
    for (unsigned s = 0; s < pianotouch::kScreenSlots; ++s) {
        const auto sl = decodeSlot(rep, s);
        if ((sl.flags & pianotouch::kSlotTip) && !(sl.flags & pianotouch::kSlotUntouch)) ++n;
    }
    return n;
}

static bool hasUntouchCancel(const std::vector<uint8_t> &rep) {
    for (unsigned s = 0; s < pianotouch::kScreenSlots; ++s) {
        if (decodeSlot(rep, s).flags & pianotouch::kSlotUntouch) return true;
    }
    return false;
}

} // namespace

IOService *IOService::serviceMatching(const char *) { gMatchToken.retain(); return &gMatchToken; }
OSIterator *IOService::getMatchingServices(IOService *) { return new OSIterator(&gDisplaySvc); }
IOService *IOService::waitForMatchingService(IOService *, uint64_t) { return new IOService(); }
const OSMetaClass *OSMetaClass::getMetaClassWithName(const OSSymbol *) { return &gHidMeta; }

IOReturn IOHIDDevice::handleReport(IOMemoryDescriptor *desc, IOHIDReportType, IOOptionBits) {
    const auto *b = static_cast<const uint8_t *>(desc->getBytesNoCopy());
    gH.reports.emplace_back(b, b + desc->getLength());
    return kIOReturnSuccess;
}

extern "C" bool PE_parse_boot_argn(const char *arg, void *out, int len) {
    if (!out || len < 4) return false;
    if (!strcmp(arg, "gaokun-touch-geni") || !strcmp(arg, "gaokun-digitizer")) {
        *static_cast<uint32_t *>(out) = 1u;
        return true;
    }
    return false;
}

void IOSleep(unsigned) {
    if (gH.frameIdx >= gH.frames.size() && !gH.stopped) {
        gH.stopped = true;
        GaokunTouchStats::set(gTouch.ready, 0u);
    }
}

namespace gaokun {
bool openSpi() {
    gH.spiOpen = true;
    GaokunTouchStats::set(gTouch.bus, 3u);
    GaokunTouchStats::set(gTouch.panelPitch, unsigned(gH.panelKind));
    return true;
}
bool geniTrunks() { return true; }
bool geniPending() { return gH.frameIdx < gH.frames.size(); }
void geniAckPending() {}
bool geniIrqLatched() { return false; }
bool geniIrqArmed() { return false; }
bool waitForGeniIrq(unsigned, bool (*)(void *), void *, bool &ext) { ext = false; return false; }
void wakeSpiWaiter() {}
bool geniStartingContact() { return false; }
bool geniFrameIdle() { return false; }
bool geniFrameQuiet() { return false; }
GeniFrameMeta geniFrameMeta() { return {}; }
int requestEnterIdle() { return 0; }
int requestExitIdle() { return 0; }
int requestFreqPoint(uint8_t) { return 0; }
int requestClearStatus(uint8_t) { return 0; }
bool requestScan120() { return false; }
bool reprobeScan120() { return false; }
bool armRawScan120() { return false; }
bool restoreRawScan60() { return false; }
int sampleScan120(GkContact[10], bool) { return 0; }

static int emitNextFrame(GkContact contacts[10]) {
    if (gH.frameIdx >= gH.frames.size()) return 0;
    const auto &f = gH.frames[gH.frameIdx++];
    ego_pen::mockPalm = f.palm;
    const int n = int(f.contacts.size() > 10 ? 10 : f.contacts.size());
    for (int i = 0; i < n; ++i) contacts[i] = f.contacts[i];
    return n;
}

int sampleSpiFirst(GkContact contacts[10], uint16_t hdr[2]) {
    hdr[0] = 0xa55a; hdr[1] = 0;
    return emitNextFrame(contacts);
}
int sampleSpi(GkContact contacts[10], bool) {
    return emitNextFrame(contacts);
}
void closeSpi() { gH.spiOpen = false; }
} // namespace gaokun

static void runScenario(Scenario sc, gaokun::touch_opt::PanelPitchKind pk,
                        std::vector<FrameSpec> frames) {
    gH = HarnessState{};
    gH.scenario = sc;
    gH.panelKind = pk;
    gH.frames = std::move(frames);
    ego_pen::mockPalm = {};
    ego_pen::blockedNotes = 0u;
    gTouch = GaokunTouchStats{};
    assert(runSpi());
    assert(!gH.spiOpen);
}

static gaokun::touch_opt::StylusPalmState makeHover(int sx, int sy, int tx, int ty, uint64_t sinceMs = 10ULL) {
    gaokun::touch_opt::StylusPalmState st{};
    st.enabled = true;
    st.poseValid = true;
    st.tipDown = false;
    st.sinceRangeMs = sinceMs;
    st.sinceTipMs = 1000ULL;
    st.stylusX = sx; st.stylusY = sy;
    st.palmTiltX = tx; st.palmTiltY = ty;
    return st;
}

int main() {
    using PK = gaokun::touch_opt::PanelPitchKind;

    // 1. CSOT vs BOE Dim1 pitch remap reflected directly in TouchScreenHid reports!
    //    x=427 -> 420 on CSOT, 440 on BOE; x=1280 -> 1280 on both; Y=800 untouched.
    {
        runScenario(Scenario::PitchCsotAndBoe, PK::Csot, {
            {{{427, 800, 1, false}, {1280, 800, 2, false}}, {}},
        });
        assert(gH.reports.size() == 1u);
        const auto s0 = decodeSlot(gH.reports[0], 0);
        const auto s1 = decodeSlot(gH.reports[0], 1);
        assert(s0.x == pianotouch::screenScale(420, 2560));
        assert(s0.y == pianotouch::screenScale(800, 1600));
        assert(s1.x == pianotouch::screenScale(1280, 2560));

        runScenario(Scenario::PitchCsotAndBoe, PK::Boe, {
            {{{427, 800, 1, false}, {1280, 800, 2, false}}, {}},
        });
        assert(gH.reports.size() == 1u);
        const auto b0 = decodeSlot(gH.reports[0], 0);
        const auto b1 = decodeSlot(gH.reports[0], 1);
        assert(b0.x == pianotouch::screenScale(440, 2560));
        assert(b0.y == pianotouch::screenScale(800, 1600));
        assert(b1.x == pianotouch::screenScale(1280, 2560));
    }

    // 2. Pen hovering right-handed (+35,+25) at (1280,800):
    //    Non-writing left hand 2-finger pinch (300,600)+(450,900) PASSES while
    //    simultaneous right palm inside fan (1850,1200) is silently excluded!
    {
        const auto hover = makeHover(1280, 800, 35, 25);
        runScenario(Scenario::HoverNonWritingPassAndPalmBlock, PK::Csot, {
            {{{300, 600, 1, false}, {450, 900, 2, false}, {1850, 1200, 3, false}}, hover},
            {{{310, 610, 1, false}, {460, 910, 2, false}, {1855, 1205, 3, false}}, hover},
        });
        assert(gH.reports.size() == 2u);
        assert(countTouchingSlots(gH.reports[0]) == 2u); // ONLY the 2 left-hand fingers!
        assert(countTouchingSlots(gH.reports[1]) == 2u);
        assert(!hasUntouchCancel(gH.reports[0]) && !hasUntouchCancel(gH.reports[1]));
        assert(GaokunTouchStats::get(gTouch.palmFanRej) == 2u);
        assert(GaokunTouchStats::get(gTouch.palmFullRej) == 0u);
        assert(ego_pen::blockedNotes == 2u);
    }

    // 3. Pre-existing contact inside fan cone gets CANCELLED (Untouch, zero click)
    //    when pen hovers in, stays suppressed across hover, clears on lift (count==0),
    //    and reusing same track ID=1 outside fan emits a fresh DOWN!
    {
        const auto hover = makeHover(1280, 800, 35, 25);
        runScenario(Scenario::PreExistingPalmCancelAndReuseSlot, PK::Even, {
            {{{1850, 1200, 1, false}}, {}},           // Frame 0: touch lands -> DOWN (rep 0)
            {{{1850, 1200, 1, false}}, hover},        // Frame 1: pen hovers -> CANCEL + release (rep 1,2)
            {{{1850, 1200, 1, false}}, hover},        // Frame 2: stays suppressed (0 reps)
            {{}, hover},                              // Frame 3: palm lifts -> slot 1 cleared!
            {{{400, 800, 1, false}}, hover},          // Frame 4: new finger ID=1 outside fan -> DOWN (rep 3)!
        });
        assert(gH.reports.size() == 4u);
        assert(countTouchingSlots(gH.reports[0]) == 1u);
        assert(hasUntouchCancel(gH.reports[1]));      // clean CANCEL, never a click!
        assert(GaokunTouchStats::get(gTouch.cancel) == 1u);
        assert(countTouchingSlots(gH.reports[3]) == 1u);
        assert(decodeSlot(gH.reports[3], 0).x == pianotouch::screenScale(400, 2560));
    }

    // 4. Active writing (tipDown) -> 200 ms full withdraw -> 200..800 ms directional fan:
    //    Left hand (500,800) resumes at 200 ms; right wrist (1850,1200) stays sticky-blocked even at 1200 ms!
    {
        auto tipDown = makeHover(1280, 800, 35, 25, 0ULL);
        tipDown.tipDown = true; tipDown.sinceTipMs = 0ULL;
        auto post100 = makeHover(1280, 800, 35, 25, 100ULL);
        post100.sinceTipMs = 100ULL;
        auto post250 = makeHover(1280, 800, 35, 25, 250ULL);
        post250.sinceTipMs = 250ULL;
        auto post1200 = makeHover(1280, 800, 35, 25, 1200ULL);
        post1200.sinceTipMs = 1200ULL;

        runScenario(Scenario::Writing200msTo800msTransition, PK::Even, {
            {{{500, 800, 1, false}, {1850, 1200, 2, false}}, tipDown},  // Tier 1: both blocked
            {{{500, 800, 1, false}, {1850, 1200, 2, false}}, post100},  // Tier 1 (<200ms): both blocked
            {{{500, 800, 1, false}, {1850, 1200, 2, false}}, post250},  // Tier 2 (200..800ms): id=1 passes, id=2 blocked!
            {{{500, 800, 1, false}, {1850, 1200, 2, false}}, post1200}, // >800ms: id=1 passes, id=2 STILL sticky-blocked!
        });
        assert(gH.reports.size() == 2u); // ONLY frames 2 and 3 emitted!
        assert(countTouchingSlots(gH.reports[0]) == 1u);
        assert(decodeSlot(gH.reports[0], 0).x == pianotouch::screenScale(500, 2560));
        assert(countTouchingSlots(gH.reports[1]) == 1u);
        assert(decodeSlot(gH.reports[1], 0).x == pianotouch::screenScale(500, 2560));
        assert(GaokunTouchStats::get(gTouch.palmFullRej) == 2u);
        assert(GaokunTouchStats::get(gTouch.palmFanRej) == 2u);
    }

    // 5. Left-handed writer (-35,+25) mirrors cone: left palm (710,1200) rejected,
    //    non-writing right hand (2060,800) passes!
    {
        const auto lhHover = makeHover(1280, 800, -35, 25);
        runScenario(Scenario::LeftHandedMirror, PK::Even, {
            {{{710, 1200, 1, false}, {2060, 800, 2, false}}, lhHover},
        });
        assert(gH.reports.size() == 1u);
        assert(countTouchingSlots(gH.reports[0]) == 1u);
        assert(decodeSlot(gH.reports[0], 0).x == pianotouch::screenScale(2060, 2560));
        assert(GaokunTouchStats::get(gTouch.palmFanRej) == 1u);
    }

    puts("PASS real GaokunTouch.cpp Dim1 CSOT/BOE pitch remap + directional R/L fan-cone & 200ms/800ms palm rejection (ASan/UBSan)");
    return 0;
}
"""
        with tempfile.TemporaryDirectory() as tmp:
            work = Path(tmp)
            stubs_dir = work / "stubs"
            for rel, text in stubs.items():
                p = stubs_dir / rel
                p.parent.mkdir(parents=True, exist_ok=True)
                p.write_text(text)
            _stage_touch_native(touchref, stubs_dir)
            sub_dir = work / "sub"
            sub_dir.mkdir()
            (work / "display").symlink_to(ROOT / "board/gaokun3/display")
            (sub_dir / "GaokunTouch.cpp").write_text(
                (ROOT / "board/gaokun3/native/GaokunTouch.cpp").read_text()
            )
            src = work / "real_touch_pitch_palm_host.cpp"
            exe = work / "real_touch_pitch_palm_host"
            src.write_text(harness)
            subprocess.run([
                "clang++", "-std=c++17", "-O1", "-g", "-Wall", "-Wextra", "-Werror",
                "-Wno-unused-parameter", "-Wno-unused-function",
                "-DGK3_SPI=1", "-DGK3_MAIN=1", "-DGK3_NATIVE_TOUCH=1",
                "-fsanitize=address,undefined", "-fno-sanitize-recover=all",
                "-I", str(stubs_dir),
                "-I", str(sub_dir),
                "-I", str(ROOT / "board/gaokun3/native"),
                "-I", str(ROOT / "board/gaokun3/native/Himax"),
                str(src), "-o", str(exe),
            ], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
