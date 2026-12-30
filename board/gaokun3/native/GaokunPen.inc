// SPDX-License-Identifier: BSD-2-Clause-Patent
// Included by GaokunTouch.cpp (GK3_MAIN only).
// Himax HX83121A cascade slave (SPI20 on GPIO87-90 + GPIO39 IRQ) + native
// system-wide macOS Digitizer Pen HID device (GaokunPen : public IOHIDDevice)
// + hardware palm rejection + sysctl bridge for userspace MCU daemon & apps.
#include "GaokunPenProtocol.h"
#include "GaokunPenSolver.h"
#include <sys/sysctl.h>
#include <sys/errno.h>
#include <IOKit/IOLocks.h>
#include <pexpert/pexpert.h>

namespace ego_pen {
namespace {

constexpr unsigned kMiso = 87, kMosi = 88, kClock = 89, kSelect = 90, kInterrupt = 39;
constexpr unsigned kPins[5] = {kMiso, kMosi, kClock, kSelect, kInterrupt};
constexpr unsigned kInputOutput = 1U << 9;
constexpr unsigned kDriveMask = 7U << 6;
constexpr unsigned kFunctionMask = 0x0fU << 2;
constexpr unsigned kPinFields = kInputOutput | kDriveMask | kFunctionMask | 3U;

constexpr uint32_t kChipId = 0x900000d0U;
constexpr uint32_t kRawSelect = 0x100072ecU;
constexpr uint32_t kRawAddress = 0x10000000U;

// Standard USB HID Digitizer Pen descriptor (Usage Page 0x0D, Usage 0x02 Pen).
// Report ID 1 = 10 bytes: [id, flags, x_lo, x_hi, y_lo, y_hi, p_lo, p_hi, tx, ty].
struct __attribute__((packed)) PenHidReport {
    uint8_t  reportId;
    uint8_t  flags;     // b0:Tip, b1:Barrel, b2:Invert, b3:Eraser, b4:InRange
    uint16_t x;         // 0..25599 (1/10 landscape px)
    uint16_t y;         // 0..15999 (1/10 landscape px)
    uint16_t pressure;  // 0..4095
    int8_t   tiltX;     // -90..90 deg
    int8_t   tiltY;     // -90..90 deg
};
static_assert(sizeof(PenHidReport) == 10);

constexpr uint8_t kPenReportDescriptor[] = {
    0x05, 0x0D,        // Usage Page (Digitizers)
    0x09, 0x02,        // Usage (Pen)
    0xA1, 0x01,        // Collection (Application)
    0x85, 0x01,        //   Report ID (1)
    0x09, 0x20,        //   Usage (Stylus)
    0xA1, 0x00,        //   Collection (Physical)
    0x09, 0x42,        //     Usage (Tip Switch)
    0x09, 0x44,        //     Usage (Barrel Switch)
    0x09, 0x3C,        //     Usage (Invert)
    0x09, 0x45,        //     Usage (Eraser)
    0x09, 0x32,        //     Usage (In Range)
    0x15, 0x00,        //     Logical Minimum (0)
    0x25, 0x01,        //     Logical Maximum (1)
    0x75, 0x01,        //     Report Size (1)
    0x95, 0x05,        //     Report Count (5)
    0x81, 0x02,        //     Input (Data,Var,Abs)
    0x95, 0x03,        //     Report Count (3)
    0x81, 0x03,        //     Input (Const,Var,Abs)
    0x05, 0x01,        //     Usage Page (Generic Desktop)
    0x09, 0x30,        //     Usage (X)
    0x55, 0x0E,        //     Unit Exponent (-2)
    0x65, 0x11,        //     Unit (SI Linear: cm -> 0.1 mm)
    0x35, 0x00,        //     Physical Minimum (0)
    0x46, 0x64, 0x0A,  //     Physical Maximum (2660 = 266.0 mm)
    0x15, 0x00,        //     Logical Minimum (0)
    0x26, 0xFF, 0x63,  //     Logical Maximum (25599)
    0x75, 0x10,        //     Report Size (16)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x02,        //     Input (Data,Var,Abs)
    0x09, 0x31,        //     Usage (Y)
    0x46, 0x7C, 0x06,  //     Physical Maximum (1660 = 166.0 mm)
    0x26, 0x7F, 0x3E,  //     Logical Maximum (15999)
    0x81, 0x02,        //     Input (Data,Var,Abs)
    0x05, 0x0D,        //     Usage Page (Digitizers)
    0x09, 0x30,        //     Usage (Tip Pressure)
    0x55, 0x00,        //     Unit Exponent (0)
    0x65, 0x00,        //     Unit (None)
    0x35, 0x00,        //     Physical Minimum (0)
    0x46, 0xFF, 0x0F,  //     Physical Maximum (4095)
    0x15, 0x00,        //     Logical Minimum (0)
    0x26, 0xFF, 0x0F,  //     Logical Maximum (4095)
    0x75, 0x10,        //     Report Size (16)
    0x95, 0x01,        //     Report Count (1)
    0x81, 0x02,        //     Input (Data,Var,Abs)
    0x09, 0x3D,        //     Usage (X Tilt)
    0x09, 0x3E,        //     Usage (Y Tilt)
    0x65, 0x14,        //     Unit (Degrees)
    0x35, 0xA6,        //     Physical Minimum (-90)
    0x45, 0x5A,        //     Physical Maximum (90)
    0x15, 0xA6,        //     Logical Minimum (-90)
    0x25, 0x5A,        //     Logical Maximum (90)
    0x75, 0x08,        //     Report Size (8)
    0x95, 0x02,        //     Report Count (2)
    0x81, 0x02,        //     Input (Data,Var,Abs)
    0xC0,              //   End Collection (Physical)
    0xC0               // End Collection (Application)
};

static IOLock *gLock = nullptr;
static Snapshot gLatest{1, 0, 0, 0, 0, 0, disabled, 0, {}};
static PenCtrl gCtrl{1, kCtrlHidEnable | kCtrlPalmReject | kCtrlFlipX | kCtrlFlipY | kCtrlTiltEnable, -1, 0, 1, {}};
static PenDiag gDiag{1, disabled, 0, 0, {}, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, {}, 0};
struct GkPoint { uint64_t time; int32_t x,y; uint32_t pressure,flags; };
struct GkPacket { uint64_t time,slots,serial; };
struct GkStream {
    uint32_t version,state;
    uint64_t total;
    GkPoint points[12];
    GkPacket packets[8];
    uint64_t pressure;
};
static_assert(sizeof(GkStream)==504);

// Coordinates are produced under gLock. The IF0 completion never takes it.
static GkPoint gPositions[12]{};
static uint64_t gPositionCount=0;
static GkPacket gPackets[8]{};
static uint64_t gSerial=0;
static void storePacket(uint64_t time,uint64_t slots) {
    uint64_t seq=__atomic_add_fetch(&gSerial,1ULL,__ATOMIC_RELAXED);
    auto &dst=gPackets[seq%8];
    __atomic_store_n(&dst.serial,0ULL,__ATOMIC_SEQ_CST);
    __atomic_store_n(&dst.time,time,__ATOMIC_RELEASE);
    __atomic_store_n(&dst.slots,slots,__ATOMIC_RELEASE);
    __atomic_store_n(&dst.serial,seq,__ATOMIC_RELEASE);
}
static void appendPoint(uint64_t time,int x,int y,unsigned pressure,unsigned flags) {
    gPositions[gPositionCount%12]={time,x,y,pressure,flags};
    ++gPositionCount;
}
static uint64_t gLastSysctlRead = 0;
static uint64_t gLastProximityTime = 0;
static uint64_t gLastHintTime = 0;
static uint64_t gPalmWindowTicks = 0;
static uint64_t gIdleHoldTicks = 0;
static uint64_t gStylusNoiseHoldTicks = 0;
static uint64_t gStylusNoiseUntil = 0;
static uint32_t gStylusNoiseDrops = 0;
static uint32_t gCascadeIdle = 0;
static uint32_t gMasterResetSeq = 0;

static inline bool isStylusNoiseGated(uint64_t now) {
    const uint64_t until = __atomic_load_n(&gStylusNoiseUntil, __ATOMIC_ACQUIRE);
    return until != 0ULL && now < until;
}

// Lock-free atomic pressure mailbox updated from USB IF0 IRQ callback.
static uint64_t gMcuPacked = 0; // (stamp>>8)<<16 | slots[3]
static uint64_t gMcuSlots = 0;  // 4x u16 slots packed
static uint32_t gMcuSeq = 0;
static uint64_t gRx0Count = 0;
static uint64_t gPressCount = 0;
static uint64_t gPalmBlockedCount = 0;
static uint64_t gStylusPose = 0;
static uint64_t gLastTipDownTime = 0;

} // namespace
} // namespace ego_pen

