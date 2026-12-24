// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunXhci.h: Standalone SC8280XP DWC3/xHCI 1.10 host controller core for
// external USB-C ports (c0 @ 0x0a600000, c1 @ 0x0a800000).
//
// Hardware constants grounded in GaokunUsb.h (verified on p12) and Linux
// sc8280xp dwc3/host.c + xhci-mem.c:
//   - c0: base=0x0a600000, gcc_clocks=0x0f000, GIC INTID=835, SID=0x820, 2 ports
//   - c1: base=0x0a800000, gcc_clocks=0x10000, GIC INTID=842, SID=0x860, 2 ports
//   - mp: base=0x0a400000 (PAUSED — shared SMMU CB6/CB126, rejected)
//   - Quirk: high-word-first 64-bit write strictly required on ERSTBA (0x1030+32*i).
//   - Zero dynamic allocation; caller supplies pinned, cache-coherent DMA arenas.
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::xhci {

// ---------------------------------------------------------------------------
// SC8280XP Controller Descriptors & Safety Policy
// ---------------------------------------------------------------------------
enum class ControllerId : uint8_t {
    C0 = 0,
    C1 = 1,
    MpPaused = 2,
};

struct ControllerSpec {
    ControllerId id;
    const char *name;
    uint32_t base;
    uint32_t gccClocks;
    uint32_t gicIrq;
    uint32_t smmuSid;
    uint8_t  maxPorts;
    uint32_t expectedHccParams1;
    bool     allowed;
};

constexpr ControllerSpec kSpecC0{
    ControllerId::C0, "c0", 0x0a600000U, 0x0f000U, 835U, 0x820U, 2U, 0x0110ffc5U, true
};
constexpr ControllerSpec kSpecC1{
    ControllerId::C1, "c1", 0x0a800000U, 0x10000U, 842U, 0x860U, 2U, 0x0110ffc5U, true
};
constexpr ControllerSpec kSpecMpPaused{
    ControllerId::MpPaused, "mp", 0x0a400000U, 0xab000U, 165U, 0x800U, 6U, 0x0120ffe5U, false
};

inline constexpr const ControllerSpec &specFor(ControllerId id) {
    return id == ControllerId::C0 ? kSpecC0 :
           id == ControllerId::C1 ? kSpecC1 : kSpecMpPaused;
}

// ---------------------------------------------------------------------------
// xHCI 1.10 Register Offsets (CAPLENGTH = 0x20, RTSOFF = 0x1000, DBOFF = 0x2000)
// ---------------------------------------------------------------------------
constexpr uint32_t kRegCapLength   = 0x0000U;
constexpr uint32_t kRegHcsParams1  = 0x0004U;
constexpr uint32_t kRegHcsParams2  = 0x0008U;
constexpr uint32_t kRegHccParams1  = 0x0010U;
constexpr uint32_t kRegDbOff       = 0x0014U;
constexpr uint32_t kRegRtsOff      = 0x0018U;

constexpr uint32_t kOpBase         = 0x0020U;
constexpr uint32_t kRegUsbCmd      = kOpBase + 0x00U; // 0x20
constexpr uint32_t kRegUsbSts      = kOpBase + 0x04U; // 0x24
constexpr uint32_t kRegPageSize    = kOpBase + 0x08U; // 0x28
constexpr uint32_t kRegCrcr        = kOpBase + 0x18U; // 0x38
constexpr uint32_t kRegDcbaap      = kOpBase + 0x30U; // 0x50
constexpr uint32_t kRegConfig      = kOpBase + 0x38U; // 0x58

constexpr uint32_t kRtBase         = 0x1000U;
constexpr uint32_t kRegIman0       = kRtBase + 0x20U; // 0x1020
constexpr uint32_t kRegImod0       = kRtBase + 0x24U; // 0x1024
constexpr uint32_t kRegErstSz0     = kRtBase + 0x28U; // 0x1028
constexpr uint32_t kRegErstBa0     = kRtBase + 0x30U; // 0x1030
constexpr uint32_t kRegErdp0       = kRtBase + 0x38U; // 0x1038

constexpr uint32_t kDbBase         = 0x2000U;

constexpr uint32_t kDwcGctl        = 0xc110U;
constexpr uint32_t kDwcSnpsId      = 0xc120U;
constexpr uint32_t kDwcSnps3110    = 0x33313130U;

// USBCMD bits
constexpr uint32_t kCmdRunStop     = 1U << 0;
constexpr uint32_t kCmdHcRst       = 1U << 1;
constexpr uint32_t kCmdInte        = 1U << 2;
constexpr uint32_t kCmdHsee        = 1U << 3;

// USBSTS bits
constexpr uint32_t kStsHch         = 1U << 0;
constexpr uint32_t kStsHse         = 1U << 2;
constexpr uint32_t kStsEint        = 1U << 3;
constexpr uint32_t kStsPcd         = 1U << 4;
constexpr uint32_t kStsCnr         = 1U << 11;
constexpr uint32_t kStsHce         = 1U << 12;
constexpr uint32_t kStsFatalMask   = kStsHse | (1U << 10) | kStsCnr | kStsHce;

// IMAN / ERDP bits
constexpr uint32_t kImanIp         = 1U << 0;
constexpr uint32_t kImanIe         = 1U << 1;
constexpr uint64_t kErdpEhb        = 1ULL << 3;

// PORTSC bits (xHCI 1.10 §5.4.8)
constexpr uint32_t kPortCcs        = 1U << 0;
constexpr uint32_t kPortPed        = 1U << 1;  // RW1CS — NEVER write 1 when acking changes!
constexpr uint32_t kPortPr         = 1U << 4;  // Port Reset
constexpr uint32_t kPortPp         = 1U << 9;  // Port Power
constexpr uint32_t kPortSpeedShift = 10U;
constexpr uint32_t kPortSpeedMask  = 0xfU << kPortSpeedShift;
constexpr uint32_t kPortCsc        = 1U << 17; // RW1CS
constexpr uint32_t kPortPec        = 1U << 18; // RW1CS
constexpr uint32_t kPortWrc        = 1U << 19; // RW1CS
constexpr uint32_t kPortOcc        = 1U << 20; // RW1CS
constexpr uint32_t kPortPrc        = 1U << 21; // RW1CS
constexpr uint32_t kPortPlc        = 1U << 22; // RW1CS
constexpr uint32_t kPortCec        = 1U << 23; // RW1CS
constexpr uint32_t kPortRw1cMask   =
    kPortPed | kPortCsc | kPortPec | kPortWrc | kPortOcc | kPortPrc | kPortPlc | kPortCec;
// Preserve PP, PIC, LWS=0, etc., while masking out all RW1C bits + PR/WPR.
constexpr uint32_t kPortPreserveMask = (kPortPp | (0x3U << 14) | (0x7U << 25));

inline constexpr uint32_t portscOff(uint8_t port1Based) {
    return kOpBase + 0x400U + 0x10U * uint32_t(port1Based - 1U);
}
static_assert(portscOff(1) == 0x420U && portscOff(2) == 0x430U);

// SC8280XP Linux quirk (dwc3/host.c, xhci-mem.c:2362): high-first write on ERSTBA only.
inline constexpr bool requiresHighFirstWrite(uint32_t off) {
    return off == kRegErstBa0 || off == kRegErstBa0 + 32U || off == kRegErstBa0 + 64U;
}
static_assert(requiresHighFirstWrite(kRegErstBa0) &&
              !requiresHighFirstWrite(kRegCrcr) &&
              !requiresHighFirstWrite(kRegDcbaap) &&
              !requiresHighFirstWrite(kRegErdp0));

// ---------------------------------------------------------------------------
// xHCI 1.10 Data Structures (TRB, ERST, Contexts)
// ---------------------------------------------------------------------------
// External-only handoff, using the same board ID checks as GaokunUsb.cpp.
// Linux xhci.c xhci_reset() requires HCHalted, then HCRST and CNR clear.
// This interface has no arbitrary register-write or RUN capability.
struct PortCheck {
    uint32_t port[2]{};
    uint32_t command=0, status=0, legacy=0;
    bool issued=false;
};
template<class Bus>
const char *handoff(ControllerId id, Bus &bus, bool reset, PortCheck &out) {
    out={};
    const auto &spec=specFor(id);
    if(!spec.allowed || spec.base!=bus.base())return "denied";
    if(!bus.clocked())return "clocks";
    auto read=[&](uint32_t off){return bus.read32(off);};
    auto identity=[&](){
        const auto ctl=read(kDwcGctl);
        return ((ctl>>12)&3)==1 && !(ctl&(1U<<11)) && read(kDwcSnpsId)==kDwcSnps3110 &&
            read(kRegCapLength)==0x01100020 && read(kRegHcsParams1)==0x02000340 &&
            read(kRegHcsParams2)==0x140000f1 && read(kRegHccParams1)==spec.expectedHccParams1 &&
            read(kRegDbOff)==kDbBase && read(kRegRtsOff)==kRtBase && read(kRegPageSize)==1;
    };
    auto stopped=[&]() {
        out.command=read(kRegUsbCmd);
        out.status=read(kRegUsbSts);
        return out.command==0 && (out.status&kStsHch) && !(out.status&kStsFatalMask);
    };
    auto ports=[&]() {
        for(unsigned i=0;i<2;++i)out.port[i]=read(portscOff(uint8_t(i+1)));
        return out.port[0]!=UINT32_MAX && out.port[1]!=UINT32_MAX;
    };
    if(!identity())return "identity";
    if(!stopped())return "active";
    if(!ports())return "unreadable";
    out.legacy=read((spec.expectedHccParams1>>16)*4U);
    if(!reset)return "observed";
    if((out.legacy&0x010100ffU)!=0x01000001U)return "ownership";
    const uint32_t busy=kPortCcs|kPortPed|kPortPr|(1U<<3)|(1U<<31);
    if((out.port[0]|out.port[1])&busy)return "occupied";
    if(!bus.clocked() || !identity() || !stopped() || !ports() ||
       (out.port[0]|out.port[1])&busy || read((spec.expectedHccParams1>>16)*4U)!=out.legacy)
        return "changed";
    bus.resetHalted();
    out.issued=true;
    for(unsigned n=0;n<100;++n) {
        bus.pauseMs();
        if(!bus.clocked())return "lost-clock";
        if(read(kRegUsbCmd)&kCmdHcRst)continue;
        if(read(kRegUsbSts)&kStsCnr)continue;
        if(!stopped() || !ports())return "lost";
        if((read(kRegCrcr)&~1U) || read(kRegCrcr+4) || read(kRegDcbaap) || read(kRegDcbaap+4) ||
           read(kRegErstSz0) || read(kRegErstBa0) || read(kRegErstBa0+4))return "residual";
        return "reset";
    }
    return "timeout";
}

enum class TrbType : uint8_t {
    Normal              = 1,
    SetupStage          = 2,
    DataStage           = 3,
    StatusStage         = 4,
    Link                = 6,
    EnableSlotCmd       = 9,
    DisableSlotCmd      = 10,
    AddressDeviceCmd    = 11,
    ConfigureEndpointCmd= 12,
    EvaluateContextCmd  = 13,
    ResetEndpointCmd    = 14,
    SetTrDeqPtrCmd      = 16,
    NoOpCmd             = 23,
    TransferEvent       = 32,
    CommandCompletion   = 33,
    PortStatusChange    = 34,
};

enum class CompletionCode : uint8_t {
    Invalid             = 0,
    Success             = 1,
    DataBufferError     = 2,
    BabbleDetected      = 3,
    UsbTransactionError = 4,
    TrbError            = 5,
    StallError          = 6,
    ShortPacket         = 13,
    SlotNotEnabled      = 11,
    NoSlotsAvailable    = 9,
};

enum class PortSpeed : uint8_t {
    Unknown     = 0,
    FullSpeed   = 1, // 12 Mbps
    LowSpeed    = 2, // 1.5 Mbps
    HighSpeed   = 3, // 480 Mbps
    SuperSpeed  = 4, // 5 Gbps
    SuperSpeedP = 5, // 10 Gbps
};

inline constexpr uint16_t defaultEp0Mps(PortSpeed spd) {
    switch (spd) {
    case PortSpeed::LowSpeed:    return 8U;
    case PortSpeed::FullSpeed:   return 8U;   // Upgraded after reading bMaxPacketSize0
    case PortSpeed::HighSpeed:   return 64U;
    case PortSpeed::SuperSpeed:
    case PortSpeed::SuperSpeedP: return 512U;
    default:                     return 8U;
    }
}

enum class EndpointType : uint8_t {
    IsochOut     = 1,
    BulkOut      = 2,
    InterruptOut = 3,
    Control      = 4,
    IsochIn      = 5,
    BulkIn       = 6,
    InterruptIn  = 7,
};

// gaokun3-dev/linux fc0dc32e1664, drivers/usb/host/xhci-caps.h
// HCS_MAX_SCRATCHPAD and xhci-mem.c xhci_get_endpoint_interval (interrupt).
constexpr unsigned scratchCount(uint32_t hcs2) {
    return (((hcs2 >> 21) & 31U) << 5) | (hcs2 >> 27);
}
constexpr unsigned interruptExponent(PortSpeed speed, uint8_t bInterval) {
    if (!bInterval) return 0;
    if (speed == PortSpeed::LowSpeed || speed == PortSpeed::FullSpeed)
        return 31U - unsigned(__builtin_clz(unsigned(bInterval) * 8U));
    return bInterval > 16U ? 15U : bInterval - 1U;
}

struct alignas(16) Trb {
    uint64_t param;
    uint32_t status;
    uint32_t control;

    TrbType type() const { return static_cast<TrbType>((control >> 10) & 0x3fU); }
    bool cycle() const { return (control & 1U) != 0U; }
    CompletionCode cc() const { return static_cast<CompletionCode>((status >> 24) & 0xffU); }
    uint32_t residualLen() const { return status & 0x00ffffffU; }
    uint8_t slotId() const { return uint8_t((control >> 24) & 0xffU); }
    uint8_t epId() const { return uint8_t((control >> 16) & 0x1fU); }
};
static_assert(sizeof(Trb) == 16);

struct alignas(16) ErstEntry {
    uint64_t baseAddr;
    uint32_t size;
    uint32_t reserved;
};
static_assert(sizeof(ErstEntry) == 16);

struct alignas(32) InputControlContext {
    uint32_t dropFlags;
    uint32_t addFlags;
    uint32_t rsvd[6];
};
static_assert(sizeof(InputControlContext) == 32);

struct alignas(32) SlotContext {
    uint32_t dw0; // Route String[19:0], Speed[23:20], Context Entries[31:27]
    uint32_t dw1; // Root Hub Port Number[23:16]
    uint32_t dw2; // Interrupter Target[31:22]
    uint32_t dw3; // USB Device Address[7:0], Slot State[31:27]
    uint32_t rsvd[4];
};
static_assert(sizeof(SlotContext) == 32);

struct alignas(32) EndpointContext {
    uint32_t dw0; // EP State[2:0], Interval[23:16]
    uint32_t dw1; // CErr[2:1], EP Type[5:3], Max Burst[15:8], Max Packet Size[31:16]
    uint64_t trDequeuePtr; // bit 0 = DCS
    uint32_t dw4; // Average TRB Length[15:0], Max ESIT Payload Lo[31:16]
    uint32_t rsvd[3];
};
static_assert(sizeof(EndpointContext) == 32);

struct __attribute__((packed)) SetupPacket {
    uint8_t  bmRequestType;
    uint8_t  bRequest;
    uint16_t wValue;
    uint16_t wIndex;
    uint16_t wLength;

    uint64_t toTrbParam() const {
        uint64_t v = 0;
        memcpy(&v, this, sizeof(v));
        return v;
    }
};
static_assert(sizeof(SetupPacket) == 8);

struct __attribute__((packed)) UsbDeviceDescriptor {
    uint8_t  bLength;
    uint8_t  bDescriptorType;
    uint16_t bcdUSB;
    uint8_t  bDeviceClass;
    uint8_t  bDeviceSubClass;
    uint8_t  bDeviceProtocol;
    uint8_t  bMaxPacketSize0;
    uint16_t idVendor;
    uint16_t idProduct;
    uint16_t bcdDevice;
    uint8_t  iManufacturer;
    uint8_t  iProduct;
    uint8_t  iSerialNumber;
    uint8_t  bNumConfigurations;
};
static_assert(sizeof(UsbDeviceDescriptor) == 18);

// ---------------------------------------------------------------------------
// Ring Engines (Producer Command/Transfer Ring & Consumer Event Ring)
// ---------------------------------------------------------------------------
struct ProducerRing {
    Trb *trbs = nullptr;
    uint64_t dmaBase = 0;
    uint32_t capacity = 0; // Total TRB slots including final Link TRB
    uint32_t enqueueIdx = 0;
    bool pcs = true;

    bool init(Trb *cpu, uint64_t dma, uint32_t numTrbs) {
        if (!cpu || !dma || (dma & 0x3fULL) || numTrbs < 4U) return false;
        trbs = cpu;
        dmaBase = dma;
        capacity = numTrbs;
        enqueueIdx = 0U;
        pcs = true;
        memset(trbs, 0, sizeof(Trb) * numTrbs);
        // Pre-populate Link TRB at capacity - 1 (Toggle Cycle = 1).
        Trb &link = trbs[capacity - 1U];
        link.param = dmaBase;
        link.status = 0U;
        link.control = (uint32_t(TrbType::Link) << 10) | (1U << 1); // TC=1, C=0 initially
        return true;
    }

    uint64_t enqueue(uint64_t param, uint32_t status, uint32_t controlNoCycle) {
        if (!trbs || capacity < 4U) return 0ULL;
        const uint32_t idx = enqueueIdx;
        const uint64_t trbDma = dmaBase + uint64_t(idx) * sizeof(Trb);
        Trb &t = trbs[idx];
        t.param = param;
        t.status = status;
        // Write control word with current Producer Cycle State (PCS) last.
        t.control = (controlNoCycle & ~1U) | (pcs ? 1U : 0U);

        ++enqueueIdx;
        if (enqueueIdx == capacity - 1U) {
            // Flip Link TRB cycle bit to match current PCS, then wrap & invert PCS.
            Trb &link = trbs[capacity - 1U];
            link.param = dmaBase;
            link.status = 0U;
            link.control = (uint32_t(TrbType::Link) << 10) | (1U << 1) | (pcs ? 1U : 0U);
            enqueueIdx = 0U;
            pcs = !pcs;
        }
        return trbDma;
    }

    uint64_t currentDequeueDma() const {
        return dmaBase + uint64_t(enqueueIdx) * sizeof(Trb);
    }
};

struct EventRing {
    Trb *trbs = nullptr;
    uint64_t trbsDma = 0;
    ErstEntry *erst = nullptr;
    uint64_t erstDma = 0;
    uint32_t capacity = 0;
    uint32_t dequeueIdx = 0;
    bool ccs = true;

    bool init(Trb *evCpu, uint64_t evDma, ErstEntry *erstCpu, uint64_t eDma, uint32_t numTrbs) {
        if (!evCpu || !evDma || (evDma & 0x3fULL) || !erstCpu || !eDma || (eDma & 0x3fULL) ||
            numTrbs < 16U) {
            return false;
        }
        trbs = evCpu;
        trbsDma = evDma;
        erst = erstCpu;
        erstDma = eDma;
        capacity = numTrbs;
        dequeueIdx = 0U;
        ccs = true;
        memset(trbs, 0, sizeof(Trb) * numTrbs);
        memset(erst, 0, sizeof(ErstEntry));
        erst[0].baseAddr = trbsDma;
        erst[0].size = capacity;
        erst[0].reserved = 0U;
        return true;
    }

    bool peek(Trb &out) const {
        if (!trbs || capacity == 0U) return false;
        const Trb &t = trbs[dequeueIdx];
        if (t.cycle() != ccs) return false;
        out = t;
        return true;
    }

    bool dequeue(Trb &out) {
        if (!peek(out)) return false;
        ++dequeueIdx;
        if (dequeueIdx == capacity) {
            dequeueIdx = 0U;
            ccs = !ccs;
        }
        return true;
    }

    uint64_t erdpValue(bool clearEhb = true) const {
        const uint64_t ptr = trbsDma + uint64_t(dequeueIdx) * sizeof(Trb);
        return clearEhb ? (ptr | kErdpEhb) : ptr;
    }
};

// ---------------------------------------------------------------------------
// Caller-Provided DMA Arena (Zero Dynamic Allocation)
// ---------------------------------------------------------------------------
struct DmaArena {
    uint64_t *dcbaaCpu = nullptr;
    uint64_t  dcbaaDma = 0;
    uint32_t  maxSlots = 0; // <= 32

    Trb      *cmdRingCpu = nullptr;
    uint64_t  cmdRingDma = 0;
    uint32_t  cmdRingTrbs = 0;

    Trb      *evRingCpu = nullptr;
    uint64_t  evRingDma = 0;
    uint32_t  evRingTrbs = 0;

    ErstEntry *erstCpu = nullptr;
    uint64_t   erstDma = 0;

    // Input context scratchpad (aligned to 64B, >= 33 * 64 = 2112 B)
    uint8_t  *inputCtxCpu = nullptr;
    uint64_t  inputCtxDma = 0;
    uint32_t  inputCtxBytes = 0;
    // Same geometry as GaokunMpCheck::ProbePage. Only the external
    // controller fixture uses this API. Never borrow MP's pages.
    uint64_t *scratchArrayCpu = nullptr;
    uint64_t scratchArrayDma = 0;
    uint64_t scratchPageDma[2]{};
};

// ---------------------------------------------------------------------------
// Status Codes & Host Controller Core
// ---------------------------------------------------------------------------
enum class Status : int {
    Ok = 0,
    Pending = 1,
    PausedController = -1,
    InvalidArg = -2,
    BadHardware = -3,
    ResetTimeout = -4,
    PortNotConnected = -5,
    PortResetTimeout = -6,
    CommandTimeout = -7,
    CommandFailed = -8,
    TransferTimeout = -9,
    TransferStalled = -10,
    TransferFailed = -11,
    FatalControllerError = -12,
};

struct CommandResult {
    Status status = Status::CommandTimeout;
    CompletionCode cc = CompletionCode::Invalid;
    uint8_t slotId = 0;
};

struct TransferResult {
    Status status = Status::TransferTimeout;
    CompletionCode cc = CompletionCode::Invalid;
    uint32_t residualBytes = 0;
};

template <typename MmioBus>
class HostController {
public:
    static constexpr uint32_t kMaxSupportedSlots = 32U;
    static constexpr uint32_t kMaxDci = 31U; // DCI 1..31

    explicit HostController(MmioBus &bus) : bus_(bus) {}

    Status init(ControllerId id, const DmaArena &arena) {
        if (running_) return Status::InvalidArg;
        spec_ = &specFor(id);
        if (!spec_->allowed) return Status::PausedController;
        if (!arena.dcbaaCpu || !arena.dcbaaDma || (arena.dcbaaDma & 0x3fULL) ||
            arena.maxSlots == 0U || arena.maxSlots > kMaxSupportedSlots ||
            !arena.inputCtxCpu || !arena.inputCtxDma || (arena.inputCtxDma & 0x3fULL) ||
            arena.inputCtxBytes < 33U * 64U) {
            return Status::InvalidArg;
        }
        if (!cmdRing_.init(arena.cmdRingCpu, arena.cmdRingDma, arena.cmdRingTrbs) ||
            !evRing_.init(arena.evRingCpu, arena.evRingDma, arena.erstCpu, arena.erstDma,
                          arena.evRingTrbs)) {
            return Status::InvalidArg;
        }
        arena_ = arena;

        // Verify DWC3 + xHCI identity before writing any register.
        const uint32_t snps = bus_.read32(kDwcSnpsId);
        const uint32_t gctl = bus_.read32(kDwcGctl);
        const uint32_t cap  = bus_.read32(kRegCapLength);
        const uint32_t hcs1 = bus_.read32(kRegHcsParams1);
        const unsigned pads = scratchCount(bus_.read32(kRegHcsParams2));
        const uint32_t hcc1 = bus_.read32(kRegHccParams1);
        if (snps != kDwcSnps3110 || ((gctl >> 12) & 3U) != 1U ||
            cap != (0x01100000U | kOpBase) || ((hcs1 >> 24) & 0xffU) != spec_->maxPorts ||
            bus_.read32(kRegDbOff) != kDbBase || bus_.read32(kRegRtsOff) != kRtBase ||
            !(bus_.read32(kRegPageSize) & 1U) || pads > 2U) {
            return Status::BadHardware;
        }
        if (pads && (!arena.scratchArrayCpu || !arena.scratchArrayDma ||
                     ((uintptr_t(arena.scratchArrayCpu) | arena.scratchArrayDma) & 63U)))
            return Status::InvalidArg;
        for (unsigned i = 0; i < pads; ++i) {
            const uint64_t page = arena.scratchPageDma[i];
            if (!page || (page & 4095U) || (i && page == arena.scratchPageDma[0]) ||
                (arena.scratchArrayDma & ~4095ULL) == page) return Status::InvalidArg;
        }
        csz64_ = (hcc1 & (1U << 2)) != 0U;
        hwMaxSlots_ = uint8_t(hcs1 & 0xffU);
        if (hwMaxSlots_ == 0U) return Status::BadHardware;
        activeMaxSlots_ = arena.maxSlots < hwMaxSlots_ ? arena.maxSlots : hwMaxSlots_;

        // 1. Stop controller and wait for HCH=1.
        uint32_t cmd = bus_.read32(kRegUsbCmd);
        if ((cmd & kCmdRunStop) != 0U) {
            bus_.write32(kRegUsbCmd, cmd & ~kCmdRunStop);
            if (!waitStatusBit(kStsHch, kStsHch, 2000U)) return Status::ResetTimeout;
        }

        // 2. Host Controller Reset (HCRST) and wait for HCRST=0 and CNR=0.
        bus_.write32(kRegUsbCmd, kCmdHcRst);
        for (unsigned i = 0; i < 2000U; ++i) {
            if ((bus_.read32(kRegUsbCmd) & kCmdHcRst) == 0U &&
                (bus_.read32(kRegUsbSts) & kStsCnr) == 0U) {
                break;
            }
            bus_.delayUs(50U);
        }
        if ((bus_.read32(kRegUsbCmd) & kCmdHcRst) != 0U ||
            (bus_.read32(kRegUsbSts) & kStsCnr) != 0U) {
            return Status::ResetTimeout;
        }

        // 3. Zero DCBAA & program CONFIG, DCBAAP, CRCR, Interrupter 0.
        memset(arena_.dcbaaCpu, 0, sizeof(uint64_t) * (activeMaxSlots_ + 1U));
        memset(epRings_, 0, sizeof(epRings_));
        memset(slots_, 0, sizeof(slots_));
        pending_ = {};
        if (pads) {
            for (unsigned i=0; i<pads; ++i) arena_.scratchArrayCpu[i]=arena_.scratchPageDma[i];
            arena_.dcbaaCpu[0]=arena_.scratchArrayDma;
        }
        bus_.write32(kRegConfig, activeMaxSlots_);
        write64(kRegDcbaap, arena_.dcbaaDma);
        write64(kRegCrcr, cmdRing_.dmaBase | 1ULL); // RCS=1

        bus_.write32(kRegErstSz0, 1U);
        // SC8280XP quirk: write ERSTBA high 32 bits before low 32 bits!
        write64(kRegErstBa0, evRing_.erstDma);
        write64(kRegErdp0, evRing_.erdpValue(false));
        bus_.write32(kRegImod0, 0U);
        bus_.write32(kRegIman0, kImanIp);

        // This polled model owns no interrupt source.
        bus_.write32(kRegUsbCmd, kCmdRunStop);
        if (!waitStatusBit(kStsHch, 0U, 2000U)) return Status::ResetTimeout;
        if ((bus_.read32(kRegUsbSts) & kStsFatalMask) != 0U) {
            return Status::FatalControllerError;
        }

        running_ = true;
        return Status::Ok;
    }

    void stop() {
        if (!running_) return;
        uint32_t cmd = bus_.read32(kRegUsbCmd);
        bus_.write32(kRegUsbCmd, cmd & ~(kCmdRunStop | kCmdInte));
        (void)waitStatusBit(kStsHch, kStsHch, 1000U);
        running_ = false;
    }

    // Safe PORTSC RW1C acknowledgement — NEVER clears PED!
    void ackPortChanges(uint8_t port1Based, uint32_t changeBits) {
        if (!spec_ || port1Based == 0U || port1Based > spec_->maxPorts) return;
        const uint32_t off = portscOff(port1Based);
        const uint32_t cur = bus_.read32(off);
        const uint32_t safeWrite = (cur & kPortPreserveMask) | (changeBits & (kPortRw1cMask & ~kPortPed));
        bus_.write32(off, safeWrite);
    }

    Status resetPort(uint8_t port1Based, PortSpeed &outSpeed) {
        outSpeed = PortSpeed::Unknown;
        if (!running_ || !spec_ || port1Based == 0U || port1Based > spec_->maxPorts) {
            return Status::InvalidArg;
        }
        const uint32_t off = portscOff(port1Based);
        uint32_t ps = bus_.read32(off);
        if ((ps & kPortCcs) == 0U) return Status::PortNotConnected;

        // USB 3.0 SuperSpeed links may already be trained and enabled (PED=1) on connect;
        // avoid forcing a redundant Port Reset when already enabled at SS/SS+.
        const auto curSpd = static_cast<PortSpeed>((ps & kPortSpeedMask) >> kPortSpeedShift);
        if ((ps & kPortPed) != 0U &&
            (curSpd == PortSpeed::SuperSpeed || curSpd == PortSpeed::SuperSpeedP)) {
            ackPortChanges(port1Based, kPortCsc | kPortPrc);
            outSpeed = curSpd;
            return Status::Ok;
        }

        // Clear any pending CSC/PRC safely before issuing Port Reset.
        ackPortChanges(port1Based, kPortCsc | kPortPrc);
        ps = bus_.read32(off);
        bus_.write32(off, (ps & kPortPreserveMask) | kPortPr);

        for (unsigned i = 0; i < 2000U; ++i) {
            ps = bus_.read32(off);
            if ((ps & kPortPr) == 0U && (ps & kPortPrc) != 0U) {
                ackPortChanges(port1Based, kPortPrc | kPortCsc);
                ps = bus_.read32(off);
                if ((ps & kPortPed) == 0U) return Status::PortResetTimeout;
                outSpeed = static_cast<PortSpeed>((ps & kPortSpeedMask) >> kPortSpeedShift);
                return Status::Ok;
            }
            bus_.delayUs(100U);
        }
        return Status::PortResetTimeout;
    }

    // U2 Command -> Event Ring DMA liveness self-check before touching root ports.
    CommandResult noOp() {
        return submitCommandAndWait(0ULL, 0U, uint32_t(TrbType::NoOpCmd) << 10);
    }

    // Upgrades EP0 maxPacketSize (e.g., Full-Speed 8 -> 16/32/64 B after reading
    // the first 8 bytes of the Device Descriptor) via Evaluate Context Command.
    CommandResult evaluateEp0Mps(uint8_t slotId, uint16_t maxPacketSize) {
        if (slotId == 0U || slotId > activeMaxSlots_ || !running_ || pending_.trb ||
            !epRings_[slotId][1] ||
            (maxPacketSize != 8U && maxPacketSize != 16U && maxPacketSize != 32U &&
             maxPacketSize != 64U && maxPacketSize != 512U)) {
            return {Status::InvalidArg, CompletionCode::Invalid, 0};
        }
        const size_t stride = contextStride();
        memset(arena_.inputCtxCpu, 0, stride * 3U);
        auto *icc = reinterpret_cast<InputControlContext *>(arena_.inputCtxCpu);
        auto *ep0 = reinterpret_cast<EndpointContext *>(arena_.inputCtxCpu + stride * 2U);

        icc->dropFlags = 0U;
        icc->addFlags  = (1U << 1); // EP0 (DCI 1) only
        ep0->dw1 = uint32_t(maxPacketSize) << 16;

        const uint32_t ctrl = (uint32_t(TrbType::EvaluateContextCmd) << 10) |
                              (uint32_t(slotId) << 24);
        return submitCommandAndWait(arena_.inputCtxDma, 0U, ctrl);
    }

    CommandResult enableSlot() {
        return submitCommandAndWait(0ULL, 0U, uint32_t(TrbType::EnableSlotCmd) << 10);
    }

    CommandResult disableSlot(uint8_t slotId) {
        if (slotId == 0U || slotId > activeMaxSlots_) return {Status::InvalidArg, CompletionCode::Invalid, 0};
        const auto res = submitCommandAndWait(
            0ULL, 0U, (uint32_t(TrbType::DisableSlotCmd) << 10) | (uint32_t(slotId) << 24));
        if (res.status == Status::Ok) {
            arena_.dcbaaCpu[slotId] = 0ULL;
            slots_[slotId] = {};
            memset(epRings_[slotId], 0, sizeof(epRings_[slotId]));
        }
        return res;
    }

    CommandResult addressDevice(uint8_t slotId, uint8_t rootPort1Based, PortSpeed speed,
                                uint64_t devCtxDma, ProducerRing *ep0Ring, bool bsr = false) {
        if (slotId == 0U || slotId > activeMaxSlots_ || !devCtxDma || (devCtxDma & 0x3fULL) ||
            !running_ || pending_.trb || !rootPort1Based || rootPort1Based > spec_->maxPorts ||
            speed < PortSpeed::FullSpeed || speed > PortSpeed::SuperSpeedP ||
            !ep0Ring || !ep0Ring->trbs) {
            return {Status::InvalidArg, CompletionCode::Invalid, 0};
        }
        arena_.dcbaaCpu[slotId] = devCtxDma;

        const size_t stride = contextStride();
        memset(arena_.inputCtxCpu, 0, stride * 3U);
        auto *icc = reinterpret_cast<InputControlContext *>(arena_.inputCtxCpu);
        auto *sc  = reinterpret_cast<SlotContext *>(arena_.inputCtxCpu + stride);
        auto *ep0 = reinterpret_cast<EndpointContext *>(arena_.inputCtxCpu + stride * 2U);

        icc->dropFlags = 0U;
        icc->addFlags  = (1U << 0) | (1U << 1); // Slot + EP0 (DCI 1)

        sc->dw0 = (1U << 27) | (uint32_t(speed) << 20); // Context Entries = 1
        sc->dw1 = uint32_t(rootPort1Based) << 16;
        sc->dw2 = 0U; // Interrupter 0
        sc->dw3 = 0U;

        const uint16_t mps = defaultEp0Mps(speed);
        ep0->dw0 = 0U;
        ep0->dw1 = (3U << 1) | (uint32_t(EndpointType::Control) << 3) | (uint32_t(mps) << 16);
        ep0->trDequeuePtr = ep0Ring->dmaBase | 1ULL; // DCS=1
        ep0->dw4 = 8U; // Average TRB length for Control

        const uint32_t ctrl = (uint32_t(TrbType::AddressDeviceCmd) << 10) |
                              (bsr ? (1U << 9) : 0U) |
                              (uint32_t(slotId) << 24);
        auto result = submitCommandAndWait(arena_.inputCtxDma, 0U, ctrl);
        if (result.status == Status::Ok) {
            slots_[slotId] = *sc;
            epRings_[slotId][1] = ep0Ring;
        }
        return result;
    }

    CommandResult configureEndpoint(uint8_t slotId, uint8_t dci, EndpointType epType,
                                    uint16_t maxPacketSize, uint8_t interval,
                                    ProducerRing *epRing, uint8_t maxBurst = 0U) {
        if (slotId == 0U || slotId > activeMaxSlots_ || dci < 2U || dci > kMaxDci ||
            !running_ || pending_.trb || !epRings_[slotId][1] || !epRing || !epRing->trbs ||
            maxPacketSize == 0U || maxPacketSize > 1024U || maxBurst > 15U) {
            return {Status::InvalidArg, CompletionCode::Invalid, 0};
        }
        const bool interrupt = epType==EndpointType::InterruptIn || epType==EndpointType::InterruptOut;
        const auto speed = PortSpeed((slots_[slotId].dw0 >> 20) & 15U);
        if (interrupt && (!interval || (speed==PortSpeed::LowSpeed && maxPacketSize>8U) ||
                          (speed==PortSpeed::FullSpeed && maxPacketSize>64U)))
            return {Status::InvalidArg, CompletionCode::Invalid, 0};

        const size_t stride = contextStride();
        memset(arena_.inputCtxCpu, 0, stride * (dci + 2U));
        auto *icc = reinterpret_cast<InputControlContext *>(arena_.inputCtxCpu);
        auto *sc  = reinterpret_cast<SlotContext *>(arena_.inputCtxCpu + stride);
        auto *ep  = reinterpret_cast<EndpointContext *>(arena_.inputCtxCpu + stride * (dci + 1U));

        icc->dropFlags = 0U;
        icc->addFlags  = (1U << 0) | (1U << dci);
        // This direct-root-port model has no hubs. Preserve the successfully
        // addressed slot and never truncate a previously configured endpoint.
        *sc = slots_[slotId];
        if ((sc->dw0 >> 27) < dci)
            sc->dw0 = (sc->dw0 & 0x07ffffffU) | (uint32_t(dci) << 27);

        ep->dw0 = (interrupt ? interruptExponent(speed,interval) : uint32_t(interval)) << 16;
        ep->dw1 = (3U << 1) | (uint32_t(epType) << 3) |
                  (uint32_t(maxBurst) << 8) | (uint32_t(maxPacketSize) << 16);
        ep->trDequeuePtr = epRing->dmaBase | 1ULL;
        const uint32_t esit = interrupt ? maxPacketSize * (1U + maxBurst) : 0U;
        ep->dw4 = (esit << 16) | maxPacketSize;

        const uint32_t ctrl = (uint32_t(TrbType::ConfigureEndpointCmd) << 10) |
                              (uint32_t(slotId) << 24);
        auto result = submitCommandAndWait(arena_.inputCtxDma, 0U, ctrl);
        if (result.status == Status::Ok) {
            slots_[slotId] = *sc;
            epRings_[slotId][dci] = epRing;
        }
        return result;
    }

    CommandResult resetEndpoint(uint8_t slotId, uint8_t dci) {
        if (slotId == 0U || slotId > activeMaxSlots_ || dci == 0U || dci > kMaxDci) {
            return {Status::InvalidArg, CompletionCode::Invalid, 0};
        }
        const uint32_t ctrl = (uint32_t(TrbType::ResetEndpointCmd) << 10) |
                              (uint32_t(dci) << 16) | (uint32_t(slotId) << 24);
        return submitCommandAndWait(0ULL, 0U, ctrl);
    }

    CommandResult setTrDequeuePointer(uint8_t slotId, uint8_t dci, uint64_t newDeqDma, bool dcs) {
        if (slotId == 0U || slotId > activeMaxSlots_ || dci == 0U || dci > kMaxDci ||
            (newDeqDma & 0xfULL)) {
            return {Status::InvalidArg, CompletionCode::Invalid, 0};
        }
        const uint32_t ctrl = (uint32_t(TrbType::SetTrDeqPtrCmd) << 10) |
                              (uint32_t(dci) << 16) | (uint32_t(slotId) << 24);
        return submitCommandAndWait(newDeqDma | (dcs ? 1ULL : 0ULL), 0U, ctrl);
    }

    TransferResult controlTransfer(uint8_t slotId, const SetupPacket &setup,
                                   uint64_t dataDma, uint16_t dataLen, bool dirIn) {
        if (!running_ || pending_.trb || slotId == 0U || slotId > activeMaxSlots_ ||
            !epRings_[slotId][1] || dataLen != setup.wLength ||
            (dataLen && (!dataDma || (dataDma & 0xffffU) + dataLen > 65536U))) {
            return {Status::InvalidArg, CompletionCode::Invalid, dataLen};
        }
        ProducerRing &ring = *epRings_[slotId][1];

        // TRT: 0=No Data, 2=OUT Data, 3=IN Data
        const uint32_t trt = (dataLen == 0U) ? 0U : (dirIn ? 3U : 2U);
        // Setup Stage TRB (IDT=1, len=8)
        ring.enqueue(setup.toTrbParam(), 8U,
                     (uint32_t(TrbType::SetupStage) << 10) | (1U << 6) | (trt << 16));

        if (dataLen > 0U) {
            ring.enqueue(dataDma, dataLen,
                         (uint32_t(TrbType::DataStage) << 10) | (dirIn ? (1U << 16) : 0U));
        }

        // Status Stage TRB: DIR opposite of Data stage (or IN if no data), IOC=1.
        const bool statusIn = (dataLen == 0U) ? true : !dirIn;
        const uint64_t statusTrbDma = ring.enqueue(
            0ULL, 0U,
            (uint32_t(TrbType::StatusStage) << 10) | (1U << 5) | (statusIn ? (1U << 16) : 0U));

        ringDoorbell(slotId, 1U);
        return waitTransferEvent(slotId, 1U, statusTrbDma);
    }

    TransferResult normalTransfer(uint8_t slotId, uint8_t dci, uint64_t bufDma, uint32_t len) {
        if (!validTransfer(slotId,dci,bufDma,len) || pending_.trb) {
            return {Status::InvalidArg, CompletionCode::Invalid, len};
        }
        ProducerRing &ring = *epRings_[slotId][dci];
        const uint64_t trbDma = ring.enqueue(
            bufDma, len & 0x1ffffU, (uint32_t(TrbType::Normal) << 10) | (1U << 5)); // IOC=1
        ringDoorbell(slotId, dci);
        return waitTransferEvent(slotId, dci, trbDma);
    }

    // One outstanding report. Keep the buffer owned until the matching event
    // or a confirmed controller halt. No synchronous TD or command may drain
    // its completion while a keyboard is idle.
    TransferResult pollInterruptIn(uint8_t slot, uint8_t dci, uint64_t dma, uint32_t len) {
        if (!validTransfer(slot,dci,dma,len) || !(dci & 1U))
            return {Status::InvalidArg, CompletionCode::Invalid, len};
        if (fatal()) return {Status::FatalControllerError, CompletionCode::Invalid, len};
        if (!pending_.trb) {
            const auto trb = epRings_[slot][dci]->enqueue(
                dma, len, (uint32_t(TrbType::Normal)<<10) | (1U<<5) | (1U<<2)); // IOC, ISP
            pending_ = {trb, dma, len, slot, dci};
            ringDoorbell(slot, dci);
        } else if (pending_.slot!=slot || pending_.dci!=dci || pending_.dma!=dma || pending_.len!=len)
            return {Status::InvalidArg, CompletionCode::Invalid, len};
        Trb ev{};
        if (!pollEvent(ev) || ev.type()!=TrbType::TransferEvent ||
            ev.slotId()!=slot || ev.epId()!=dci || ev.param!=pending_.trb)
            return {Status::Pending, CompletionCode::Invalid, len};
        pending_ = {};
        if (ev.residualLen()>len) return {Status::TransferFailed, ev.cc(), len};
        return transferResult(ev);
    }

    bool pollEvent(Trb &out) {
        if (!evRing_.dequeue(out)) return false;
        write64(kRegErdp0, evRing_.erdpValue(true));
        bus_.write32(kRegIman0, kImanIp);
        return true;
    }

    bool isRunning() const { return running_; }
    bool isCsz64() const { return csz64_; }
    uint8_t maxSlots() const { return activeMaxSlots_; }
    size_t contextStride() const { return csz64_ ? 64U : 32U; }

private:
    struct Pending {
        uint64_t trb, dma;
        uint32_t len;
        uint8_t slot, dci;
    } pending_{};
    bool validTransfer(uint8_t slot, uint8_t dci, uint64_t dma, uint32_t len) const {
        return running_ && slot && slot<=activeMaxSlots_ && dci>=2U && dci<=kMaxDci &&
               epRings_[slot][dci] && dma && len && (dma & 0xffffU)+len<=65536U;
    }
    bool fatal() const {
        return (bus_.read32(kRegUsbSts) & (kStsFatalMask | kStsHch)) != 0U;
    }
    static TransferResult transferResult(const Trb &ev) {
        const auto cc = ev.cc();
        Status st = Status::TransferFailed;
        if (cc == CompletionCode::Success || cc == CompletionCode::ShortPacket) st = Status::Ok;
        else if (cc == CompletionCode::StallError) st = Status::TransferStalled;
        return {st, cc, ev.residualLen()};
    }
    void write64(uint32_t off, uint64_t val) {
        const uint32_t lo = uint32_t(val & 0xffffffffULL);
        const uint32_t hi = uint32_t(val >> 32);
        if (requiresHighFirstWrite(off)) {
            bus_.write32(off + 4U, hi);
            bus_.write32(off, lo);
        } else {
            bus_.write32(off, lo);
            bus_.write32(off + 4U, hi);
        }
    }

    void ringDoorbell(uint8_t slotId, uint8_t target) {
        bus_.write32(kDbBase + 4U * uint32_t(slotId), uint32_t(target));
    }

    bool waitStatusBit(uint32_t mask, uint32_t expected, unsigned maxIters) {
        for (unsigned i = 0; i < maxIters; ++i) {
            if ((bus_.read32(kRegUsbSts) & mask) == expected) return true;
            bus_.delayUs(50U);
        }
        return (bus_.read32(kRegUsbSts) & mask) == expected;
    }

    CommandResult submitCommandAndWait(uint64_t param, uint32_t status, uint32_t controlNoCycle) {
        if (!running_ || pending_.trb) return {Status::InvalidArg, CompletionCode::Invalid, 0};
        if (fatal()) return {Status::FatalControllerError, CompletionCode::Invalid, 0};
        const uint64_t cmdDma = cmdRing_.enqueue(param, status, controlNoCycle);
        ringDoorbell(0U, 0U);
        for (unsigned i = 0; i < 4000U; ++i) {
            if (fatal()) return {Status::FatalControllerError, CompletionCode::Invalid, 0};
            Trb ev{};
            if (pollEvent(ev)) {
                if (ev.type() == TrbType::CommandCompletion && ev.param == cmdDma) {
                    const auto cc = ev.cc();
                    return {cc == CompletionCode::Success ? Status::Ok : Status::CommandFailed,
                            cc, ev.slotId()};
                }
                // Drain unrelated port status change events cleanly without losing them.
            } else {
                bus_.delayUs(25U);
            }
        }
        return {Status::CommandTimeout, CompletionCode::Invalid, 0};
    }

    TransferResult waitTransferEvent(uint8_t slotId, uint8_t dci, uint64_t expectedTrbDma) {
        for (unsigned i = 0; i < 4000U; ++i) {
            if (fatal()) return {Status::FatalControllerError, CompletionCode::Invalid, 0};
            Trb ev{};
            if (pollEvent(ev)) {
                if (ev.type() == TrbType::TransferEvent &&
                    ev.slotId() == slotId && ev.epId() == dci &&
                    (ev.param == expectedTrbDma || ev.cc() == CompletionCode::StallError)) {
                    return transferResult(ev);
                }
            } else {
                bus_.delayUs(25U);
            }
        }
        return {Status::TransferTimeout, CompletionCode::Invalid, 0};
    }

    MmioBus &bus_;
    const ControllerSpec *spec_ = nullptr;
    DmaArena arena_{};
    SlotContext slots_[kMaxSupportedSlots+1U]{};
    ProducerRing cmdRing_{};
    EventRing evRing_{};
    ProducerRing *epRings_[kMaxSupportedSlots + 1U][kMaxDci + 1U]{};
    bool running_ = false;
    bool csz64_ = false;
    uint8_t hwMaxSlots_ = 0U;
    uint8_t activeMaxSlots_ = 0U;
};

} // namespace gaokun::xhci
