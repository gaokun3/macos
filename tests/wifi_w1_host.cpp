// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host unit tests for GaokunWifiProbe.h (W1 read-only PCIe4/BAR0/MHI/BHI probe).
#include "../board/gaokun3/native/GaokunWifiProbe.h"
#include <cassert>
#include <cstdio>
#include <cstring>
#include <map>
#include <vector>

namespace {

using namespace GaokunWifi;

struct WriteRec {
    uint32_t pa;
    uint32_t val;
};

struct MockHardware {
    std::map<uint32_t, uint32_t> regs;
    std::vector<WriteRec> writes;
    bool failAtuEnable = false;
    bool failAtuDisable = false;
    bool corruptAtuVerify = false;

    void set(uint32_t pa, uint32_t val) { regs[pa] = val; }
    uint32_t get(uint32_t pa) const {
        auto it = regs.find(pa);
        return it == regs.end() ? 0U : it->second;
    }
};

struct MockBus {
    MockHardware *hw = nullptr;
    uint32_t base = 0U;
    uint32_t len = 0U;
    bool mapped = false;
    bool allowWrites = false;

    bool map(uint32_t address, uint32_t length) {
        if (!length || (address & 0xfffU)) return false;
        base = address;
        len = length;
        mapped = true;
        return true;
    }
    uint32_t read(unsigned offset) const {
        assert(mapped && offset + 4U <= len && (offset & 3U) == 0U);
        return hw->get(base + offset);
    }
    void write(unsigned offset, uint32_t value) {
        assert(mapped && offset + 4U <= len && (offset & 3U) == 0U);
        assert(allowWrites && "Unexpected MMIO write on read-only bus!");
        hw->writes.push_back({base + offset, value});
        if (hw->corruptAtuVerify && offset == 0x1008U) {
            hw->set(base + offset, value ^ 0x10000U);
            return;
        }
        hw->set(base + offset, value);
    }
    bool enabled(bool want) const {
        if (want && hw->failAtuEnable) return false;
        if (!want && hw->failAtuDisable) return false;
        return bool(read(0x1004U) & kOn) == want;
    }
};

MockHardware makeBaselineHw(bool mapMemAtu) {
    MockHardware hw;

    // TLMM GPIO states: WLAN_EN=1, WAKE=0, CLKREQ=1, PERST=1
    hw.set(kTlmmBase + kGpioWlanEn * 0x1000U + 0x4U, 2U);
    hw.set(kTlmmBase + kGpioWake   * 0x1000U + 0x4U, 0U);
    hw.set(kTlmmBase + kGpioClkReq * 0x1000U + 0x4U, 1U);
    hw.set(kTlmmBase + kGpioPerst  * 0x1000U + 0x4U, 2U);

    // GCC PCIe4 powered on, BCR deasserted, all 7 clocks running (bit 31 clear)
    hw.set(kGccBase + kGccPcie4Bcr, 0U);
    hw.set(kGccBase + kGccGdscr, kOn);
    for (uint32_t off : kGccHalts) hw.set(kGccBase + off, 0U);

    // PARF BDF->SID table: enabled (bit 0 = 0), offset = 0x60000, RID 0x0100 -> 0x0100
    hw.set(kParfBase + kParfBdfToSidCfg, 0U);
    hw.set(kParfBase + kParfSidOff, 0x60000U);
    hw.set(kParfBase + kParfBdfToSidTable + 4U * 2U, (kEndpointRid << 16) | 0x0100U);

    // DBI Root Complex: class 0x0604, MEM enabled, BME=0, link Gen2 x1 up, sec/sub=1
    hw.set(kDbiBase + 0x04U, kCmdMem); // MEM=1, BME=0
    hw.set(kDbiBase + 0x08U, 0x06040000U);
    hw.set(kDbiBase + 0x18U, 0x00010100U);
    hw.set(kDbiBase + 0x20U, 0x31f03030U); // Bridge MEM window 0x30300000..0x31ffffff
    hw.set(kDbiBase + 0x80U, (0x0012U << 16)); // Gen2 x1
    hw.set(kDbiBase + 0x728U, 0x11U);      // L0
    hw.set(kDbiBase + 0x72cU, 0x10U);      // RDLH_LINK_UP

    // Outbound ATU region 1: CFG0 for bus 1 dev 0 fn 0
    const uint32_t atu1 = kDbiBase + 0x1200U;
    hw.set(atu1 + 0x00U, 4U);
    hw.set(atu1 + 0x04U, kOn);
    hw.set(atu1 + 0x08U, kCfgBase);
    hw.set(atu1 + 0x10U, kCfgBase + 0xfffffU);
    hw.set(atu1 + 0x14U, (1U << 24));

    // Optional Outbound ATU region 2: MEM window 0x30300000..0x31ffffff
    if (mapMemAtu) {
        const uint32_t atu2 = kDbiBase + 0x1400U;
        hw.set(atu2 + 0x00U, 0U);
        hw.set(atu2 + 0x04U, kOn);
        hw.set(atu2 + 0x08U, kMemBase);
        hw.set(atu2 + 0x10U, kMemEnd - 1U);
        hw.set(atu2 + 0x14U, kMemBase);
    }

    // Endpoint CFG0: WCN6855 hw2.1 (17cb:1103), MEM=1, BME=0, 64-bit BAR0 at 0x30400000
    const uint32_t barAddr = 0x30400000U;
    hw.set(kCfgBase + 0x00U, kExpectedId);
    hw.set(kCfgBase + 0x04U, kCmdMem); // MEM=1, BME=0
    hw.set(kCfgBase + 0x08U, 0x02800001U); // Network controller
    hw.set(kCfgBase + 0x10U, barAddr | 4U); // 64-bit MEM BAR
    hw.set(kCfgBase + 0x14U, 0U);

    // MHI / BHI registers at BAR0 (0x30400000)
    hw.set(barAddr + kMhiRegLen, 0x100U);
    hw.set(barAddr + kMhiVer, 0x01000000U);
    hw.set(barAddr + kMhiCfg, 0x02020400U);
    hw.set(barAddr + kMhiChdbOff, 0x800U);
    hw.set(barAddr + kMhiErdbOff, 0xc00U);
    hw.set(barAddr + kMhiBhiOff, 0x200U);
    hw.set(barAddr + kMhiBhieOff, 0x324U);
    hw.set(barAddr + kMhiCtrl, 0x0U);
    hw.set(barAddr + kMhiStatus, 0x0U);
    hw.set(barAddr + kTcsrSocHwVersion, 0x40072100U);
    hw.set(barAddr + 0x200U + kBhiExecEnv, 0x2U); // SBL
    hw.set(barAddr + 0x200U + kBhiStatus, 0x0U);

    return hw;
}

void testHappyExistingAtu() {
    auto hw = makeBaselineHw(/*mapMemAtu=*/true);
    MockBus bus{&hw, 0, 0, false, /*allowWrites=*/false};
    Report r = {};
    const char *res = probeReadOnly(bus, r, nullptr);
    assert(strcmp(res, "ready") == 0);
    assert(hw.writes.empty());
    assert(r.id == kExpectedId);
    assert(r.rcCommand == kCmdMem);
    assert(r.epCommand == kCmdMem);
    assert(r.mapped == 0x30400000U);
    assert(r.mapLen == kProbeMapBytes);
    assert(r.temporary == 0U);
    assert(r.mhiVer == 0x01000000U);
    assert(r.bhiOff == 0x200U);
    assert(r.bhiEe == 0x2U);
    assert(r.tcsrSoc == 0x40072100U);
    assert(r.sidOffset == 0x60000U);
    assert(r.sidEntry == ((kEndpointRid << 16) | 0x0100U));

    char line[256] = {};
    const size_t n = formatLine(res, r, line, sizeof(line));
    assert(n > 40U && n < sizeof(line));
    assert(strstr(line, "WIFI1 end=ready") != nullptr);
    assert(strstr(line, "id=110317cb") != nullptr);
}

void testHappyTemporaryAtuAndFullRestore() {
    auto hw = makeBaselineHw(/*mapMemAtu=*/false);
    // Pre-populate ATU0 with distinct disabled sentinel values to verify exact restore.
    const uint32_t atu0 = kDbiBase + 0x1000U;
    hw.set(atu0 + 0x00U, 0x1U);
    hw.set(atu0 + 0x04U, 0x0U); // disabled
    hw.set(atu0 + 0x08U, 0xdead0000U);
    hw.set(atu0 + 0x0cU, 0x11U);
    hw.set(atu0 + 0x10U, 0xdeadffffU);
    hw.set(atu0 + 0x14U, 0xbeef0000U);
    hw.set(atu0 + 0x18U, 0x22U);
    hw.set(atu0 + 0x20U, 0x33U);

    // Without dbi handle -> must stop with mem-atu and zero writes.
    MockBus roBus{&hw, 0, 0, false, false};
    Report r0 = {};
    assert(strcmp(probeReadOnly(roBus, r0, nullptr), "mem-atu") == 0);
    assert(hw.writes.empty());

    // With dbi handle -> temporary ATU0 probe succeeds and restores all ATU0 regs.
    MockBus dbiBus{&hw, 0, 0, false, /*allowWrites=*/true};
    Report r = {};
    const char *res = probeReadOnly(roBus, r, &dbiBus);
    assert(strcmp(res, "ready") == 0);
    assert(r.temporary == 1U);
    assert(r.mapped == 0x30400000U);
    assert(r.mhiVer == 0x01000000U);
    assert(r.bhiEe == 0x2U);

    // Verify zero writes ever touched endpoint CFG0, BAR0, or MHI space.
    for (const auto &w : hw.writes) {
        assert(w.pa >= atu0 && w.pa < atu0 + 0x200U);
    }
    // Verify exact ATU0 restoration.
    assert(hw.get(atu0 + 0x00U) == 0x1U);
    assert(hw.get(atu0 + 0x04U) == 0x0U);
    assert(hw.get(atu0 + 0x08U) == 0xdead0000U);
    assert(hw.get(atu0 + 0x0cU) == 0x11U);
    assert(hw.get(atu0 + 0x10U) == 0xdeadffffU);
    assert(hw.get(atu0 + 0x14U) == 0xbeef0000U);
    assert(hw.get(atu0 + 0x18U) == 0x22U);
    assert(hw.get(atu0 + 0x20U) == 0x33U);
}

void testSafetyRejections() {
    for (const auto &item : std::vector<std::pair<uint32_t, const char *>>{
             {kDbiBase+0x72cU,"link"}, {kDbiBase+0x1004U,"atu-invalid"},
             {kCfgBase+0x08U,"class"}, {0x30400000U+kMhiRegLen,"mhi-invalid"}}) {
        auto hw = makeBaselineHw(true);
        hw.set(item.first,UINT32_MAX);
        MockBus bus{&hw};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r),item.second)==0 && hw.writes.empty());
    }
    {
        auto hw = makeBaselineHw(true);
        hw.set(kDbiBase+0x1408U,kCfgBase);
        MockBus bus{&hw};
        Report r = {};
        assert(strcmp(probeReadOnly(bus,r),"atu-overlap")==0);
        assert(!r.id && hw.writes.empty());
    }
    {
        auto hw = makeBaselineHw(true);
        hw.set(kDbiBase+0x20U,0x30403030U);
        hw.set(kCfgBase+0x10U,0x304ff004U);
        hw.set(0x304ff000U+kMhiRegLen,0x100U);
        hw.set(0x304ff000U+kMhiVer,0x01000000U);
        hw.set(0x304ff000U+kMhiBhiOff,0x1000U);
        MockBus bus{&hw};
        Report r = {};
        assert(strcmp(probeReadOnly(bus,r),"bhi-bounds")==0);
        assert(r.mapLen==4096U && hw.writes.empty());
    }
    // 1. Active RC BME rejected immediately.
    {
        auto hw = makeBaselineHw(true);
        hw.set(kDbiBase + 0x04U, kCmdMem | kCmdBme);
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "rc-bme") == 0);
        assert(hw.writes.empty());
    }
    // 2. Active endpoint BME rejected immediately (no BAR0 read!).
    {
        auto hw = makeBaselineHw(true);
        hw.set(kCfgBase + 0x04U, kCmdMem | kCmdBme);
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "ep-bme") == 0);
        assert(r.mhiVer == 0U);
        assert(hw.writes.empty());
    }
    // 3. Unexpected PCI ID rejected.
    {
        auto hw = makeBaselineHw(true);
        hw.set(kCfgBase + 0x00U, 0x1001126fU); // NVMe ID instead of WCN6855
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "device") == 0);
        assert(hw.writes.empty());
    }
    // 4. Absent endpoint (0xFFFFFFFF) rejected.
    {
        auto hw = makeBaselineHw(true);
        hw.set(kCfgBase + 0x00U, UINT32_MAX);
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "absent") == 0);
    }
    // 5. Unpowered GCC / halted clock rejected.
    {
        auto hw = makeBaselineHw(true);
        hw.set(kGccBase + kGccGdscr, 0U);
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "power") == 0);
    }
    {
        auto hw = makeBaselineHw(true);
        hw.set(kGccBase + kGccHalts[3], kOn);
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "clocks") == 0);
        assert(r.halted == (1U << 3));
    }
    // 6. Link down rejected.
    {
        auto hw = makeBaselineHw(true);
        hw.set(kDbiBase + 0x72cU, 0U);
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "link") == 0);
    }
    // 7. Invalid BAR type (IO BAR or nonzero high 64-bit BAR) rejected.
    {
        auto hw = makeBaselineHw(true);
        hw.set(kCfgBase + 0x10U, 0x30400001U); // IO BAR
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "bar-type") == 0);
    }
    {
        auto hw = makeBaselineHw(true);
        hw.set(kCfgBase + 0x14U, 1U); // high 32-bit nonzero
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "bar-type") == 0);
    }
    // 8. BAR outside bridge memory window rejected.
    {
        auto hw = makeBaselineHw(true);
        hw.set(kCfgBase + 0x10U, 0x32100004U);
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "bridge-mem") == 0);
    }
    // 9. ATU0 busy or overlapping rejected with zero writes.
    {
        auto hw = makeBaselineHw(false);
        hw.set(kDbiBase + 0x1004U, kOn); // ATU0 already enabled
        MockBus roBus{&hw, 0, 0, false, false};
        MockBus dbiBus{&hw, 0, 0, false, true};
        Report r = {};
        assert(strcmp(probeReadOnly(roBus, r, &dbiBus), "atu-busy") == 0);
        assert(hw.writes.empty());
    }
    {
        auto hw = makeBaselineHw(false);
        // Active ATU3 overlapping 0x30400000..0x3041ffff (type=2 IO/other so not picked as MEM)
        const uint32_t atu3 = kDbiBase + 0x1600U;
        hw.set(atu3 + 0x00U, 2U);
        hw.set(atu3 + 0x04U, kOn);
        hw.set(atu3 + 0x08U, 0x30400000U);
        hw.set(atu3 + 0x10U, 0x304fffffU);
        MockBus roBus{&hw, 0, 0, false, false};
        MockBus dbiBus{&hw, 0, 0, false, true};
        Report r = {};
        assert(strcmp(probeReadOnly(roBus, r, &dbiBus), "atu-overlap") == 0);
        assert(hw.writes.empty());
    }
    // 10. Invalid MHI version (0 or 0xFFFFFFFF) rejected.
    {
        auto hw = makeBaselineHw(true);
        hw.set(0x30400000U + kMhiVer, UINT32_MAX);
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "mhi-invalid") == 0);
    }
    // 11. Out-of-bounds or unaligned BHI offset rejected.
    {
        auto hw = makeBaselineHw(true);
        hw.set(0x30400000U + kMhiBhiOff, 0x20001U); // OOB & unaligned
        MockBus bus{&hw, 0, 0, false, false};
        Report r = {};
        assert(strcmp(probeReadOnly(bus, r), "bhi-bounds") == 0);
    }
    // 12. ATU0 verify failure still restores ATU0 cleanly.
    {
        auto hw = makeBaselineHw(false);
        hw.corruptAtuVerify = true;
        MockBus roBus{&hw, 0, 0, false, false};
        MockBus dbiBus{&hw, 0, 0, false, true};
        Report r = {};
        const char *res = probeReadOnly(roBus, r, &dbiBus);
        assert(strcmp(res, "atu-restore") == 0 || strcmp(res, "atu-verify") == 0);
        assert((hw.get(kDbiBase + 0x1004U) & kOn) == 0U);
    }
}