// System-wide macOS Digitizer Pen HID device (same IOHIDDevice ABI as GaokunTouch).
class GaokunPen final : public IOHIDDevice {
    OSDeclareDefaultStructors(GaokunPen)
    IONotifier *notification = nullptr;
    IOBufferMemoryDescriptor *reportBuf = nullptr;
    static bool published(void *target, void *, IOService *event, IONotifier *) {
        auto *self = static_cast<GaokunPen *>(target);
        for (auto *p = event->getProvider(); p; p = p->getProvider()) {
            if (p != self) continue;
            if (auto *uuid = OSDynamicCast(OSString, self->getProperty("displayUUID"))) {
                event->setProperty("Built-In", true);
                event->setProperty("DisplayIntegrated", true);
                event->setProperty("displayUUID", uuid);
            }
            break;
        }
        return true;
    }
public:
    OSString *newTransportString() const override { return OSString::withCString("SPI"); }
    OSString *newProductString() const override { return OSString::withCString("Gaokun3 M-Pencil"); }
    OSNumber *newVendorIDNumber() const override { return OSNumber::withNumber(0x12d1, 32); }
    OSNumber *newProductIDNumber() const override { return OSNumber::withNumber(0xcd54, 32); }
    OSNumber *newLocationIDNumber() const override { return OSNumber::withNumber(0x40050, 32); }
    OSNumber *newPrimaryUsagePageNumber() const override { return OSNumber::withNumber(0x0D, 32); }
    OSNumber *newPrimaryUsageNumber() const override { return OSNumber::withNumber(0x02, 32); }
    IOReturn newReportDescriptor(IOMemoryDescriptor **out) const override {
        if (!out) return kIOReturnBadArgument;
        *out = IOBufferMemoryDescriptor::withBytes(ego_pen::kPenReportDescriptor,
                                                   sizeof(ego_pen::kPenReportDescriptor),
                                                   kIODirectionNone);
        return *out ? kIOReturnSuccess : kIOReturnNoMemory;
    }
    bool start(IOService *provider) override {
#if GK3_NATIVE_TOUCH
        const bool bound = gaokun::bindPanel(this);
#else
        const bool bound = false;
#endif
        if (bound) {
            setProperty("DisplayIntegrated", true);
            setProperty("DigitizerCollectionDispatch", true);
        }
        setProperty("Built-In", true);
        setProperty("HIDDefaultBehavior", true);
        if (auto *match = IOService::serviceMatching("IOHIDEventService")) {
            notification = IOService::addMatchingNotification(gIOFirstPublishNotification, match, published, this, nullptr);
            match->release();
        }
        reportBuf = IOBufferMemoryDescriptor::withCapacity(32, kIODirectionNone);
        if (!IOHIDDevice::start(provider)) {
            OSSafeReleaseNULL(reportBuf);
            if (notification) { notification->remove(); notification = nullptr; }
            return false;
        }
        IOLog("GK3Pen: HID stylus published display-bound=%u\n", unsigned(bound));
        return true;
    }
    void stop(IOService *provider) override {
        if (notification) { notification->remove(); notification = nullptr; }
        OSSafeReleaseNULL(reportBuf);
        IOHIDDevice::stop(provider);
    }
    bool emit(const ego_pen::PenHidReport &r) {
        if (!reportBuf || isInactive()) return false;
        memcpy(reportBuf->getBytesNoCopy(), &r, sizeof(r));
        reportBuf->setLength(sizeof(r));
        return handleReport(reportBuf, kIOHIDReportTypeInput, 0) == kIOReturnSuccess;
    }
    void reportIrqStats(bool latch, uint32_t hits, uint32_t guards,
                        uint32_t csumBad, uint32_t busFiller, uint32_t noiseDrops) {
        if (isInactive()) return;
        setProperty("GaokunPenIrqLatch", unsigned(latch), 32);
        setProperty("GaokunPenIrqHits", hits, 32);
        setProperty("GaokunPenGuardReads", guards, 32);
        setProperty("GaokunPenCsumBad", csumBad, 32);
        setProperty("GaokunPenBusFiller", busFiller, 32);
        setProperty("GaokunPenNoiseDrops", noiseDrops, 32);
    }
};
OSDefineMetaClassAndStructors(GaokunPen, IOHIDDevice)

namespace ego_pen {
namespace {

class Slave {
    IOMemoryMap *mapping = nullptr;
    volatile uint32_t *regs = nullptr;
    uint32_t saved[5]{}, latch[5]{};
    uint32_t savedIrqCfg = 0;
    uint32_t halfPeriod = 1, originalReport = 0;
    uint32_t icidVal = 0, rawSelVal = 0;
    uint32_t csumBad = 0, busFiller = 0;
    FrameStatus lastStatus = kFrameAllZero;
    bool configured = false, changedReport = false;
    bool irqConfigured = false, irqLatch = false;

