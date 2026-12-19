// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for GaokunWifiSmmu.h (W2 live PCIe SMMUv3 SID 0x60100 attach/detach
// with strict NVMe SID 0x20100 isolation and zero CR0/restart writes).
#include "../board/gaokun3/native/GaokunWifiSmmu.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using namespace GaokunWifi::Smmu;
namespace Nvme = GaokunNvme::Pcie;

struct WriteEvent {
    unsigned off;
    uint32_t val;
};

struct MockSmmuBus {
    uint32_t regs[0x100] = {};
    Nvme::Tables *nvmeTables = nullptr;
    std::vector<WriteEvent> writes;
    std::vector<uint64_t> observedOpcodes;
    bool stallSync = false;
    bool injectGerror = false;
    bool exclusive = false;
    bool exclusiveAndStopped() const {return exclusive;}
    uint64_t read64(unsigned off) const {
        return uint64_t(read(off)) | (uint64_t(read(off+4U)) << 32);
    }
    unsigned cleanCalls = 0U;

    uint32_t read(unsigned off) const {
        assert(off < sizeof(regs) && (off & 3U) == 0U);
        return regs[off / 4U];
    }
    void write(unsigned off, uint32_t val) {
        assert(off < sizeof(regs) && (off & 3U) == 0U);
        // Hard invariant: W2 must NEVER write CR0, CR1, CR2, GBPA, STRTAB, CMDQ_BASE, or EVENTQ_BASE!
        assert(off == Nvme::kCmdProd && "W2 attempted forbidden SMMU register write!");
        writes.push_back({off, val});
        regs[off / 4U] = val;

        if (injectGerror) {
            regs[0x60 / 4U] ^= 1U;
            return;
        }
        if (stallSync) return;

        // Simulate hardware consuming commands from CMDQ until CONS == PROD.
        uint32_t cons = regs[Nvme::kCmdCons / 4U];
        while ((cons & kCmdqMask) != (val & kCmdqMask)) {
            const unsigned slot = cons & (kCmdqSize - 1U);
            const uint64_t w0 = nvmeTables->commands[slot * 2U];
            observedOpcodes.push_back(w0);
            cons = (cons + 1U) & kCmdqMask;
        }
        regs[Nvme::kCmdCons / 4U] = cons;
    }
    void cleanRange(const void *ptr, size_t bytes) {
        assert(ptr != nullptr && bytes > 0U);
        ++cleanCalls;
    }
    void spin() const {}
};

alignas(16384) Nvme::Tables gNvmeTables;
alignas(16384) WifiTables gWifiTables;

void initLiveNvme(MockSmmuBus &bus, uint64_t nvmePa[Nvme::kTablePages], uint64_t nvmeBufs[4]) {
    memset(&gNvmeTables, 0, sizeof(gNvmeTables));
    for (unsigned i = 0; i < Nvme::kTablePages; ++i)
        nvmePa[i] = 0x110000000ULL + uint64_t(i) * kPage;
    for (unsigned i = 0; i < 4U; ++i)
        nvmeBufs[i] = 0x111000000ULL + uint64_t(i) * 4096ULL;

    Nvme::populate(gNvmeTables, nvmePa, nvmeBufs, 4U, /*stalls=*/true);

    memset(bus.regs, 0, sizeof(bus.regs));
    bus.nvmeTables = &gNvmeTables;
    bus.writes.clear();
    bus.observedOpcodes.clear();
    bus.stallSync = false;
    bus.injectGerror = false;
    bus.exclusive = true;
    bus.regs[0x80/4]=uint32_t(nvmePa[0]);
    bus.regs[0x84/4]=uint32_t(nvmePa[0]>>32) | (1U<<30);
    bus.regs[0x88/4]=(1U<<16) | (8U<<6) | 19U;
    bus.regs[0x90/4]=uint32_t(nvmePa[2]+0x1000ULL) | 6U;
    bus.regs[0x94/4]=uint32_t(nvmePa[2]>>32) | (1U<<30);
    bus.regs[0xa0/4]=uint32_t(nvmePa[2]+0x2000ULL) | 6U;
    bus.regs[0xa4/4]=uint32_t(nvmePa[2]>>32) | (1U<<30);
    bus.cleanCalls = 0U;

    bus.regs[0x00 / 4U] = (1U << 27) | 0x0aU; // IDR0: STALL_MODEL=0 (supports stall)
    bus.regs[Nvme::kControl / 4U] = kLiveCr0;
    bus.regs[Nvme::kAck / 4U]     = kLiveCr0;
    bus.regs[Nvme::kCmdProd / 4U] = 4U; // NVMe already ran its 4 startup cmds
    bus.regs[Nvme::kCmdCons / 4U] = 4U;
}