void testW2EpMemToggleAndRestore() {
    // Mirrors Boot #8748 real hardware state: RC=3 (MEM+IO), EP=0 (MEM=0, BME=0),
    // BAR0=0x31c00004 covered by existing ATU2 MEM window.
    auto hw = makeBaselineHw(/*mapMemAtu=*/true);
    hw.set(kDbiBase + 0x04U, 3U);
    hw.set(kCfgBase + 0x04U, 0U);

    // 1. W1 pure RO still stops cleanly at "decode" with zero writes,
    //    and instantiates cleanly with a write-less ReadBus (matching kernel ReadBus).
    {
        struct StrictReadOnlyBus {
            MockHardware *hw;
            uint32_t base = 0U, len = 0U;
            bool mapped = false;
            bool map(uint32_t address, uint32_t length) {
                if (!length || (address & 0xfffU)) return false;
                base = address; len = length; mapped = true; return true;
            }
            uint32_t read(unsigned offset) const {
                assert(mapped && offset + 4U <= len && (offset & 3U) == 0U);
                return hw->get(base + offset);
            }
        };
        StrictReadOnlyBus roBus{&hw};
        Report r = {};
        assert(strcmp(probeReadOnly(roBus, r), "decode") == 0);
        assert(hw.writes.empty());
    }

    // 2. W2 enables ONLY kCmdMem on CFG0+0x04, reads BAR0 MHI/BHI, and restores EP=0.
    {
        MockBus roBus{&hw, 0, 0, false, false};
        MockBus cfgBus{&hw, 0, 0, false, true};
        Report r = {};
        const char *res = probeWithEpMem(roBus, cfgBus, r);
        assert(strcmp(res, "ready") == 0);
        assert(r.epCommand == kCmdMem);
        assert(r.mhiVer == 0x01000000U && r.bhiEe == 0x2U && r.tcsrSoc == 0x40072100U);
        assert(r.temporary == 0U);
        assert(hw.writes.size() == 2U);
        assert(hw.writes[0].pa == kCfgBase + 0x04U && hw.writes[0].val == kCmdMem);
        assert(hw.writes[1].pa == kCfgBase + 0x04U && hw.writes[1].val == 0U);
        assert(hw.get(kCfgBase + 0x04U) == 0U);
    }

    // 3. W2 still restores EP=0 even if BAR0 MHI read returns invalid.
    {
        auto hwBad = hw;
        hwBad.writes.clear();
        hwBad.set(0x30400000U + kMhiVer, UINT32_MAX);
        MockBus roBus{&hwBad, 0, 0, false, false};
        MockBus cfgBus{&hwBad, 0, 0, false, true};
        Report r = {};
        assert(strcmp(probeWithEpMem(roBus, cfgBus, r), "mhi-invalid") == 0);
        assert(hwBad.get(kCfgBase + 0x04U) == 0U);
        assert(hwBad.writes.size() == 2U);
    }

    // 4. W2 rejects EP BME=1 or missing MEM ATU with ZERO writes.
    {
        auto hwBme = hw;
        hwBme.writes.clear();
        hwBme.set(kCfgBase + 0x04U, kCmdBme);
        MockBus roBus{&hwBme, 0, 0, false, false};
        MockBus cfgBus{&hwBme, 0, 0, false, true};
        Report r = {};
        assert(strcmp(probeWithEpMem(roBus, cfgBus, r), "ep-bme") == 0);
        assert(hwBme.writes.empty());
    }
    {
        auto hwNoAtu = makeBaselineHw(/*mapMemAtu=*/false);
        hwNoAtu.set(kCfgBase + 0x04U, 0U);
        MockBus roBus{&hwNoAtu, 0, 0, false, false};
        MockBus cfgBus{&hwNoAtu, 0, 0, false, true};
        Report r = {};
        assert(strcmp(probeWithEpMem(roBus, cfgBus, r), "mem-atu") == 0);
        assert(hwNoAtu.writes.empty());
    }
    // 5. Boot #10039 exact scenario: ATU0 disabled, no MEM ATU, EP=0, BAR0=0x31c00004.
    //    probeWithEpMem(roBus, dbiBus, cfgBus, r) maps ATU0 + toggles EP MSE, reads
    //    MHI/BHI, and restores BOTH EP=0 and all ATU0 registers.
    {
        auto hw10039 = makeBaselineHw(/*mapMemAtu=*/false);
        const uint32_t barAddr = 0x31c00000U;
        hw10039.set(kDbiBase + 0x04U, 3U);
        hw10039.set(kCfgBase + 0x04U, 0U);
        hw10039.set(kCfgBase + 0x10U, barAddr | 4U);
        hw10039.set(barAddr + kMhiRegLen, 0x100U);
        hw10039.set(barAddr + kMhiVer, 0x01000000U);
        hw10039.set(barAddr + kMhiBhiOff, 0x200U);
        hw10039.set(barAddr + kTcsrSocHwVersion, 0x40072100U);
        hw10039.set(barAddr + 0x200U + kBhiExecEnv, 0x2U);
        hw10039.set(barAddr + 0x200U + kBhiStatus, 0x0U);

        MockBus roBus{&hw10039, 0, 0, false, false};
        MockBus dbiBus{&hw10039, 0, 0, false, true};
        MockBus cfgBus{&hw10039, 0, 0, false, true};
        Report r = {};
        const char *res = probeWithEpMem(roBus, dbiBus, cfgBus, r);
        assert(strcmp(res, "ready") == 0);
        assert(r.temporary == 1U && r.mapped == barAddr && r.epCommand == kCmdMem);
        assert(r.mhiVer == 0x01000000U && r.bhiEe == 0x2U && r.tcsrSoc == 0x40072100U);
        assert(hw10039.get(kCfgBase + 0x04U) == 0U);
        assert((hw10039.get(kDbiBase + 0x1004U) & kOn) == 0U);
    }
}

} // namespace

int main() {
    testHappyExistingAtu();
    testHappyTemporaryAtuAndFullRestore();
    testSafetyRejections();
    testW2EpMemToggleAndRestore();
    puts("PASS host W1/W2: existing ATU, W2 EP MSE toggle/restore, BME and BHI bounds");
    return 0;
}