    volatile uint32_t &pin(unsigned n, unsigned word = 0) { return regs[n * 1024 + word]; }
    static uint64_t ticks() {
        uint64_t stamp;
        asm volatile("mrs %0, cntvct_el0" : "=r"(stamp));
        return stamp;
    }
    void phase() const {
        const auto stamp = ticks();
        while (ticks() - stamp < halfPeriod) {}
    }
    void transfer(const uint8_t *tx, uint8_t *rx, unsigned length) {
        auto &clock = pin(kClock, 1);
        auto &data = pin(kMosi, 1);
        auto &input = pin(kMiso, 1);
        pin(kSelect, 1) = 0;
        phase();
        for (unsigned i = 0; i < length; ++i) {
            const uint8_t out = tx ? tx[i] : 0;
            uint8_t in = 0;
            for (unsigned bit = 128; bit; bit >>= 1) {
                clock = 0;
                data = (out & bit) ? 2U : 0U;
                phase();
                clock = 2;
                phase();
                if (rx && (input & 1U)) in |= uint8_t(bit);
            }
            if (rx) rx[i] = in;
        }
        pin(kSelect, 1) = 2;
        asm volatile("dsb sy" ::: "memory");
    }
    void command(uint8_t cmd, const uint8_t *bytes, unsigned length) {
        uint8_t packet[10] = {0xf4, cmd};
        memcpy(packet + 2, bytes, length);
        transfer(packet, nullptr, length + 2);
    }
    void read(uint8_t cmd, uint8_t *bytes, unsigned length) {
        uint8_t packet[FrameBytes + 3] = {0xf5, cmd};
        transfer(packet, packet, length + 3);
        memcpy(bytes, packet + 3, length);
    }
    void burst() {
        uint8_t repeat = 0x31, increment = 0x10;
        command(0x13, &repeat, 1);
        command(0x0d, &increment, 1);
    }
    static void encode(uint8_t *p, uint32_t value) {
        for (unsigned i = 0; i < 4; ++i) p[i] = uint8_t(value >> (8 * i));
    }
    uint32_t reg(uint32_t address) {
        uint8_t v[4] = {}, direction = 0;
        burst();
        encode(v, address);
        command(0x00, v, 4);
        command(0x0c, &direction, 1);
        read(0x08, v, 4);
        return le16(v) | (uint32_t(le16(v + 2)) << 16);
    }
    void writeReg(uint32_t address, uint32_t value) {
        uint8_t v[8];
        burst();
        encode(v, address);
        encode(v + 4, value);
        command(0x00, v, 8);
    }
public:
    ~Slave() {
        if (changedReport) writeReg(kRawSelect, originalReport);
        if (irqConfigured) {
            pin(kInterrupt, 2) = savedIrqCfg;
            pin(kInterrupt, 3) = 0u;
            asm volatile("dsb sy" ::: "memory");
        }
        if (configured) {
            pin(kSelect, 1) = 2;
            for (unsigned i = 0; i < 5; ++i) {
                if (i >= 1 && i <= 3) pin(kPins[i], 1) = latch[i] & 2U;
                pin(kPins[i]) = saved[i];
            }
            asm volatile("dsb sy" ::: "memory");
        }
        OSSafeReleaseNULL(mapping);
    }
    uint32_t icid() const { return icidVal; }
    uint32_t rawOutSel() const { return rawSelVal; }
    const uint32_t *savedPins() const { return saved; }
    bool irqLatched() const { return irqLatch; }
    uint32_t csumBadCount() const { return csumBad; }
    uint32_t busFillerCount() const { return busFiller; }
    FrameStatus lastFrameStatus() const { return lastStatus; }

    State initSlaveRegs() {
        uint8_t dummy[4] = {}, repeat = 0, increment = 0;
        read(0x08, dummy, 4);
        bool busOk = false;
        for (unsigned tries = 0; tries < 10; ++tries) {
            burst();
            read(0x13, &repeat, 1);
            read(0x0d, &increment, 1);
            if (repeat == 0x31 && increment == 0x10) { busOk = true; break; }
            IOSleep(1);
        }
        if (!busOk) {
            IOLog("GK3Pen: bus check failed conti=%x incr4=%x\n", repeat, increment);
            return badId;
        }
        icidVal = reg(kChipId);
        IOLog("GK3Pen: SPI20 slave ICID=%x\n", icidVal);
        if ((icidVal & 0xffffff00U) != 0x83121a00U) return badId;
        originalReport = reg(kRawSelect);
        if (originalReport == UINT32_MAX) return initFailed;
        bool selOk = false;
        for (unsigned tries = 0; tries < 50; ++tries) {
            writeReg(kRawSelect, 0xf6);
            changedReport = true;
            rawSelVal = reg(kRawSelect);
            if ((rawSelVal & 0xffU) == 0xf6U) { selOk = true; break; }
            IOSleep(1);
        }
        if (!selOk) {
            IOLog("GK3Pen: raw_out_sel<-0xf6 failed read=%x\n", rawSelVal);
            return initFailed;
        }
        writeReg(kRawAddress, 0x5aa5);
        return ready;
    }

    State open() {
        constexpr uint64_t kTlmm = 0xf100000;
        constexpr unsigned kLength = 0x17000; // covers up to GPIO 90 (90*0x1000 = 0x5a000? NO! 91*4096 = 0x5b000!)
        constexpr unsigned kTlmmSpan = 0x60000;
        (void)kLength;
        auto *mem = IODeviceMemory::withRange(kTlmm, kTlmmSpan);
        mapping = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        if (!mapping || !mapping->getVirtualAddress() ||
            mapping->getPhysicalAddress() != kTlmm || mapping->getLength() != kTlmmSpan)
            return badPins;
        regs = reinterpret_cast<volatile uint32_t *>(mapping->getVirtualAddress());
        uint64_t freq = 0;
        asm volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        halfPeriod = unsigned(freq / 12000000U); // ~6 MHz SPI bit-bang
        if (!halfPeriod) halfPeriod = 1;

        // Allow GPIO87-90 in either GPIO (func=0) or QUP20 SPI (func=1), matching
        // GaokunSpi.cpp for SPI6. GPIO39 (IRQ) must have func=0 (UEFI leaves OE=1
        // cfg=0x200 before OS configures it as unbiased input, matching ts1_default).
        for (unsigned i = 0; i < 5; ++i) {
            saved[i] = pin(kPins[i]);
            latch[i] = pin(kPins[i], 1);
            const unsigned func = (saved[i] & kFunctionMask) >> 2;
            const bool allowedFunc = (i < 4) ? (func == 0 || func == 1) : (func == 0);
            if (saved[i] == UINT32_MAX || !allowedFunc) {
                IOLog("GK3Pen: badPin idx=%u gpio=%u cfg=%x\n", i, kPins[i], saved[i]);
                return badPins;
            }
        }
        for (unsigned i = 1; i <= 3; ++i) pin(kPins[i], 1) = 2;
        configured = true;
        for (unsigned i = 0; i < 5; ++i) {
            // Pull-up CS (3), pull-down MISO/MOSI/CLK (1), no-bias IRQ (0).
            const unsigned pull = (i == 3) ? 3U : (i < 3 ? 1U : 0U);
            const auto desired = (saved[i] & ~kPinFields) | pull | (i >= 1 && i <= 3 ? kInputOutput : 0U);
            pin(kPins[i]) = desired;
            asm volatile("dsb sy" ::: "memory");
            if ((pin(kPins[i]) & kPinFields) != (desired & kPinFields)) return badPins;
        }
        // Enable TLMM hardware falling-edge raw status latch on GPIO39 with
        // INTR_ENABLE=0 (zero GIC summary IRQ delivery), mirroring GPIO175.
        savedIrqCfg = pin(kInterrupt, 2);
        if (savedIrqCfg != UINT32_MAX) {
            const uint32_t cfg = (savedIrqCfg & ~kTlmmIntrCfgMask) | kTlmmFallingRawLatch;
            pin(kInterrupt, 2) = cfg;
            asm volatile("dsb sy" ::: "memory");
            pin(kInterrupt, 3) = 0u;
            asm volatile("dsb sy" ::: "memory");
            irqConfigured = true;
            irqLatch = ((pin(kInterrupt, 2) & kTlmmIntrCfgMask) == kTlmmFallingRawLatch);
        }
        return initSlaveRegs();
    }