void testAttachWrapAndDetachPreservesNvme() {
    MockSmmuBus bus;
    uint64_t nvmePa[Nvme::kTablePages];
    uint64_t nvmeBufs[4];
    initLiveNvme(bus, nvmePa, nvmeBufs);

    // Position CMDQ near wrap boundary (62 -> 65 == wrap bit 0x41) to verify ring wrap!
    bus.regs[Nvme::kCmdProd / 4U] = 62U;
    bus.regs[Nvme::kCmdCons / 4U] = 62U;

    const uint64_t nvmeDirBefore = gNvmeTables.directory[kNvmeL1];
    const uint64_t nvmeSte0Before = gNvmeTables.streams[Nvme::kSid & 255U][0];
    const uint64_t nvmeSte1Before = gNvmeTables.streams[Nvme::kSid & 255U][1];
    const uint64_t nvmeCd0Before  = gNvmeTables.context[0];

    uint64_t wifiPa[kTablePages] = {
        0x120000000ULL, 0x120004000ULL, 0x120008000ULL
    };
    // Test >512 pages (600 pages = 2.4 MiB) to exercise both L3 tables + RO/RW permissions.
    std::vector<Buffer> wifiBufs(600);
    std::vector<uint64_t> iovas(600, 0ULL);
    for (unsigned i = 0; i < 600U; ++i) {
        wifiBufs[i] = { 0x130000000ULL + uint64_t(i) * 4096ULL, (i % 7U) == 0U };
    }

    State st = {};
    const char *err = attachWifi(bus, gNvmeTables, nvmePa, nvmeBufs, 4U,
                                 gWifiTables, wifiPa, wifiBufs.data(), 600U,
                                 iovas.data(), st);
    assert(err == nullptr);
    assert(st.attached);
    assert(st.mappedPages == 600U);
    assert(st.prodBefore == 62U);
    assert(st.prodAfter == (0x40U | 1U)); // Wrapped from 62 + 3 = 65 -> wrap bit 6 set, idx 1
    assert(st.consAfter == st.prodAfter);
    assert(bus.writes.size() == 1U && bus.writes[0].off == Nvme::kCmdProd);

    // Verify exact 3 commands issued (CFGI_STE 0x60100, TLBI_NH_ASID 2, CMD_SYNC).
    assert(bus.observedOpcodes.size() == 3U);
    assert(bus.observedOpcodes[0] == (0x03ULL | (uint64_t(kWifiSid) << 32)));
    assert(bus.observedOpcodes[1] == (0x11ULL | (uint64_t(kWifiAsid) << 48)));
    assert(bus.observedOpcodes[2] == 0x46ULL);

    // Verify L1STD[0x601] and L2STE[0x00] and ASID=2 and L2/L3 leaf entries.
    assert(gNvmeTables.directory[kWifiL1] == (wifiPa[0] | 9ULL));
    assert(gWifiTables.streams[kWifiL2][0] == (wifiPa[1] | (5ULL << 1) | 1ULL));
    assert((gWifiTables.context[0] >> 48) == kWifiAsid);
    assert(gWifiTables.l1[kWifiIova >> 30] == ((wifiPa[1] + 0x2000ULL) | 3ULL));
    const unsigned l2Base = static_cast<unsigned>((kWifiIova >> 21) & 511U);
    assert(gWifiTables.l2[l2Base] == ((wifiPa[1] + 0x3000ULL) | 3ULL));
    assert(gWifiTables.l2[l2Base + 1U] == (wifiPa[2] | 3ULL));
    assert((gWifiTables.l3_0[0] & (1ULL << 7)) != 0ULL);   // index 0 -> readOnly
    assert((gWifiTables.l3_0[1] & (1ULL << 7)) == 0ULL);   // index 1 -> RW
    assert((gWifiTables.l3_1[87] & ~0xfff0000000000fffULL) == wifiBufs[599].pa);
    assert(iovas[0] == kWifiIova && iovas[599] == kWifiIova + 599ULL * 4096ULL);

    // Verify NVMe L1STD, L2STE, and CD are 100% untouched.
    assert(gNvmeTables.directory[kNvmeL1] == nvmeDirBefore);
    assert(gNvmeTables.streams[Nvme::kSid & 255U][0] == nvmeSte0Before);
    assert(gNvmeTables.streams[Nvme::kSid & 255U][1] == nvmeSte1Before);
    assert(gNvmeTables.context[0] == nvmeCd0Before);

    // Double attach must be rejected as wifi-busy.
    State stDup = {};
    assert(strcmp(attachWifi(bus, gNvmeTables, nvmePa, nvmeBufs, 4U,
                             gWifiTables, wifiPa, wifiBufs.data(), 1U,
                             nullptr, stDup), "wifi-busy") == 0);

    // Clean live detach clears L1STD[0x601] and STE[0] while keeping NVMe untouched.
    State stDet = {};
    assert(strcmp(detachWifi(bus, gNvmeTables, gWifiTables, stDet),"wifi-not-attached")==0);
    assert(gNvmeTables.directory[kWifiL1] == (wifiPa[0] | 9ULL));
    bus.exclusive=false;
    assert(strcmp(detachWifi(bus,gNvmeTables,gWifiTables,st),"wifi-not-quiescent")==0);
    assert(st.attached && bus.writes.size()==1U);
    bus.exclusive=true;
    assert(detachWifi(bus, gNvmeTables, gWifiTables, st) == nullptr);
    assert(!st.attached && !st.uncertain);
    assert(gNvmeTables.directory[kWifiL1] == 0ULL);
    assert(gWifiTables.streams[kWifiL2][0] == 0ULL);
    assert(gNvmeTables.directory[kNvmeL1] == nvmeDirBefore);
    assert(gNvmeTables.streams[Nvme::kSid & 255U][0] == nvmeSte0Before);
}

