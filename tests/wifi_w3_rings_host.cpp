// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/native/GaokunWifiMhiRings.h"

#include <assert.h>
#include <stdio.h>

using namespace gaokun::wifi::mhi;

static constexpr uint64_t kTestWifiIovaBase = 0xA0000000ULL;
static constexpr uint64_t kTestWifiIovaLimit = 0xA0400000ULL;

static void testIovaArena32Bounds() {
    IovaArena32 arena{};
    // Reject > 4 GiB limit (ath11k/MHI 32-bit DMA constraint).
    assert(!arena.init(kTestWifiIovaBase, 0x100000004ULL));
    assert(!arena.init(0ULL, kTestWifiIovaLimit));
    assert(arena.init(kTestWifiIovaBase, kTestWifiIovaLimit));

    uint64_t a1 = 0ULL, a2 = 0ULL;
    assert(arena.alloc(4096U, 4096U, &a1) && a1 == kTestWifiIovaBase);
    assert(arena.alloc(256U, 64U, &a2) && a2 == kTestWifiIovaBase + 4096U);
    assert(arena.contains(a1, 4096U) && arena.contains(a2, 256U));
    assert(!arena.contains(0x90000000ULL, 4096U)); // NVMe IOVA must be rejected!

    // Over-allocation fails cleanly without mutating cursor.
    const uint64_t usedBefore = arena.usedBytes();
    uint64_t bad = 0ULL;
    assert(!arena.alloc(arena.freeBytes() + 1U, 64U, &bad));
    assert(arena.usedBytes() == usedBefore);
}

static void testCommandEventAndIpcrRings() {
    IovaArena32 arena{};
    assert(arena.init(kTestWifiIovaBase, kTestWifiIovaLimit));

    uint64_t cmdIova = 0ULL, evIova = 0ULL, txIova = 0ULL, rxIova = 0ULL;
    assert(arena.alloc(16U * sizeof(MhiRingElement), 4096U, &cmdIova));
    assert(arena.alloc(32U * sizeof(MhiRingElement), 4096U, &evIova));
    assert(arena.alloc(16U * sizeof(MhiRingElement), 4096U, &txIova));
    assert(arena.alloc(16U * sizeof(MhiRingElement), 4096U, &rxIova));

    MhiRingElement cmdBuf[16]{};
    MhiRingElement evBuf[32]{};
    MhiRingElement txBuf[16]{};
    MhiRingElement rxBuf[16]{};

    MhiRing cmdRing{}, evRing{}, ipcrOut{}, ipcrIn{};
    assert(cmdRing.init(cmdBuf, cmdIova, 16U, arena));
    assert(evRing.init(evBuf, evIova, 32U, arena));
    assert(ipcrOut.init(txBuf, txIova, 16U, arena));
    assert(ipcrIn.init(rxBuf, rxIova, 16U, arena));

    // Reject non-power-of-two capacity or out-of-window IOVA.
    MhiRing badRing{};
    assert(!badRing.init(cmdBuf, cmdIova, 12U, arena));
    assert(!badRing.init(cmdBuf, 0x90000000ULL, 16U, arena));

    // Context initialization matches MHI spec.
    MhiCmdCtxt cmdCtxt{};
    MhiEventCtxt evCtxt{};
    MhiChanCtxt outCtxt{}, inCtxt{};
    initCmdContext(&cmdCtxt, cmdRing);
    initEventContext(&evCtxt, evRing, 1U, 0U);
    initChanContext(&outCtxt, ipcrOut, kMhiChTypeOutbound, 0U);
    initChanContext(&inCtxt, ipcrIn, kMhiChTypeInbound, 0U);

    assert(cmdCtxt.rbase == cmdIova && cmdCtxt.rlen == 16U * 16U);
    assert(evCtxt.ertype == kMhiErTypeValid && evCtxt.msivec == 1U);
    assert(evCtxt.wp == evIova + 31U * 16U);
    assert(outCtxt.chcfg == kMhiChStateEnabled && outCtxt.chtype == kMhiChTypeOutbound);
    assert(inCtxt.chcfg == kMhiChStateEnabled && inCtxt.chtype == kMhiChTypeInbound);

    // Push START_CHAN commands for IPCR 20/21 and verify doorbell wrap.
    uint64_t dbWp = 0ULL;
    assert(cmdRing.push(makeCmdTre(kMhiCmdStartChan, kWcn6855ChanIpcrOut), &dbWp));
    assert(dbWp == cmdIova + 16U);
    assert(cmdRing.push(makeCmdTre(kMhiCmdStartChan, kWcn6855ChanIpcrIn), &dbWp));
    assert(dbWp == cmdIova + 32U);
    assert(cmdRing.pending() == 2U);

    // Verify wrap-around over 15 elements (ring holds capacity - 1 = 15 live entries).
    assert(cmdRing.advanceRpToIova(cmdIova + 16U)); // Advances rp past slot 1 -> rpIdx=2
    assert(cmdRing.isEmpty());
    for (int i = 0; i < 15; ++i) {
        assert(cmdRing.push(makeCmdTre(kMhiCmdNop, 0U)));
    }
    assert(cmdRing.isFull());
    assert(!cmdRing.push(makeCmdTre(kMhiCmdNop, 0U)));

    // Push IPCR outbound transfer TRE and parse simulated completion event.
    uint64_t pktIova = 0ULL;
    assert(arena.alloc(2048U, 64U, &pktIova));
    assert(ipcrOut.push(makeXferTre(pktIova, 128U, true, false)));
    assert(txBuf[0].ptr == pktIova && (txBuf[0].dword[0] & 0xFFFFU) == 128U);

    MhiRingElement rawEv{};
    rawEv.ptr = txIova;
    rawEv.dword[0] = (kMhiEvCcEot << 24) | 128U;
    rawEv.dword[1] = (kWcn6855ChanIpcrOut << 24) | (kMhiTreTypeXferEvent << 16);
    ParsedEventTre ev = parseEventTre(rawEv);
    assert(ev.ptr == txIova && ev.length == 128U && ev.code == kMhiEvCcEot &&
           ev.type == kMhiTreTypeXferEvent && ev.chanId == kWcn6855ChanIpcrOut);
    assert(ipcrOut.advanceRpToIova(ev.ptr) && ipcrOut.isEmpty());
}