    bool edgePending() { return irqLatch && ((pin(kInterrupt, 3) & 1U) != 0U); }
    bool levelLow() { return (pin(kInterrupt, 1) & 1U) == 0U; }
    bool pending() { return edgePending() || levelLow(); }
    void ackPending() {
        if (irqLatch) {
            pin(kInterrupt, 3) = 0u;
            asm volatile("dsb st" ::: "memory");
        }
    }
    void frame(uint8_t *dst) {
        // Clear hardware falling-edge latch right before reading 0x30 so any
        // new edge arriving after this transfer begins is preserved.
        ackPending();
        read(0x30, dst, FrameBytes);
        lastStatus = classifyFrame(dst, FrameBytes);
        if (lastStatus == kFrameBadChecksum) ++csumBad;
        else if (lastStatus == kFrameBusFiller) ++busFiller;
    }
};

GaokunPen *publishPenHid() {
    auto *sym = OSSymbol::withCString("GaokunPen");
    const auto *meta = sym ? OSMetaClass::getMetaClassWithName(sym) : nullptr;
    OSSafeReleaseNULL(sym);
    if (!meta) {
        IOLog("GK3Pen: GaokunPen MetaClass unavailable\n");
        return nullptr;
    }
    auto *query = IOService::serviceMatching("IOHIDResource");
    auto *provider = query ? IOService::waitForMatchingService(query, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(query);
    if (!provider) {
        IOLog("GK3Pen: IOHIDResource unavailable\n");
        return nullptr;
    }
    auto *dev = OSTypeAlloc(GaokunPen);
    const bool attached = dev && dev->init() && dev->attach(provider);
    if (!attached || !dev->start(provider)) {
        if (attached) dev->detach(provider);
        OSSafeReleaseNULL(dev);
    }
    provider->release();
    return dev;
}

void setState(State value) {
    IOLockLock(gLock);
    gLatest.state = value;
    gDiag.state = value;
    ++gLatest.sequence;
    IOLockUnlock(gLock);
}

void worker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(), "gaokun-pen");
    uint64_t pressMaxAge = 0, releaseDelay = 0, staleLimit = 0, activeWindow = 0, reinitGap = 0, idleFrameGap = 0;
    nanoseconds_to_absolutetime(200000000ULL, &pressMaxAge);
    nanoseconds_to_absolutetime(30000000ULL, &releaseDelay);
    nanoseconds_to_absolutetime(150000000ULL, &staleLimit);
    nanoseconds_to_absolutetime(5000000000ULL, &activeWindow);
    nanoseconds_to_absolutetime(1000000000ULL, &reinitGap);
    nanoseconds_to_absolutetime(10000000000ULL, &idleFrameGap);

    while (!GaokunTouchStats::get(gTouch.ready)) IOSleep(50);

    GaokunPen *penHid = publishPenHid();
    IOLockLock(gLock);
    gDiag.hidReady = penHid ? 1U : 0U;
    IOLockUnlock(gLock);

    solver::TiltState tilt{};
    solver::StaleFilter stale{};
    solver::SmoothFilter smooth{};

    bool inRange = false, touching = false;
    bool curEraser = false;
    int lastX = 0, lastY = 0, lastTx = 0, lastTy = 0;
    uint64_t validTime = 0, releaseAt = 0, lastActiveTime = 0, lastReinit = 0;
    uint32_t lastMcuSeq = 0;
    uint32_t irqHits = 0, guardReads = 0, reportTicks = 0;
    uint16_t slots[4] = {};
    unsigned playIdx = 4;
    uint8_t prevFrame[FrameBytes] = {};

    auto emitLeave = [&]() {
        if (!inRange) return;
        if (penHid) {
            PenHidReport r{1, 0, uint16_t(lastX), uint16_t(lastY), 0, 0, 0};
            if (penHid->emit(r)) {
                IOLockLock(gLock);
                ++gDiag.hidReports;
                IOLockUnlock(gLock);
            }
        }
        inRange = false;
        touching = false;
        releaseAt = 0;
        tilt.reset();
        smooth.reset();
        // Clear tipDown while retaining last pose/tilt for the 800 ms post-hover fan cone.
        const uint64_t prevPose = __atomic_load_n(&gStylusPose, __ATOMIC_ACQUIRE);
        __atomic_store_n(&gStylusPose, prevPose & ~gaokun::touch_opt::kPoseBitTipDown, __ATOMIC_RELEASE);
        IOLockLock(gLock);
        appendPoint(mach_absolute_time(),lastX,lastY,0,0);
        gDiag.inRange = 0;
        gDiag.touching = 0;
        IOLockUnlock(gLock);
    };