void testIsolationAndErrorGates() {
    MockSmmuBus bus;
    uint64_t nvmePa[Nvme::kTablePages];
    uint64_t nvmeBufs[4];
    initLiveNvme(bus, nvmePa, nvmeBufs);

    uint64_t wifiPa[kTablePages] = { 0x120000000ULL, 0x120004000ULL, 0x120008000ULL };
    Buffer goodBuf[2] = { {0x130000000ULL, false}, {0x130001000ULL, true} };
    State st = {};
    assert(!validIsolation(wifiPa,goodBuf,2U,nullptr,nvmeBufs,4U));
    assert(!validIsolation(wifiPa,goodBuf,2U,nvmePa,nullptr,4U));
    assert(!validIsolation(wifiPa,goodBuf,2U,nvmePa,nvmeBufs,17U));
    const Buffer sibling{nvmeBufs[0]+0x1000U,false};
    assert(!validIsolation(wifiPa,&sibling,1U,nvmePa,nvmeBufs,1U));
    uint64_t iovas[4];
    for (unsigned i=0;i<4;i++) iovas[i]=Nvme::kIova+4096ULL*i;
    assert(strcmp(attachWifi(bus,gNvmeTables,nvmePa,iovas,4U,gWifiTables,
                             wifiPa,goodBuf,2U,nullptr,st),"nvme-inventory")==0);
    assert(strcmp(attachWifi(bus,gNvmeTables,nvmePa,nvmeBufs,3U,gWifiTables,
                             wifiPa,goodBuf,2U,nullptr,st),"nvme-inventory")==0);
    bus.regs[0x90/4]^=0x4000U;
    assert(strcmp(attachWifi(bus,gNvmeTables,nvmePa,nvmeBufs,4U,gWifiTables,
                             wifiPa,goodBuf,2U,nullptr,st),"smmu-owner")==0);
    bus.regs[0x90/4]^=0x4000U;
    assert(bus.writes.empty() && !st.uncertain && !gNvmeTables.directory[kWifiL1]);

    // 1. Wi-Fi DMA buffer overlapping NVMe DMA buffer rejected.
    {
        Buffer badBuf[1] = { {nvmeBufs[2], false} };
        assert(strcmp(attachWifi(bus, gNvmeTables, nvmePa, nvmeBufs, 4U,
                                 gWifiTables, wifiPa, badBuf, 1U, nullptr, st),
                      "wifi-smmu-pages") == 0);
        assert(bus.writes.empty());
    }
    // 2. Wi-Fi table page overlapping NVMe table page rejected.
    {
        uint64_t badPa[kTablePages] = { nvmePa[1], 0x120004000ULL, 0x120008000ULL };
        assert(strcmp(attachWifi(bus, gNvmeTables, nvmePa, nvmeBufs, 4U,
                                 gWifiTables, badPa, goodBuf, 2U, nullptr, st),
                      "wifi-smmu-pages") == 0);
        assert(bus.writes.empty());
    }
    // 3. SMMU not live (CR0 != 0x0d) rejected.
    {
        bus.regs[Nvme::kControl / 4U] = 0U;
        assert(strcmp(attachWifi(bus, gNvmeTables, nvmePa, nvmeBufs, 4U,
                                 gWifiTables, wifiPa, goodBuf, 2U, nullptr, st),
                      "smmu-not-live") == 0);
        bus.regs[Nvme::kControl / 4U] = kLiveCr0;
    }
    // 4. Full CMDQ (<3 free slots) rejected without writing PROD.
    {
        bus.regs[Nvme::kCmdCons / 4U] = 0U;
        bus.regs[Nvme::kCmdProd / 4U] = 62U; // 62 used -> only 2 free
        assert(strcmp(attachWifi(bus, gNvmeTables, nvmePa, nvmeBufs, 4U,
                                 gWifiTables, wifiPa, goodBuf, 2U, nullptr, st),
                      "smmu-qfull") == 0);
        assert(gNvmeTables.directory[kWifiL1] == 0ULL); // Rolled back cleanly
        assert(bus.writes.empty());
        bus.regs[Nvme::kCmdProd / 4U] = 4U;
        bus.regs[Nvme::kCmdCons / 4U] = 4U;
    }
    // 5. A published stream with an uncertain completion must remain pinned.
    {
        bus.injectGerror = true;
        assert(strcmp(attachWifi(bus, gNvmeTables, nvmePa, nvmeBufs, 4U,
                                 gWifiTables, wifiPa, goodBuf, 2U, nullptr, st),
                      "smmu-cerr") == 0);
        assert(st.uncertain && !st.attached && gNvmeTables.directory[kWifiL1]);
        assert(strcmp(attachWifi(bus,gNvmeTables,nvmePa,nvmeBufs,4U,gWifiTables,
                                 wifiPa,goodBuf,2U,nullptr,st),"wifi-busy")==0);
        assert(bus.writes.size()==1U);
    }
    // 6. Independent fresh setup. Timed-out commands cannot prove detach.
    {
        initLiveNvme(bus,nvmePa,nvmeBufs);
        st={};
        bus.stallSync = true;
        assert(strcmp(attachWifi(bus, gNvmeTables, nvmePa, nvmeBufs, 4U,
                                 gWifiTables, wifiPa, goodBuf, 2U, nullptr, st),
                      "smmu-sync") == 0);
        assert(st.uncertain && !st.attached && gNvmeTables.directory[kWifiL1]);
        assert(strcmp(detachWifi(bus,gNvmeTables,gWifiTables,st),"wifi-not-attached")==0);
        assert(bus.writes.size()==1U);
    }
    // 7. The directory store alone cannot prove the device dropped cached translations.
    {
        initLiveNvme(bus,nvmePa,nvmeBufs);
        st={};
        assert(!attachWifi(bus,gNvmeTables,nvmePa,nvmeBufs,4U,gWifiTables,
                           wifiPa,goodBuf,2U,nullptr,st));
        bus.stallSync=true;
        assert(strcmp(detachWifi(bus,gNvmeTables,gWifiTables,st),"smmu-sync")==0);
        assert(st.uncertain && st.attached && st.mappedPages==2U);
        assert(gWifiTables.streams[kWifiL2][0] && !gNvmeTables.directory[kWifiL1]);
        assert(strcmp(detachWifi(bus,gNvmeTables,gWifiTables,st),"wifi-not-attached")==0);
        assert(bus.writes.size()==2U);
    }
}

} // namespace

int main() {
    testAttachWrapAndDetachPreservesNvme();
    testIsolationAndErrorGates();
    puts("PASS host W2: SID 0x60100 attach/wrap/detach, owner checks, quarantine on timeout");
    return 0;
}
