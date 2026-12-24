// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace gaokun::wifi::mhi {

// Track W3b: WCN6855 MHI Context Arrays, Command/Event/Transfer Rings, and
// strict 32-bit IOVA arena allocator bounded to the W2 PCIe SMMUv3 SID 0x60100 window.
//
// Grounded in .local/refs/WCN6855-macOS/wifi/qwz/if_qwz_pci.c (lines 186-298, 2376-2400).
// Pure C++17 header, zero dynamic allocation, zero STL, safe in XNU kernel and host tests.

// MHI Event Ring types.
constexpr uint32_t kMhiErTypeInvalid = 0U;
constexpr uint32_t kMhiErTypeValid = 1U;

// MHI Channel states.
constexpr uint32_t kMhiChStateDisabled = 0U;
constexpr uint32_t kMhiChStateEnabled = 1U;
constexpr uint32_t kMhiChStateRunning = 2U;
constexpr uint32_t kMhiChStateSuspended = 3U;
constexpr uint32_t kMhiChStateStop = 4U;
constexpr uint32_t kMhiChStateError = 5U;

// MHI Channel types (direction + doorbell mode).
constexpr uint32_t kMhiChTypeOutbound = 1U;
constexpr uint32_t kMhiChTypeInbound = 2U;

// WCN6855 QMI / IPCR control channels (used for firmware capability & BDF exchange).
constexpr uint32_t kWcn6855ChanIpcrOut = 20U;
constexpr uint32_t kWcn6855ChanIpcrIn = 21U;

// MHI Command IDs.
constexpr uint32_t kMhiCmdNop = 1U;
constexpr uint32_t kMhiCmdResetChan = 16U;
constexpr uint32_t kMhiCmdStopChan = 17U;
constexpr uint32_t kMhiCmdStartChan = 18U;

// MHI Event Completion Codes.
constexpr uint32_t kMhiEvCcInvalid = 0x0U;
constexpr uint32_t kMhiEvCcSuccess = 0x1U;
constexpr uint32_t kMhiEvCcEot = 0x2U;
constexpr uint32_t kMhiEvCcOverflow = 0x3U;
constexpr uint32_t kMhiEvCcEob = 0x4U;
constexpr uint32_t kMhiEvCcOob = 0x5U;
constexpr uint32_t kMhiEvCcDbMode = 0x6U;
constexpr uint32_t kMhiEvCcUndefinedErr = 0x10U;
constexpr uint32_t kMhiEvCcBadTre = 0x11U;

// MHI Ring Element (TRE) types.
constexpr uint32_t kMhiTreTypeXfer = 2U;
constexpr uint32_t kMhiTreTypeCmdComplete = 33U;
constexpr uint32_t kMhiTreTypeXferEvent = 34U;
constexpr uint32_t kMhiTreTypeStateChange = 32U;
constexpr uint32_t kMhiTreTypeEeChange = 64U;

// MHI Context BAR0 MMIO base-pointer register offsets (for programming CCABAP/ECABAP/CRCBAP).
constexpr uint32_t kRegCcabapLow = 0x58U;
constexpr uint32_t kRegCcabapHigh = 0x5cU;
constexpr uint32_t kRegEcabapLow = 0x60U;
constexpr uint32_t kRegEcabapHigh = 0x64U;
constexpr uint32_t kRegCrcbapLow = 0x68U;
constexpr uint32_t kRegCrcbapHigh = 0x6cU;
constexpr uint32_t kRegCrdbLow = 0x70U;
constexpr uint32_t kRegCrdbHigh = 0x74U;
constexpr uint32_t kRegCtrlBaseLow = 0x80U;
constexpr uint32_t kRegCtrlBaseHigh = 0x84U;
constexpr uint32_t kRegCtrlLimitLow = 0x88U;
constexpr uint32_t kRegCtrlLimitHigh = 0x8cU;
constexpr uint32_t kRegDataBaseLow = 0x98U;
constexpr uint32_t kRegDataBaseHigh = 0x9cU;
constexpr uint32_t kRegDataLimitLow = 0xa0U;
constexpr uint32_t kRegDataLimitHigh = 0xa4U;

struct __attribute__((packed)) MhiEventCtxt {
    uint32_t intmod;
    uint32_t ertype;
    uint32_t msivec;
    uint64_t rbase;
    uint64_t rlen;
    uint64_t rp;
    uint64_t wp;
};

struct __attribute__((packed)) MhiChanCtxt {
    uint32_t chcfg;
    uint32_t chtype;
    uint32_t erindex;
    uint64_t rbase;
    uint64_t rlen;
    uint64_t rp;
    uint64_t wp;
};

struct __attribute__((packed)) MhiCmdCtxt {
    uint32_t reserved0;
    uint32_t reserved1;
    uint32_t reserved2;
    uint64_t rbase;
    uint64_t rlen;
    uint64_t rp;
    uint64_t wp;
};

struct __attribute__((packed)) MhiRingElement {
    uint64_t ptr;
    uint32_t dword[2];
};