    for (;;) {
        if (!GaokunTouchStats::get(gTouch.ready)) {
            emitLeave();
            setState(waitingForTouch);
            IOSleep(100);
            continue;
        }

        Slave slave;
        const State opened = slave.open();
        IOLockLock(gLock);
        gLatest.state = opened;
        gDiag.state = opened;
        gDiag.icid = slave.icid();
        gDiag.rawOutSel = slave.rawOutSel();
        for (unsigned i = 0; i < 5; ++i) gDiag.pinMux[i] = slave.savedPins()[i];
        ++gLatest.sequence;
        IOLockUnlock(gLock);
        IOLog("GK3Pen-P4: open state=%u icid=%x sel=%x irqLatch=%u pins=%x,%x,%x,%x,%x\n",
              unsigned(opened), slave.icid(), slave.rawOutSel(), unsigned(slave.irqLatched()),
              slave.savedPins()[0], slave.savedPins()[1], slave.savedPins()[2],
              slave.savedPins()[3], slave.savedPins()[4]);
        irqHits = 0;
        guardReads = 0;
        reportTicks = 0;
        if (penHid) penHid->reportIrqStats(slave.irqLatched(), 0, 0, 0, 0,
            __atomic_load_n(&gStylusNoiseDrops, __ATOMIC_RELAXED));

        if (opened != ready) {
            // Retry every 2 s in case master FW was still loading at boot.
            IOSleep(2000);
            continue;
        }

        unsigned consecutiveBad = 0;
        uint64_t lastHdrSeen = mach_absolute_time();
        uint32_t lastResetSeq = __atomic_load_n(&gMasterResetSeq, __ATOMIC_ACQUIRE);
        while (GaokunTouchStats::get(gTouch.ready)) {
            if (gaokun_ec_is_lid_closed() != 0U) {
                emitLeave();
                IOSleep(100);
                continue;
            }
            uint64_t now = mach_absolute_time();
            const uint32_t resetSeq = __atomic_load_n(&gMasterResetSeq, __ATOMIC_ACQUIRE);
            if (resetSeq != lastResetSeq) {
                lastResetSeq = resetSeq;
                lastHdrSeen = 0;
            }
            IOLockLock(gLock);
            const PenCtrl ctrl = gCtrl;
            IOLockUnlock(gLock);
            // bits 8..10: 0 adaptive, 1 P1 pacing, 2..6 fixed ms.
            const unsigned mode = (ctrl.flags >> 8) & 7U;

            // Check fresh pressure / MCU hint / userspace sysctl lease for active mode.
            const uint32_t mseq = __atomic_load_n(&gMcuSeq, __ATOMIC_ACQUIRE);
            const uint64_t packed = __atomic_load_n(&gMcuPacked, __ATOMIC_ACQUIRE);
            uint64_t pressTime = (packed >> 16) << 8;
            uint16_t newestPress = uint16_t(packed & 0xffffU);
            if (mseq != lastMcuSeq) {
                lastMcuSeq = mseq;
                const uint64_t s = __atomic_load_n(&gMcuSlots, __ATOMIC_ACQUIRE);
                slots[0] = uint16_t(s & 0xffffU);
                slots[1] = uint16_t((s >> 16) & 0xffffU);
                slots[2] = uint16_t((s >> 32) & 0xffffU);
                slots[3] = uint16_t((s >> 48) & 0xffffU);
                playIdx = 0;
                lastActiveTime = now;
            }
            const uint64_t hintT = __atomic_load_n(&gLastHintTime, __ATOMIC_ACQUIRE);
            const uint64_t readT = __atomic_load_n(&gLastSysctlRead, __ATOMIC_ACQUIRE);
            const bool hot = inRange ||
                isRecent(now, lastActiveTime, activeWindow) ||
                isRecent(now, hintT, activeWindow) ||
                isRecent(now, readT, activeWindow);

            // Synchronize reads to TLMM GPIO39 falling-edge raw-status latch
            // (0x1a, INTR_ENABLE=0) in adaptive mode 0: active pen locks onto
            // 240 Hz falling edges, while idle waits up to 3500 ms so hardware
            // IDLE drops bit-banged SPI20 polling from 25 Hz to ~0.33-0.67 Hz.
            const bool fast = inRange || isRecent(now, pressTime, pressMaxAge) ||
                isRecent(now, lastActiveTime, pressMaxAge);
            const unsigned period = mode==1 ? 4U : (mode>=2 && mode<=6 ? mode : 5U);
            const unsigned pauseMs = fast ? period : (hot ? (mode==1 ? 16U : 8U) : 40U);
            auto waitScan = [&](unsigned ms) {
                const bool busFiller = (slave.lastFrameStatus() == kFrameBusFiller);
                if (mode == 0 && slave.irqLatched() && !busFiller) {
                    const auto res = waitForSlaveFrame(
                        fast, hot, ms, consecutiveBad,
                        [&]() { return slave.edgePending(); },
                        [&]() { return slave.levelLow(); },
                        [&]() {
                            if (!GaokunTouchStats::get(gTouch.ready) ||
                                gaokun_ec_is_lid_closed() != 0U)
                                return true;
                            if (fast) return false;
                            if (__atomic_load_n(&gMcuSeq, __ATOMIC_ACQUIRE) != mseq)
                                return true;
                            if (!hot) {
                                if (__atomic_load_n(&gLastHintTime, __ATOMIC_ACQUIRE) != hintT ||
                                    __atomic_load_n(&gLastSysctlRead, __ATOMIC_ACQUIRE) != readT)
                                    return true;
                            }
                            return false;
                        },
                        [](unsigned sleepMs) { IOSleep(sleepMs); });
                    if (res == kWaitIrqHit) ++irqHits;
                    else if (res == kWaitGuard) ++guardReads;
                    if (!fast && penHid && (reportTicks < 4U || (reportTicks & 15U) == 0U)) {
                        penHid->reportIrqStats(slave.irqLatched(), irqHits, guardReads,
                                               slave.csumBadCount(), slave.busFillerCount(),
                                               __atomic_load_n(&gStylusNoiseDrops, __ATOMIC_RELAXED));
                    }
                    if (!fast) ++reportTicks;
                    return;
                }
                if (mode == 0 && !fast) {
                    const unsigned slice = hot ? 2U : 8U;
                    while (ms > slice) {
                        IOSleep(slice);
                        if (__atomic_load_n(&gMcuSeq, __ATOMIC_ACQUIRE) != mseq ||
                            !GaokunTouchStats::get(gTouch.ready) ||
                            gaokun_ec_is_lid_closed() != 0U) return;
                        ms -= slice;
                    }
                }
                IOSleep(ms);
                if (!fast && penHid && (reportTicks < 4U || (reportTicks & 15U) == 0U)) {
                    penHid->reportIrqStats(slave.irqLatched(), irqHits, guardReads,
                                           slave.csumBadCount(), slave.busFillerCount(),
                                           __atomic_load_n(&gStylusNoiseDrops, __ATOMIC_RELAXED));
                }
                if (!fast) ++reportTicks;
            };
            if (inRange && ((releaseAt && now >= releaseAt) ||
                            (validTime && now - validTime > staleLimit))) emitLeave();

            uint8_t frame[FrameBytes];
            slave.frame(frame);
            const bool hdrOk = frameValid(frame, sizeof(frame));

            if (!hdrOk) {
                // Mirror Linux himax_hx83121a_pen.c pen_ic_idle(): while master
                // HX83121A is in hardware IDLE the cascade slave emits a frame
                // only every ~3 s (up to ~6 s at entry), so empty reads are
                // expected as long as a valid frame arrived within 10 s.
                const bool penIcIdle =
                    (__atomic_load_n(&gCascadeIdle, __ATOMIC_ACQUIRE) != 0U) &&
                    lastHdrSeen && now >= lastHdrSeen && (now - lastHdrSeen < idleFrameGap);
                if (!penIcIdle) {
                    ++consecutiveBad;
                    IOLockLock(gLock);
                    ++gLatest.errors;
                    ++gDiag.hdrBad;
                    memcpy(gDiag.rawHdr, frame, 4);
                    IOLockUnlock(gLock);
                }
                if (consecutiveBad >= 30 && (!lastReinit || now - lastReinit >= reinitGap)) {
                    lastReinit = now;
                    const State r = slave.initSlaveRegs();
                    IOLockLock(gLock);
                    ++gDiag.reinits;
                    gDiag.icid = slave.icid();
                    gDiag.rawOutSel = slave.rawOutSel();
                    IOLockUnlock(gLock);
                    IOLog("GK3Pen: re-init after %u bad frames -> state=%u\n", consecutiveBad, unsigned(r));
                    if (r == ready) {
                        consecutiveBad = 0;
                        lastHdrSeen = now;
                    }
                }
                waitScan(!mode && fast && consecutiveBad==1 ? 2U : pauseMs);
                continue;
            }
            consecutiveBad = 0;
            lastHdrSeen = now;
            // An IF0 update during a bit-banged transfer should not cost a scan.
            const uint64_t latest = __atomic_load_n(&gMcuPacked, __ATOMIC_ACQUIRE);
            now = mach_absolute_time();
            pressTime = (latest >> 16) << 8;
            newestPress = uint16_t(latest);
            if (latest != packed) playIdx = 4;

            const bool same = (memcmp(frame, prevFrame, sizeof(frame)) == 0);
            if (!same) memcpy(prevFrame, frame, sizeof(frame));

            // Publish snapshot for InkPDF / diagnostics.
            IOLockLock(gLock);
            if (!same) gLatest.time = now;
            if (!same) memcpy(gLatest.frame, frame, sizeof(frame));
            ++gLatest.frames;
            if (!same) ++gLatest.sequence;
            gDiag.frames = gLatest.frames;
            memcpy(gDiag.rawHdr, frame, 4);
            IOLockUnlock(gLock);

            if (same) {
                if (touching && (!newestPress || !isRecent(now, pressTime, pressMaxAge))) emitLeave();
                waitScan(pauseMs);
                continue;
            }

            unsigned ar = 0, ac = 0;
            const bool rawPen = anchor(frame, ar, ac);
            // Master suffix[24] >= 3000 (stock HimaxAfeAdapter::BuildStylus): suppress
            // spurious slave stylus frames under strong RF/charger interference.
            const bool noiseGated = rawPen && isStylusNoiseGated(now);
            if (noiseGated) __atomic_fetch_add(&gStylusNoiseDrops, 1U, __ATOMIC_RELAXED);
            const bool hasPen = rawPen && !noiseGated;
            if (hasPen) {
                lastActiveTime = now;

                int g1[81], g2[81];
                for (unsigned k = 0; k < 81; ++k) {
                    g1[k] = int(int16_t(le16(frame + 8 + 2 * k)));
                    g2[k] = int(int16_t(le16(frame + 4 + 2 * (85 + k))));
                }
                const bool pressFresh = isRecent(now, pressTime, pressMaxAge);
                const bool contact = pressFresh && newestPress > 0;
                const bool restart = !inRange || !validTime ||
                    (now - validTime > releaseDelay) || (contact && !touching);
                const bool skip = stale.check(g1, int(ar), int(ac)) && !restart;

                if (!skip) {
                    int lc = 0, lr = 0;
                    solver::solveLocalRegion(g1, int(ar), int(ac), lc, lr, ctrl.panelKind == 2 ? 1 : 0);
                    int col = lc + (int(ac) - 4) * solver::kUnit;
                    int row = lr + (int(ar) - 4) * solver::kUnit;

                    int tx = 0, ty = 0;
                    if (ctrl.flags & kCtrlTiltEnable) {
                        const unsigned a2r = frame[4 + 2 * 83];
                        const unsigned a2c = frame[4 + 2 * 84];
                        int c2 = 0, r2 = 0, s2 = 0;
                        if (!(a2r == 0xff && a2c == 0xff) &&
                            solver::solveTx2(g2, int(a2r), int(a2c), c2, r2, s2)) {
                            tilt.update(col, row, c2, r2, solver::sum3x3(g1, 4, 4), s2, contact ? 1 : 0);
                        }
                        tilt.revise(contact ? 1 : 0, col, row);
                        // Landscape mapping: X = col (long axis), Y = row (short axis).
                        tx = (ctrl.flags & kCtrlFlipX) ? -tilt.outC : tilt.outC;
                        ty = (ctrl.flags & kCtrlFlipY) ? -tilt.outR : tilt.outR;
                    }
                    col = solver::colPitchMap(col, ctrl.panelKind);
                    if (ctrl.flags & kCtrlFlipX) col = solver::kSensorCols * solver::kUnit - col;
                    if (ctrl.flags & kCtrlFlipY) row = solver::kSensorRows * solver::kUnit - row;

                    // Map sensor cells -> landscape 1/10 px: X in [0..25599], Y in [0..15999].
                    int px = int((int64_t(col) * 25600LL) / (solver::kSensorCols * solver::kUnit));
                    int py = int((int64_t(row) * 16000LL) / (solver::kSensorRows * solver::kUnit));
                    // Optional signed corrections in tenths of a panel pixel.
                    // All zero by default. Y top/bottom allow scale + translation.
                    const int dx = solver::clampInt(int32_t(ctrl.reserved[0]), -1600, 1600);
                    const int top = solver::clampInt(int32_t(ctrl.reserved[1]), -1600, 1600);
                    const int bottom = solver::clampInt(int32_t(ctrl.reserved[2]), -1600, 1600);
                    px += dx;
                    py += top + int(int64_t(bottom-top)*py/15999);
                    px = solver::clampInt(px, 0, 25599);
                    py = solver::clampInt(py, 0, 15999);
                    smooth.apply(px, py, restart);
                    lastX = px;
                    lastY = py;
                    lastTx = solver::clampInt(tx, -90, 90);
                    lastTy = solver::clampInt(ty, -90, 90);
                }

                // Publish lock-free pose + screen-space barrel vector (tip -> barrel)
                // BEFORE updating gLastProximityTime so palmSnapshot() sees consistent pose.
                // Note: tilt.outC = asin((col_tip - col_barrel)/len), so with kCtrlFlipX
                // screen X_barrel - X_tip has the SAME sign as +tilt.outC (and opposite when unflipped).
                const int palmTiltX = (ctrl.flags & kCtrlTiltEnable)
                    ? ((ctrl.flags & kCtrlFlipX) ? tilt.outC : -tilt.outC) : 0;
                const int palmTiltY = (ctrl.flags & kCtrlTiltEnable)
                    ? ((ctrl.flags & kCtrlFlipY) ? tilt.outR : -tilt.outR) : 0;
                const uint64_t packedPose = gaokun::touch_opt::packStylusPose(
                    lastX / 10, lastY / 10, palmTiltX, palmTiltY, true, contact);
                __atomic_store_n(&gStylusPose, packedPose, __ATOMIC_RELEASE);
                if (contact) __atomic_store_n(&gLastTipDownTime, now, __ATOMIC_RELEASE);
                __atomic_store_n(&gLastProximityTime, now, __ATOMIC_RELEASE);

                // 4-slot incell pressure playback (newest decides lift, slots smooth stroke).
                const uint16_t rawP = (mode==1 && playIdx < 4 && slots[0]) ? slots[playIdx] : newestPress;
                if (playIdx < 4) ++playIdx;
                const uint16_t mappedP = contact ? uint16_t(solver::mapPressure(rawP ? rawP : newestPress)) : 0U;

                // Switch pen <-> eraser only while hovering, never mid-stroke.
                if (!contact) curEraser = (ctrl.flags & kCtrlEraser) != 0;

                inRange = true;
                touching = contact;
                validTime = now;
                releaseAt = 0;

                // Publish before synchronous HID delivery so PDF input never waits on it.
                IOLockLock(gLock);
                appendPoint(now,lastX,lastY,contact ? newestPress : 0,1U|(contact ? 2U:0U));
                IOLockUnlock(gLock);
                if (penHid && (ctrl.flags & kCtrlHidEnable)) {
                    uint8_t flags = (1U << 4); // In Range
                    if (curEraser) {
                        flags |= (1U << 2); // Invert
                        if (contact) flags |= (1U << 3); // Eraser active
                    } else if (contact) {
                        flags |= (1U << 0); // Tip Switch
                    }
                    if (ctrl.flags & kCtrlBarrel) flags |= (1U << 1);
                    PenHidReport r{
                        1, flags,
                        uint16_t(lastX), uint16_t(lastY),
                        mappedP,
                        int8_t(lastTx), int8_t(lastTy)
                    };
                    if (penHid->emit(r)) {
                        gaokun_input_activity();
                        IOLockLock(gLock);
                        ++gDiag.hidReports;
                        IOLockUnlock(gLock);
                    }
                }

                IOLockLock(gLock);
                ++gDiag.validPenFrames;
                gDiag.inRange = 1;
                gDiag.touching = contact ? 1U : 0U;
                gDiag.eraser = curEraser ? 1U : 0U;
                gDiag.lastPressure = mappedP;
                gDiag.x = lastX;
                gDiag.y = lastY;
                gDiag.tiltX = lastTx;
                gDiag.tiltY = lastTy;
                IOLockUnlock(gLock);
            } else if (inRange) {
                if (!releaseAt) releaseAt = now + releaseDelay;
                if (now >= releaseAt || (validTime && now - validTime > staleLimit)) {
                    emitLeave();
                }
            }

            waitScan(pauseMs);
        }
        emitLeave();
    }
}

int sysctlFrame SYSCTL_HANDLER_ARGS {
    auto *current = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!current) return ENXIO;
    IOLockLock(current);
    if (req->oldptr && req->oldlen == sizeof(Snapshot)) {
        __atomic_store_n(&gLastSysctlRead, mach_absolute_time(), __ATOMIC_RELEASE);
    }
    auto data = gLatest;
    const auto pressure = __atomic_load_n(&gMcuPacked, __ATOMIC_ACQUIRE);
    data.pressureTime = (pressure >> 16) << 8;
    data.pressure = uint16_t(pressure & 0xffffU);
    IOLockUnlock(current);
    return SYSCTL_OUT(req, &data, sizeof(data));
}

