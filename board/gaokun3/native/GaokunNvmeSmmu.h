// SPDX-License-Identifier: BSD-2-Clause-Patent
// SC8280XP PCIe2A, after Secure Launch. One SMMUv3 stage-1 context for
// 0002:01:00.0. No other device or CPU memory gets a DMA mapping.
#pragma once
#include <stdint.h>
#include <string.h>

namespace GaokunNvme::Pcie {
constexpr uint32_t kBase = 0x14f80000, kMapBytes = 0x14000;
constexpr uint32_t kSid = 0x20000 + 0x0100; // sc8280xp-el2.dtso + requester ID
constexpr uint64_t kIova = 0x90000000;
constexpr unsigned kPage = 0x4000, kTablePages = 4;
constexpr unsigned kMaxBuffers = 16;
constexpr uint64_t kLimit = 1ULL << 36;

// Each member occupies a separate native 16 KiB page. The SMMU and NVMe
// both use 4 KiB granules. Physical adjacency between members is unnecessary.
struct Tables {
    uint64_t directory[2048];
    uint64_t streams[256][8];
    uint64_t context[512], commands[512], events[512], l1[512];
    uint64_t l2[512], l3[512], unused[1024];
};
static_assert(sizeof(Tables) == kTablePages * kPage);

struct Trace {
    uint32_t initial, policy, ack, errors, consumer;
    uint32_t id0, id1, id5, irq, irqAck, irqAfter, irqAckAfter;
    bool configured;
    uint32_t event, sid;
    uint64_t address, firstPa;
};

inline bool validPages(const uint64_t *pa, const uint64_t *buffers, unsigned count) {
    if (count == 0 || count > kMaxBuffers) return false;
    for (unsigned i = 0; i < kTablePages; ++i) {
        if (pa[i] < 0x80000000 || pa[i] >= kLimit || pa[i] % kPage) return false;
        for (unsigned j = 0; j < i; ++j) if (pa[j] == pa[i]) return false;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (buffers[i] < 0x80000000 || buffers[i] >= kLimit || buffers[i] % 4096) return false;
        for (unsigned j = 0; j < kTablePages; ++j)
            if ((buffers[i] & ~uint64_t(kPage - 1)) == pa[j]) return false;
        for (unsigned j = 0; j < i; ++j) if (buffers[j] == buffers[i]) return false;
    }
    return true;
}

inline void populate(Tables &t, const uint64_t *pa, const uint64_t *buffers, unsigned count, bool stalls) {
    memset(&t, 0, sizeof(t));
    // Two-level stream table, split 8, 19 stream ID bits. Invalid elsewhere.
    t.directory[kSid >> 8] = pa[1] | 9;
    uint64_t *ste = t.streams[kSid & 255];
    ste[0] = pa[2] | (5ULL << 1) | 1; // valid, S1 translation, one linear CD
    ste[1] = 2 | (1 << 2) | (1 << 4) | (3 << 6) | (stalls ? 1U << 27 : 0U);
    // ASID 1, private, record/report faults, AArch64, 36-bit PA, TTBR0 only,
    // inner shareable WBWA walks, 32-bit IOVA space starting at level 1.
    t.context[0] = (1ULL << 48) | (7ULL << 45) | (1ULL << 41) | (1ULL << 32) |
                   (3ULL << 30) | (3 << 12) | (1 << 10) | (1 << 8) | 32;
    t.context[1] = pa[2] + 0x3000;
    t.context[3] = 0xff; // MAIR index 0, normal WB
    t.l1[kIova >> 30] = pa[3] | 3;
    t.l2[(kIova >> 21) & 511] = (pa[3] + 4096) | 3;
    // The submitted SQs are device-read-only. Only CQs and bounce data
    // buffers can be written by the controller.
    constexpr uint64_t leaf = (3ULL << 53) | (1 << 11) | (1 << 10) | (3 << 8) | (1 << 6) | 3;
    for (unsigned i = 0; i < count; ++i)
        t.l3[i] = buffers[i] | leaf | ((i == 0 || i == 3 || i == 13 || i == 15) ? 1U << 7 : 0);
    // Invalidate old configuration and translations before accepting DMA.
    // Use producer/consumer polling, no interrupts or MSI writes.
    t.commands[0] = 0x04; t.commands[1] = 31; // CFGI_ALL
    t.commands[2] = 0x46;                      // CMD_SYNC
    t.commands[4] = 0x30;                      // TLBI_NSNH_ALL
    t.commands[6] = 0x46;
}

constexpr unsigned kControl = 0x20, kAck = 0x24, kPolicy = 0x44;
constexpr unsigned kIrqControl = 0x50, kIrqAck = 0x54;
constexpr unsigned kCmdProd = 0x98, kCmdCons = 0x9c;
constexpr unsigned kEvtProd = 0x100a8, kEvtCons = 0x100ac;
constexpr unsigned kCmdEnable = 8, kEventEnable = 4, kTranslate = 1;

// W3 observes the NVMe-owned 64-entry queue; never acknowledge or consume it.
// Linux arm-smmu-v3.h EVTQ_0/1/2: four little-endian u64s per record.
// This driver starts CONS at zero and never advances it. Accept only the
// newly published range within that first lap. Reject overflow and movement.
struct EventInfo {
    unsigned id, sid;
    unsigned wifi, nvme, other;
    bool mixed;
    bool read, stage2, stall;
    uint64_t address; // Only used locally to bucket Wi-Fi faults. Never log it.
};

struct IgnoreWriteFault { void operator()(uint64_t) const {} };

template <typename Bus, typename Note = IgnoreWriteFault>
bool observeNewEvents(Bus &bus, const Tables &t, uint64_t page, uint32_t before,
                      uint32_t after, uint32_t wifiSid, EventInfo &out, Note note = {}) {
    out = {};
    if (after <= before || after > 64 || page < 0x80000000ULL ||
        page >= kLimit || (page & (kPage-1))) return false;
    const auto stable = [&]() {
        return bus.read(kAck) == (kCmdEnable | kEventEnable | kTranslate) &&
            (bus.read64(0xa0) & ~(1ULL<<62)) == ((page + 0x2000) | 6ULL) &&
            bus.read(kEvtCons) == 0 && bus.read(kEvtProd) == after;
    };
    if (!stable()) return false;
    // Only touch our own aligned event cache lines. No CPU stores to the
    // dedicated queue after start() populated and cleaned its table page.
    bus.acquire();
    const unsigned first = before & ~1U;
    const unsigned end = (after + 1U) & ~1U;
    bus.cleanRange(&t.events[first * 4], (end - first) * 32U);
    EventInfo batch{};
    for (unsigned i = before; i < after; ++i) {
        const volatile uint64_t *slot = &t.events[i * 4];
        const uint64_t h = slot[0], flags = slot[1], address = slot[2];
        const unsigned id = h & 0xff, sid = h >> 32;
        if (!id || h == UINT64_MAX) return false;
        const bool read = flags & (1ULL << 35), stage2 = flags & (1ULL << 39);
        const bool stall = flags & (1ULL << 31);
        // Only stage-1 Wi-Fi write permission faults. Caller discards staged
        // statistics if any record or the final queue snapshot is invalid.
        if (sid == wifiSid && id == 0x13 && !read && !stage2) note(address);
        // A single representative is not a diagnosis of every event.
        if (i != before && (batch.id != id || batch.sid != sid || batch.read != read ||
            batch.stage2 != stage2 || batch.stall != stall || batch.address != address))
            batch.mixed = true;
        // Deterministic priority: first Wi-Fi, else first NVMe, else first other.
        if (i == before || (sid == wifiSid && !batch.wifi) ||
            (sid == kSid && !batch.wifi && !batch.nvme)) {
            batch.id = id; batch.sid = sid; batch.address = address;
            batch.read = read; batch.stage2 = stage2; batch.stall = stall;
        }
        if (sid == wifiSid) ++batch.wifi;
        else if (sid == kSid) ++batch.nvme;
        else ++batch.other;
    }
    bus.acquire();
    if (!stable()) return false;
    out = batch;
    return true;
}

template <typename Bus>
void snapshot(Bus &bus, const Tables &t, Trace &trace) {
    trace.ack = bus.read(kAck);
    trace.errors = bus.read(0x60) ^ bus.read(0x64);
    trace.consumer = bus.read(kCmdCons);
    if (!(trace.ack & kEventEnable)) return;
    unsigned produced = bus.read(kEvtProd) & 127U;
    if (!produced) return;
    bus.acquire();
    for (unsigned i = 0; i < produced && i < 64; ++i) {
        const volatile uint64_t *event = &t.events[4 * i];
        const uint64_t header = event[0];
        trace.event = header & 0xff;
        trace.sid = header >> 32;
        trace.address = event[2];
        if (trace.sid == kSid) break;
    }
}

template <typename Bus>
const char *start(Bus &bus, Tables &t, const uint64_t *pa, uint64_t *buffers, unsigned count, Trace &trace) {
    if (!validPages(pa, buffers, count)) return "smmu-pages";
    trace.firstPa = buffers[0];
    const unsigned id0 = bus.read(0), id1 = bus.read(4), id5 = bus.read(0x14);
    trace.id0 = id0;
    trace.id1 = id1;
    trace.id5 = id5;
    trace.irq = trace.irqAfter = bus.read(kIrqControl);
    trace.irqAck = trace.irqAckAfter = bus.read(kIrqAck);
    trace.initial = bus.read(kControl);
    trace.ack = bus.read(kAck);
    trace.policy = bus.read(kPolicy);
    if (!(id0 & 2) || !(id0 & 8) || ((id0 >> 27) & 3) != 1 ||
        ((id0 >> 24) & 3) >= 2 || (id1 & 63) < 19 || (id1 & (7U << 28)) ||
        ((id1 >> 21) & 31) < 6 || ((id1 >> 16) & 31) < 6 ||
        !(id5 & 16) || (id5 & 7) != 1) return "smmu-id";
    // Never replace active firmware tables, disable protection, or change GBPA.
    auto idle = [&]() -> const char * {
        trace.errors = bus.read(0x60) ^ bus.read(0x64);
        if (trace.initial || trace.ack) return "smmu-busy";
        if (trace.policy & (1U << 31)) return "smmu-policy";
        if (trace.errors) return "smmu-prior";
        return nullptr;
    };
    if (auto error = idle()) return error;

    // Firmware can leave EVENTQ and GERROR interrupt enables set after all
    // queues have stopped. We poll both registers instead of handling IRQs.
    // Require the hardware acknowledgement before publishing any table.
    if (trace.irq || trace.irqAck) {
        if ((trace.irq | trace.irqAck) & ~7U) return "smmu-irq";
        bus.write(kIrqControl, 0);
        for (unsigned n = 0; n < 10000; ++n) {
            trace.irqAfter = bus.read(kIrqControl);
            trace.irqAckAfter = bus.read(kIrqAck);
            if (!trace.irqAfter && !trace.irqAckAfter) break;
            bus.spin();
        }
        if (trace.irqAfter || trace.irqAckAfter) return "smmu-irq";
        trace.initial = bus.read(kControl);
        trace.ack = bus.read(kAck);
        trace.policy = bus.read(kPolicy);
        if (auto error = idle()) return error;
    }
    populate(t, pa, buffers, count, ((id0 >> 24) & 3) == 0);
    bus.clean(t);
    auto enable = [&](unsigned value) {
        bus.write(kControl, value);
        for (unsigned n = 0; n < 10000; ++n) {
            trace.ack = bus.read(kAck);
            if (trace.ack == value) return true;
            bus.spin();
        }
        return false;
    };
    // Architectural queue and table bases must be written as 64-bit registers.
    constexpr uint64_t allocateHint = 1ULL << 62;
    bus.write(0x28, 0xd75); // inner-shareable WB tables and queues
    bus.write(0x2c, 6);     // PTM, record unknown streams
    bus.write64(0x80, pa[0] | allocateHint);
    bus.write(0x88, (1U << 16) | (8U << 6) | 19U);
    bus.write64(0x90, (pa[2] + 0x1000) | allocateHint | 6);
    bus.write(kCmdProd, 0);
    bus.write(kCmdCons, 0);
    if (!enable(kCmdEnable)) return "smmu-cmd";
    bus.write(kCmdProd, 4);
    for (unsigned n = 0; ; ++n) {
        trace.consumer = bus.read(kCmdCons);
        trace.errors = bus.read(0x60) ^ bus.read(0x64);
        if (trace.errors || (trace.consumer & 0x7f000000)) return "smmu-cerr";
        if ((trace.consumer & 127) == 4) break;
        if (n == 10000) return "smmu-sync";
        bus.spin();
    }
    bus.write64(0xa0, (pa[2] + 0x2000) | allocateHint | 6);
    bus.write(kEvtProd, 0);
    bus.write(kEvtCons, 0);
    if (!enable(kCmdEnable | kEventEnable)) return "smmu-evt";
    if (!enable(kCmdEnable | kEventEnable | kTranslate)) return "smmu-enable";
    trace.configured = true;
    for (unsigned i = 0; i < count; ++i) buffers[i] = kIova + 4096ULL * i;
    return nullptr;
}
} // namespace GaokunNvme::Pcie