static void testProgramContextBases() {
    IovaArena32 arena{};
    assert(arena.init(kTestWifiIovaBase, kTestWifiIovaLimit));

    uint64_t cc = 0ULL, ec = 0ULL, cr = 0ULL;
    assert(arena.alloc(sizeof(MhiChanCtxt) * 32U, 64U, &cc));
    assert(arena.alloc(sizeof(MhiEventCtxt) * 8U, 64U, &ec));
    assert(arena.alloc(sizeof(MhiCmdCtxt), 64U, &cr));

    uint32_t regs[0x100 / 4U]{};
    auto w = [&](uint32_t off, uint32_t val) { regs[off / 4U] = val; };

    // Out-of-window context base rejected with zero writes.
    assert(!programContextBases(0x90000000ULL, ec, cr, arena, w));
    assert(regs[kRegCcabapLow / 4U] == 0U);

    // Valid context bases programmed cleanly (high words must be 0 for 32-bit IOVA).
    assert(programContextBases(cc, ec, cr, arena, w));
    assert(regs[kRegCcabapLow / 4U] == static_cast<uint32_t>(cc));
    assert(regs[kRegCcabapHigh / 4U] == 0U);
    assert(regs[kRegEcabapLow / 4U] == static_cast<uint32_t>(ec));
    assert(regs[kRegCrcbapLow / 4U] == static_cast<uint32_t>(cr));
    assert(regs[kRegCtrlBaseLow / 4U] == static_cast<uint32_t>(kTestWifiIovaBase));
    assert(regs[kRegCtrlLimitLow / 4U] == static_cast<uint32_t>(kTestWifiIovaLimit - 1ULL));
}

int main() {
    testIovaArena32Bounds();
    testCommandEventAndIpcrRings();
    testProgramContextBases();
    printf("PASS GaokunWifiMhiRings Track W3b: 32-bit IOVA arena, MHI contexts, IPCR 20/21 rings & wrap\n");
    return 0;
}