int sysctlStream SYSCTL_HANDLER_ARGS {
    auto *current=__atomic_load_n(&gLock,__ATOMIC_ACQUIRE);
    if (!current) return ENXIO;
    GkStream out{};
    out.version=4;
    IOLockLock(current);
    out.state=gLatest.state;
    out.total=gPositionCount;
    memcpy(out.points,gPositions,sizeof(gPositions));
    IOLockUnlock(current);
    for(unsigned i=0;i<8;++i) {
        const auto &src=gPackets[i];
        const uint64_t ticket=__atomic_load_n(&src.serial,__ATOMIC_ACQUIRE);
        if(!ticket)continue;
        const uint64_t ts=__atomic_load_n(&src.time,__ATOMIC_ACQUIRE);
        const uint64_t values=__atomic_load_n(&src.slots,__ATOMIC_ACQUIRE);
        if(ticket==__atomic_load_n(&src.serial,__ATOMIC_ACQUIRE))
            out.packets[i]={ts,values,ticket};
    }
    out.pressure=__atomic_load_n(&gMcuPacked,__ATOMIC_ACQUIRE);
    const uint64_t now=mach_absolute_time();
    for(auto &p:out.points) if(!isRecent(now,p.time,gPalmWindowTicks)) p={};
    for(auto &p:out.packets) if(!isRecent(now,p.time,gPalmWindowTicks)) p={};
    if(req->oldptr && req->oldlen==sizeof(out))
        __atomic_store_n(&gLastSysctlRead,now,__ATOMIC_RELEASE);
    return SYSCTL_OUT(req,&out,sizeof(out));
}
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pen_stream, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlStream, "S,GaokunPenStream", "Gaokun3 bounded pen samples");