static_assert(sizeof(MhiEventCtxt) == 44, "MhiEventCtxt ABI size mismatch");
static_assert(sizeof(MhiChanCtxt) == 44, "MhiChanCtxt ABI size mismatch");
static_assert(sizeof(MhiCmdCtxt) == 44, "MhiCmdCtxt ABI size mismatch");
static_assert(sizeof(MhiRingElement) == 16, "MhiRingElement ABI size mismatch");

// Bump allocator carving aligned sub-regions strictly inside the W2 32-bit IOVA window.
struct IovaArena32 {
    uint64_t base;
    uint64_t limit;
    uint64_t cursor;

    bool init(uint64_t iovaBase, uint64_t iovaLimit) {
        if (iovaBase == 0ULL || iovaBase >= iovaLimit || iovaLimit > 0x100000000ULL) {
            base = limit = cursor = 0ULL;
            return false;
        }
        base = iovaBase;
        limit = iovaLimit;
        cursor = iovaBase;
        return true;
    }

    bool alloc(uint64_t bytes, uint64_t align, uint64_t *outIova) {
        if (!outIova || bytes == 0ULL || align == 0ULL || (align & (align - 1ULL)) != 0ULL) {
            return false;
        }
        if (base == 0ULL || cursor > limit) {
            return false;
        }
        const uint64_t mask = align - 1ULL;
        if (cursor > UINT64_MAX - mask) {
            return false;
        }
        const uint64_t aligned = (cursor + mask) & ~mask;
        if (aligned > limit || bytes > (limit - aligned)) {
            return false;
        }
        *outIova = aligned;
        cursor = aligned + bytes;
        return true;
    }

    bool contains(uint64_t addr, uint64_t bytes) const {
        return base != 0ULL && addr >= base && addr <= limit && bytes <= (limit - addr);
    }

    uint64_t usedBytes() const { return cursor - base; }
    uint64_t freeBytes() const { return limit - cursor; }
};

// TRE builders & parsers matching if_qwz_pci.c bitfields.
inline MhiRingElement makeCmdTre(uint32_t cmdId, uint32_t chanId) {
    MhiRingElement el{};
    el.ptr = 0ULL;
    el.dword[0] = 0U;
    el.dword[1] = ((chanId & 0xFFU) << 24) | ((cmdId & 0xFFU) << 16);
    return el;
}

inline MhiRingElement makeXferTre(uint64_t bufIova, uint16_t len, bool ieot = true, bool chain = false) {
    MhiRingElement el{};
    el.ptr = bufIova;
    el.dword[0] = static_cast<uint32_t>(len);
    uint32_t flags = (kMhiTreTypeXfer << 16);
    if (chain) {
        flags |= (1U << 0);
    }
    if (ieot) {
        flags |= (1U << 9);
    }
    el.dword[1] = flags;
    return el;
}

struct ParsedEventTre {
    uint64_t ptr;
    uint16_t length;
    uint8_t code;
    uint8_t type;
    uint8_t chanId;
};

inline ParsedEventTre parseEventTre(const MhiRingElement &el) {
    ParsedEventTre ev{};
    ev.ptr = el.ptr;
    ev.length = static_cast<uint16_t>(el.dword[0] & 0xFFFFU);
    ev.code = static_cast<uint8_t>((el.dword[0] >> 24) & 0xFFU);
    ev.type = static_cast<uint8_t>((el.dword[1] >> 16) & 0xFFU);
    ev.chanId = static_cast<uint8_t>((el.dword[1] >> 24) & 0xFFU);
    return ev;
}

// Generic lock-step MHI ring tracker (works for Command, Transfer, and Event rings).
struct MhiRing {
    MhiRingElement *elements;
    uint64_t baseIova;
    uint32_t capacity; // Number of 16-byte TRE slots (must be power of 2 >= 2)
    uint32_t rpIdx;    // Consumer index [0 .. capacity - 1]
    uint32_t wpIdx;    // Producer index [0 .. capacity - 1]

    bool init(MhiRingElement *backing, uint64_t ringBaseIova, uint32_t numElements,
              const IovaArena32 &arena) {
        if (!backing || numElements < 2U || (numElements & (numElements - 1U)) != 0U) {
            return false;
        }
        const uint64_t bytes = static_cast<uint64_t>(numElements) * sizeof(MhiRingElement);
        if (!arena.contains(ringBaseIova, bytes) || (ringBaseIova & 0xFULL) != 0ULL) {
            return false;
        }
        elements = backing;
        baseIova = ringBaseIova;
        capacity = numElements;
        rpIdx = 0U;
        wpIdx = 0U;
        memset(elements, 0, static_cast<size_t>(bytes));
        return true;
    }

    uint64_t byteLength() const {
        return static_cast<uint64_t>(capacity) * sizeof(MhiRingElement);
    }

    uint64_t rpIova() const {
        return baseIova + static_cast<uint64_t>(rpIdx) * sizeof(MhiRingElement);
    }

    uint64_t wpIova() const {
        return baseIova + static_cast<uint64_t>(wpIdx) * sizeof(MhiRingElement);
    }