int sysctlDiag SYSCTL_HANDLER_ARGS {
    auto *current = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!current) return ENXIO;
    IOLockLock(current);
    auto d = gDiag;
    d.rx0Pkts = __atomic_load_n(&gRx0Count, __ATOMIC_ACQUIRE);
    d.pressurePkts = __atomic_load_n(&gPressCount, __ATOMIC_ACQUIRE);
    d.palmBlocked = __atomic_load_n(&gPalmBlockedCount, __ATOMIC_ACQUIRE);
    d.ctrlFlags = gCtrl.flags;
    IOLockUnlock(current);
    return SYSCTL_OUT(req, &d, sizeof(d));
}

int sysctlCtrl SYSCTL_HANDLER_ARGS {
    auto *current = __atomic_load_n(&gLock, __ATOMIC_ACQUIRE);
    if (!current) return ENXIO;
    PenCtrl cur{};
    IOLockLock(current);
    cur = gCtrl;
    IOLockUnlock(current);
    int err = SYSCTL_OUT(req, &cur, sizeof(cur));
    if (err || !req->newptr) return err;
    if (req->newlen != sizeof(PenCtrl)) return EINVAL;
    PenCtrl next{};
    err = SYSCTL_IN(req, &next, sizeof(next));
    if (err) return err;
    if (next.version != 1) return EINVAL;
    if (next.flags & kCtrlHintActive) {
        __atomic_store_n(&gLastHintTime, mach_absolute_time(), __ATOMIC_RELEASE);
        next.flags &= ~kCtrlHintActive;
    }
    IOLockLock(current);
    gCtrl = next;
    IOLockUnlock(current);
    return 0;
}

SYSCTL_PROC(_kern, OID_AUTO, gaokun_pen_frame, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlFrame, "S,GaokunPenSnapshot", "Gaokun3 pen SPI snapshot");
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pen_diag, CTLTYPE_OPAQUE | CTLFLAG_RD | CTLFLAG_LOCKED,
            nullptr, 0, sysctlDiag, "S,GaokunPenDiag", "Gaokun3 pen diagnostics");
SYSCTL_PROC(_kern, OID_AUTO, gaokun_pen_ctrl, CTLTYPE_OPAQUE | CTLFLAG_RW | CTLFLAG_LOCKED,
            nullptr, 0, sysctlCtrl, "S,GaokunPenCtrl", "Gaokun3 pen control");

} // namespace

#define EGO_PEN_HAS_PALM_SNAPSHOT 1
inline void notePalmBlocked() {
    __atomic_add_fetch(&gPalmBlockedCount, 1ULL, __ATOMIC_RELAXED);
}