    uint32_t pending() const {
        return (wpIdx - rpIdx) & (capacity - 1U);
    }

    bool isFull() const {
        return ((wpIdx + 1U) & (capacity - 1U)) == rpIdx;
    }

    bool isEmpty() const {
        return wpIdx == rpIdx;
    }

    // Enqueues one TRE at wpIdx and advances wpIdx; returns doorbell IOVA via outWpIova.
    bool push(const MhiRingElement &el, uint64_t *outWpIova = nullptr) {
        if (!elements || isFull()) {
            return false;
        }
        elements[wpIdx] = el;
        wpIdx = (wpIdx + 1U) & (capacity - 1U);
        if (outWpIova) {
            *outWpIova = wpIova();
        }
        return true;
    }

    // Consumes one TRE at rpIdx and advances rpIdx.
    bool pop(MhiRingElement *outEl) {
        if (!elements || !outEl || isEmpty()) {
            return false;
        }
        *outEl = elements[rpIdx];
        rpIdx = (rpIdx + 1U) & (capacity - 1U);
        return true;
    }

    // Advances consumer index when hardware reports completion pointer `completedIova`.
    bool advanceRpToIova(uint64_t completedIova) {
        if (!elements || completedIova < baseIova || completedIova >= baseIova + byteLength()) {
            return false;
        }
        const uint64_t delta = completedIova - baseIova;
        if ((delta % sizeof(MhiRingElement)) != 0ULL) {
            return false;
        }
        const uint32_t idx = static_cast<uint32_t>(delta / sizeof(MhiRingElement));
        const uint32_t nextRp = (idx + 1U) & (capacity - 1U);
        rpIdx = nextRp;
        return true;
    }
};

// Helper to initialize context structs consistently before programming CCABAP/ECABAP/CRCBAP.
inline void initCmdContext(MhiCmdCtxt *ctxt, const MhiRing &cmdRing) {
    memset(ctxt, 0, sizeof(*ctxt));
    ctxt->rbase = cmdRing.baseIova;
    ctxt->rlen = cmdRing.byteLength();
    ctxt->rp = cmdRing.rpIova();
    ctxt->wp = cmdRing.wpIova();
}

inline void initEventContext(MhiEventCtxt *ctxt, const MhiRing &evRing,
                             uint32_t msiVec, uint32_t intModMs) {
    memset(ctxt, 0, sizeof(*ctxt));
    ctxt->intmod = intModMs;
    ctxt->ertype = kMhiErTypeValid;
    ctxt->msivec = msiVec;
    ctxt->rbase = evRing.baseIova;
    ctxt->rlen = evRing.byteLength();
    ctxt->rp = evRing.rpIova();
    // Event ring starts with WP pointing to the last element (ready for device writes).
    ctxt->wp = evRing.baseIova + static_cast<uint64_t>(evRing.capacity - 1U) * sizeof(MhiRingElement);
}

inline void initChanContext(MhiChanCtxt *ctxt, const MhiRing &xferRing,
                            uint32_t chType, uint32_t erIndex) {
    memset(ctxt, 0, sizeof(*ctxt));
    ctxt->chcfg = kMhiChStateEnabled;
    ctxt->chtype = chType;
    ctxt->erindex = erIndex;
    ctxt->rbase = xferRing.baseIova;
    ctxt->rlen = xferRing.byteLength();
    ctxt->rp = xferRing.rpIova();
    ctxt->wp = xferRing.wpIova();
}

// Writes CCABAP/ECABAP/CRCBAP and CTRL/DATA 32-bit bounds into BAR0 MMIO.
template <typename Write32>
inline bool programContextBases(uint64_t ccabapIova, uint64_t ecabapIova,
                                uint64_t crcbapIova, const IovaArena32 &arena,
                                Write32 write32) {
    if (!arena.contains(ccabapIova, sizeof(MhiChanCtxt)) ||
        !arena.contains(ecabapIova, sizeof(MhiEventCtxt)) ||
        !arena.contains(crcbapIova, sizeof(MhiCmdCtxt))) {
        return false;
    }
    auto write64 = [&](uint32_t loReg, uint32_t hiReg, uint64_t val) {
        write32(loReg, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
        write32(hiReg, static_cast<uint32_t>(val >> 32));
    };
    write64(kRegCcabapLow, kRegCcabapHigh, ccabapIova);
    write64(kRegEcabapLow, kRegEcabapHigh, ecabapIova);
    write64(kRegCrcbapLow, kRegCrcbapHigh, crcbapIova);
    write64(kRegCtrlBaseLow, kRegCtrlBaseHigh, arena.base);
    write64(kRegCtrlLimitLow, kRegCtrlLimitHigh, arena.limit - 1ULL);
    write64(kRegDataBaseLow, kRegDataBaseHigh, arena.base);
    write64(kRegDataLimitLow, kRegDataLimitHigh, arena.limit - 1ULL);
    return true;
}

} // namespace gaokun::wifi::mhi