inline void palmSnapshot(gaokun::touch_opt::StylusPalmState &out) {
    out = {};
    if (!__atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) return;
    if (!(__atomic_load_n(&gCtrl.flags, __ATOMIC_RELAXED) & kCtrlPalmReject)) return;
    out.enabled = true;
    const uint64_t now = mach_absolute_time();
    // Acquire gLastProximityTime before gStylusPose (pairs with release order in worker).
    const uint64_t prox = __atomic_load_n(&gLastProximityTime, __ATOMIC_ACQUIRE);
    const uint64_t tipT = __atomic_load_n(&gLastTipDownTime, __ATOMIC_ACQUIRE);
    const uint64_t pose = __atomic_load_n(&gStylusPose, __ATOMIC_ACQUIRE);
    const uint64_t pressure = __atomic_load_n(&gMcuPacked, __ATOMIC_ACQUIRE);
    const uint64_t pressT = uint16_t(pressure) ? ((pressure >> 16) << 8) : 0ULL;

    gaokun::touch_opt::unpackStylusPose(pose, out);
    auto ageMs = [&](uint64_t stamp) -> uint64_t {
        if (!stamp) return UINT64_MAX;
        if (now <= stamp) return 0ULL;
        uint64_t ns = 0ULL;
        absolutetime_to_nanoseconds(now - stamp, &ns);
        return ns / 1000000ULL;
    };
    const uint64_t proxMs  = ageMs(prox);
    const uint64_t pressMs = ageMs(pressT);
    const uint64_t tipMs   = ageMs(tipT);
    out.sinceRangeMs = proxMs < pressMs ? proxMs : pressMs;
    out.sinceTipMs   = tipMs < pressMs ? tipMs : pressMs;
    // Fail-safe: never leave tipDown latched if worker stalled past full-withdraw window.
    if (out.tipDown && out.sinceTipMs >= gaokun::touch_opt::StylusPalmFilter::kFullWithdrawMs)
        out.tipDown = false;
}

inline bool palmActive() {
    if (!__atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) return false;
    if (!(__atomic_load_n(&gCtrl.flags, __ATOMIC_RELAXED) & kCtrlPalmReject)) return false;
    const uint64_t prox = __atomic_load_n(&gLastProximityTime, __ATOMIC_ACQUIRE);
    // Bridge coordinate gaps while an actual pen contact is still reporting.
    const uint64_t pressure = __atomic_load_n(&gMcuPacked, __ATOMIC_ACQUIRE);
    const uint64_t now = mach_absolute_time();
    const bool active = isRecent(now, prox, gPalmWindowTicks) ||
        (uint16_t(pressure) && isRecent(now, (pressure >> 16) << 8, gPalmWindowTicks));
    if (active) __atomic_add_fetch(&gPalmBlockedCount, 1ULL, __ATOMIC_RELAXED);
    return active;
}

inline bool recentForIdleHold() {
    if (!__atomic_load_n(&gLock, __ATOMIC_ACQUIRE)) return false;
    const uint64_t prox = __atomic_load_n(&gLastProximityTime, __ATOMIC_ACQUIRE);
    const uint64_t hint = __atomic_load_n(&gLastHintTime, __ATOMIC_ACQUIRE);
    const uint64_t pressure = __atomic_load_n(&gMcuPacked, __ATOMIC_ACQUIRE);
    const uint64_t now = mach_absolute_time();
    return isRecent(now, prox, gIdleHoldTicks) ||
        isRecent(now, hint, gIdleHoldTicks) ||
        (uint16_t(pressure) && isRecent(now, (pressure >> 16) << 8, gIdleHoldTicks));
}

inline void setCascadeIdle(bool idle) {
    __atomic_store_n(&gCascadeIdle, idle ? 1U : 0U, __ATOMIC_RELEASE);
}

inline void forgetSlaveFrames() {
    __atomic_add_fetch(&gMasterResetSeq, 1U, __ATOMIC_RELEASE);
}

// Fail-open 200 ms lease updated by master GaokunTouch when suffix[24] >= 3000.
// Automatically expires if master enters IDLE, stalls, or closes SPI.
#define EGO_PEN_HAS_STYLUS_NOISE_GATE 1
inline void setStylusNoiseHigh(bool high) {
    if (!high) {
        __atomic_store_n(&gStylusNoiseUntil, 0ULL, __ATOMIC_RELEASE);
        return;
    }
    const uint64_t hold = __atomic_load_n(&gStylusNoiseHoldTicks, __ATOMIC_ACQUIRE);
    if (!hold) return;
    const uint64_t now = mach_absolute_time();
    const uint64_t until = (now <= UINT64_MAX - hold) ? (now + hold) : UINT64_MAX;
    __atomic_store_n(&gStylusNoiseUntil, until, __ATOMIC_RELEASE);
}

void start() {
    unsigned enable = 0;
    if (!PE_parse_boot_argn("gk-pen", &enable, sizeof(enable)) || enable != 1) return;
    nanoseconds_to_absolutetime(160000000ULL, &gPalmWindowTicks);
    nanoseconds_to_absolutetime(3000000000ULL, &gIdleHoldTicks);
    uint64_t noiseHoldTicks = 0;
    nanoseconds_to_absolutetime(200000000ULL, &noiseHoldTicks);
    __atomic_store_n(&gStylusNoiseHoldTicks, noiseHoldTicks, __ATOMIC_RELEASE);
    auto *created = IOLockAlloc();
    if (!created) return;
    __atomic_store_n(&gLock, created, __ATOMIC_RELEASE);
    setState(waitingForTouch);
    thread_t thread = nullptr;
    if (kernel_thread_start_priority(worker, nullptr, kGaokunPriHidPoll, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else setState(initFailed);
}

} // namespace ego_pen

extern "C" void gaokun_pen_report(const uint8_t *data, unsigned size) {
    __atomic_add_fetch(&ego_pen::gRx0Count, 1ULL, __ATOMIC_RELAXED);
    if (!__atomic_load_n(&ego_pen::gLock, __ATOMIC_ACQUIRE)) return;
    uint16_t slots[4];
    if (ego_pen::decodePressure4(size ? data[0] : 0, data, size, slots)) {
        const uint64_t stamp = mach_absolute_time();
        const uint64_t packed = ((stamp >> 8) << 16) | uint64_t(slots[3]);
        const uint64_t packedSlots = uint64_t(slots[0]) |
            (uint64_t(slots[1]) << 16) |
            (uint64_t(slots[2]) << 32) |
            (uint64_t(slots[3]) << 48);
        ego_pen::storePacket(stamp,packedSlots);
        __atomic_store_n(&ego_pen::gMcuSlots, packedSlots, __ATOMIC_RELEASE);
        __atomic_store_n(&ego_pen::gMcuPacked, packed, __ATOMIC_RELEASE);
        __atomic_add_fetch(&ego_pen::gMcuSeq, 1U, __ATOMIC_RELEASE);
        __atomic_add_fetch(&ego_pen::gPressCount, 1ULL, __ATOMIC_RELAXED);
    }
}

extern "C" void gaokun_pen_disconnected(void) {
    ego_pen::storePacket(mach_absolute_time(),0);
    __atomic_store_n(&ego_pen::gMcuPacked, 0ULL, __ATOMIC_RELEASE);
    __atomic_store_n(&ego_pen::gMcuSlots, 0ULL, __ATOMIC_RELEASE);
    const uint64_t prevPose = __atomic_load_n(&ego_pen::gStylusPose, __ATOMIC_ACQUIRE);
    __atomic_store_n(&ego_pen::gStylusPose, prevPose & ~gaokun::touch_opt::kPoseBitTipDown, __ATOMIC_RELEASE);
}
