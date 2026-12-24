// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunWifiProbe.h: Read-only W1 PCIe4 / BAR0 / MHI / BHI probe for WCN6855
// on Huawei MateBook E Go (SC8280XP). Strict BME=0 invariant: zero DMA, zero
// MSI, zero firmware upload, zero BAR0/ASPM/doorbell writes.
#pragma once
#include <stddef.h>
#include <stdint.h>
#if defined(KERNEL) || defined(GK3_MAIN)
#include <sys/systm.h>
#else
#include <stdio.h>
#endif
#include <string.h>

namespace GaokunWifi {

// SC8280XP PCIe4 MMIO windows (sc8280xp.dtsi, sc8280xp-huawei-gaokun3.dts).
constexpr uint32_t kGccBase  = 0x00100000U;
constexpr uint32_t kGccSize  = 0x000C0000U;
constexpr uint32_t kTlmmBase = 0x0F100000U;
constexpr uint32_t kTlmmSize = 0x000C0000U;
constexpr uint32_t kParfBase = 0x01C00000U;
constexpr uint32_t kParfSize = 0x00003000U;
constexpr uint32_t kDbiBase  = 0x30000000U;
constexpr uint32_t kDbiSize  = 0x00002000U; // DBI (0x0000) + iATU (0x1000)
constexpr uint32_t kCfgBase  = 0x30100000U;
constexpr uint32_t kCfgSize  = 0x00001000U;
constexpr uint32_t kMemBase  = 0x30300000U;
constexpr uint32_t kMemSize  = 0x01D00000U;
constexpr uint32_t kMemEnd   = kMemBase + kMemSize; // 0x32000000

// TLMM GPIOs for WCN6855 / PCIe4.
constexpr uint32_t kGpioWlanEn = 134U;
constexpr uint32_t kGpioWake   = 139U;
constexpr uint32_t kGpioClkReq = 140U;
constexpr uint32_t kGpioPerst  = 141U;

// GCC PCIe4 offsets (gcc-sc8280xp.c).
constexpr uint32_t kGccPcie4Bcr = 0x6b000U;
constexpr uint32_t kGccGdscr    = 0x6b004U;
constexpr uint32_t kGccHalts[7] = {
    0x6b010U, 0x6b014U, 0x6b024U, 0x6b028U, 0x6b040U, 0x6b084U, 0x8c030U,
};

// PARF SID routing offsets.
constexpr uint32_t kParfSidOff        = 0x234U;
constexpr uint32_t kParfBdfToSidTable = 0x2000U;
constexpr uint32_t kParfBdfToSidCfg   = 0x2c00U;

// Endpoint & PCIe SMMUv3 identity (0006:01:00.0 -> SID 0x60100).
constexpr uint32_t kExpectedId  = 0x110317cbU; // Qualcomm WCN6855 hw2.1 (17cb:1103)
constexpr uint32_t kEndpointRid = 0x0100U;
constexpr uint32_t kExpectedSid = 0x60100U;
constexpr uint32_t kOn          = 1U << 31;
constexpr uint32_t kCmdMem      = 1U << 1;
constexpr uint32_t kCmdBme      = 1U << 2;

// Linux dw_pcie_link_up() tests only these PORT_LINK_DEBUG1 bits.
constexpr uint32_t kDebug1LinkUp     = 0x10U;
constexpr uint32_t kDebug1InTraining = 0x20000000U;
constexpr uint32_t kLinkStatusWidth  = 0x3f0U;
constexpr uint32_t kLinkStatusTraining = 0x800U;

inline bool linkHealthy(uint32_t d1, uint32_t lnk) {
    return d1 != UINT32_MAX && (d1 & kDebug1LinkUp) && !(d1 & kDebug1InTraining) &&
           (lnk & kLinkStatusWidth) && !(lnk & kLinkStatusTraining);
}

// MHI / BHI read-only register offsets within BAR0.
constexpr uint32_t kMhiRegLen        = 0x00U;
constexpr uint32_t kMhiVer           = 0x08U;
constexpr uint32_t kMhiCfg           = 0x10U;
constexpr uint32_t kMhiChdbOff       = 0x18U;
constexpr uint32_t kMhiErdbOff       = 0x20U;
constexpr uint32_t kMhiBhiOff        = 0x28U;
constexpr uint32_t kMhiBhieOff       = 0x2cU;
constexpr uint32_t kMhiCtrl          = 0x38U;
constexpr uint32_t kMhiStatus        = 0x48U;
constexpr uint32_t kTcsrSocHwVersion = 0x224U;
constexpr uint32_t kBhiExecEnv       = 0x28U;
constexpr uint32_t kBhiStatus        = 0x2cU;

// Map up to 128 KiB of BAR0 for read-only MHI/BHI inspection.
constexpr uint32_t kProbeMapBytes = 0x20000U;
constexpr uint32_t kMinMapBytes   = 0x1000U;

struct Region {
    uint32_t type, base, limit;
    uint64_t target;
};

struct Report {
    uint32_t pins;
    uint32_t power, bcr, halted;
    uint32_t sidCfg, sidOffset, sidEntry;
    uint32_t rcCommand, link, debug0, debug1;
    uint32_t linkAfter, debug1After, linkSamples;
    uint32_t windows, types, firstBase, firstLimit, firstTarget;
    uint32_t id, classCode, epCommand, bar, mapped, mapLen, temporary;
    uint32_t mhiRegLen, mhiVer, mhiCfg, chdbOff, erdbOff;
    uint32_t bhiOff, bhieOff, mhiCtrl, mhiStat, bhiEe, bhiStat, tcsrSoc;
};

inline bool validBhiOffset(uint32_t bhiOff, uint32_t mapLen) {
    return bhiOff != 0U && bhiOff != UINT32_MAX &&
           (bhiOff & 3U) == 0U &&
           mapLen >= 0x40U &&
           bhiOff <= mapLen - 0x40U;
}

template <typename Bus>
void readRouting(Bus &bus, Report &r) {
    r.sidCfg = UINT32_MAX;
    r.sidOffset = UINT32_MAX;
    r.sidEntry = 0U;
    if (!bus.map(kParfBase, kParfSize)) return;
    r.sidCfg = bus.read(kParfBdfToSidCfg);
    r.sidOffset = bus.read(kParfSidOff);
    if (r.sidCfg == UINT32_MAX || (r.sidCfg & 1U)) return;
    for (unsigned i = 0; i < 256U; ++i) {
        const uint32_t entry = bus.read(kParfBdfToSidTable + 4U * i);
        if ((entry >> 16) == kEndpointRid) {
            r.sidEntry = entry;
            break;
        }
    }
}

template <typename Bus>
const char *readMhiBhi(Bus &bus, Report &r) {
    if (r.mapped < kMemBase || r.mapLen < kMinMapBytes || r.mapLen > kProbeMapBytes ||
        r.mapped > kMemEnd - r.mapLen || (r.mapped & 0xfffU)) return "mmio-range";
    if (!bus.map(r.mapped, r.mapLen)) return "mmio";
    r.mhiRegLen = bus.read(kMhiRegLen);
    r.mhiVer    = bus.read(kMhiVer);
    r.mhiCfg    = bus.read(kMhiCfg);
    r.chdbOff   = bus.read(kMhiChdbOff);
    r.erdbOff   = bus.read(kMhiErdbOff);
    r.bhiOff    = bus.read(kMhiBhiOff);
    r.bhieOff   = bus.read(kMhiBhieOff);
    r.mhiCtrl   = bus.read(kMhiCtrl);
    r.mhiStat   = bus.read(kMhiStatus);
    r.tcsrSoc   = bus.read(kTcsrSocHwVersion);
    if (r.mhiVer == 0U || r.mhiVer == UINT32_MAX ||
        r.mhiRegLen < kMhiStatus + 4U || r.mhiRegLen == UINT32_MAX ||
        r.mhiStat == UINT32_MAX || r.mhiCtrl == UINT32_MAX || r.tcsrSoc == UINT32_MAX) {
        return "mhi-invalid";
    }
    if (!validBhiOffset(r.bhiOff, r.mapLen)) return "bhi-bounds";
    r.bhiEe   = bus.read(r.bhiOff + kBhiExecEnv);
    r.bhiStat = bus.read(r.bhiOff + kBhiStatus);
    if (r.bhiEe == UINT32_MAX || r.bhiStat == UINT32_MAX) return "bhi-invalid";
    return "ready";
}

struct NoCfgWrite {};
template <typename T>
struct IsCfgWritable {
    static constexpr bool value = true;
};
template <>
struct IsCfgWritable<NoCfgWrite> {
    static constexpr bool value = false;
};

// Reversible ATU0 temporary MEM window helper (only callable from gated W2
// `probeWithEpMem` or host tests; never reachable from W1 `probeReadOnly`).
// Only touches ATU0 when disabled, rejects any overlap with active firmware
// windows, never touches BAR0/BME/ASPM, and restores every ATU0 register
// (and optional EP command register) before returning.
template <typename Bus, typename DbiBus, typename CfgBus = NoCfgWrite>
const char *temporaryProbe(Bus &bus, DbiBus &dbi, Report &r, uint32_t addr,
                           CfgBus *cfgWrite = nullptr, bool needEpMem = false, uint32_t kind = 0U) {
    if (addr < kMemBase || addr > kMemEnd - kProbeMapBytes || (addr & 0xfffU)) return "atu-range";
    if (!dbi.map(kDbiBase, kDbiSize)) return "atu-dbi";
    const uint32_t base  = addr & ~0x1ffffU;
    const uint32_t limit = base + kProbeMapBytes - 1U;
    if (base < kMemBase || limit >= kMemEnd || addr + kProbeMapBytes - 1U > limit) return "atu-range";

    constexpr unsigned ob = 0x1000U;
    if (dbi.read(ob + 4U) & kOn) return "atu-busy";
    for (unsigned i = 1; i < 8U; ++i) {
        const unsigned off = ob + i * 0x200U;
        const uint32_t ctl = dbi.read(off + 4U);
        if (!(ctl & kOn) || ctl == UINT32_MAX || dbi.read(off + 12U)) continue;
        if (dbi.read(off + 8U) <= limit && (dbi.read(off + 32U) || dbi.read(off + 16U) >= base))
            return "atu-overlap";
    }
    if (!(dbi.read(0x72cU) & 0x10U)) return "link-lost";
    if (dbi.read(0x04U) & kCmdBme) return "rc-bme";

    const unsigned offsets[7] = {8U, 12U, 16U, 32U, 20U, 24U, 0U};
    const uint32_t values[7]  = {base, 0U, limit, 0U, base, 0U, 0U};
    uint32_t saved[7] = {};
    const uint32_t oldCtrl = dbi.read(ob + 4U);
    if (oldCtrl & kOn) return "atu-busy";
    for (unsigned i = 0; i < 7U; ++i) saved[i] = dbi.read(ob + offsets[i]);
    for (unsigned i = 0; i < 7U; ++i) dbi.write(ob + offsets[i], values[i]);

    bool matches = true;
    for (unsigned i = 0; i < 7U; ++i) {
        if (dbi.read(ob + offsets[i]) != values[i]) matches = false;
    }

    const char *result = "atu-verify";
    if (matches) {
        dbi.write(ob + 4U, kOn);
        result = "atu-enable";
        if (dbi.enabled(true) && (dbi.read(0x72cU) & 0x10U)) {
            r.temporary = 1U;
            r.mapped = addr;
            r.mapLen = kProbeMapBytes;
            if constexpr (IsCfgWritable<CfgBus>::value) {
                if (needEpMem && cfgWrite) {
                    if (!cfgWrite->map(kCfgBase, kCfgSize)) {
                        result = "cfg-rw";
                    } else if (cfgWrite->read(0x00U) != kExpectedId) {
                        result = "device";
                    } else {
                        const uint32_t origCmd = cfgWrite->read(0x04U) & 0xffffU;
                        if (origCmd != r.epCommand || (origCmd & kCmdBme)) {
                            result = "ep-command";
                        } else if (cfgWrite->read(0x10U) != r.bar || (kind == 4U && cfgWrite->read(0x14U))) {
                            result = "bar-changed";
                        } else {
                            cfgWrite->write(0x04U, origCmd | kCmdMem);
                            const uint32_t activeCmd = cfgWrite->read(0x04U) & 0xffffU;
                            result = "ep-enable";
                            if ((activeCmd & (kCmdMem | kCmdBme)) == kCmdMem &&
                                cfgWrite->read(0x10U) == r.bar && (kind != 4U || cfgWrite->read(0x14U) == 0U)) {
                                r.epCommand = activeCmd;
                                result = readMhiBhi(bus, r);
                            }
                            cfgWrite->write(0x04U, origCmd);
                            if ((cfgWrite->read(0x04U) & 0xffffU) != origCmd) result = "ep-restore";
                        }
                    }
                } else {
                    result = readMhiBhi(bus, r);
                }
            } else {
                (void)cfgWrite; (void)needEpMem; (void)kind;
                result = readMhiBhi(bus, r);
            }
        }
        dbi.write(ob + 4U, 0U);
        if (!dbi.enabled(false)) return "atu-disable";
    }

    for (unsigned i = 0; i < 7U; ++i) dbi.write(ob + offsets[i], saved[i]);
    dbi.write(ob + 4U, oldCtrl);
    for (unsigned i = 0; i < 7U; ++i) {
        if (dbi.read(ob + offsets[i]) != saved[i]) return "atu-restore";
    }
    return dbi.read(ob + 4U) == oldCtrl ? result : "atu-restore";
}

template <typename T>
struct NonDeduced {
    using type = T;
};



// Strict W1 read-only probe of SC8280XP PCIe4 -> WCN6855 hw2.1 (17cb:1103).
// Stops immediately if PCIe4 is unpowered, link is down, RC or endpoint BME
// is already set, PCI ID mismatches, or BAR0/MHI/BHI bounds are invalid.
// When `cfgWrite` is non-null (W2 mode, gaokun-wifi=2), and the endpoint only
// lacks kCmdMem (with BME=0, RC decode=1, and an existing active MEM ATU),
// temporarily sets ONLY kCmdMem on CFG0+0x04, reads BAR0 MHI/BHI read-only,
// and unconditionally restores CFG0+0x04 before returning.
template <typename Bus, typename DbiBus = NoCfgWrite, typename CfgBus = NoCfgWrite>
const char *probeInternal(Bus &bus, Report &r,
                          DbiBus *dbi,
                          CfgBus *cfgWrite) {
    r = {};

    // 1. TLMM GPIO snapshot (read-only).
    if (!bus.map(kTlmmBase, kTlmmSize)) return "tlmm";
    const uint32_t pWlan   = bus.read(kGpioWlanEn * 0x1000U + 0x4U) & 3U;
    const uint32_t pWake   = bus.read(kGpioWake   * 0x1000U + 0x4U) & 3U;
    const uint32_t pClkReq = bus.read(kGpioClkReq * 0x1000U + 0x4U) & 3U;
    const uint32_t pPerst  = bus.read(kGpioPerst  * 0x1000U + 0x4U) & 3U;
    r.pins = pWlan | (pWake << 4) | (pClkReq << 8) | (pPerst << 12);

    // 2. GCC PCIe4 power & clock halt snapshot (read-only).
    if (!bus.map(kGccBase, kGccSize)) return "gcc";
    r.bcr   = bus.read(kGccPcie4Bcr);
    r.power = bus.read(kGccGdscr);
    for (unsigned i = 0; i < 7U; ++i) {
        const uint32_t v = bus.read(kGccHalts[i]);
        if (v & kOn) r.halted |= (1U << i);
    }
    if (r.power == UINT32_MAX || !(r.power & kOn) || (r.bcr & 1U)) return "power";
    if (r.halted != 0U) return "clocks";

    // 3. PARF SID routing snapshot (read-only).
    readRouting(bus, r);
    if (r.sidCfg == UINT32_MAX || r.sidOffset == UINT32_MAX) return "parf";

    // 4. DBI bridge, link & outbound iATU snapshot (read-only).
    if (!bus.map(kDbiBase, kDbiSize)) return "dbi";
    if ((bus.read(0x08U) >> 16) != 0x0604U) return "bridge";
    r.rcCommand = bus.read(0x04U) & 0xffffU;
    if (r.rcCommand & kCmdBme) return "rc-bme";
    r.link   = bus.read(0x80U) >> 16;
    r.debug0 = bus.read(0x728U) & 0x3fU;
    r.debug1 = bus.read(0x72cU);
    r.linkSamples = 1;
    if (!linkHealthy(r.debug1, r.link)) return "link";
    const uint32_t buses = bus.read(0x18U);
    if (((buses >> 8) & 0xffU) != 1U || !(buses & 0xff0000U)) return "bus";
    const uint32_t bridge = bus.read(0x20U);
    if (bridge == UINT32_MAX) return "bridge-mem";
    const bool rcDecode = (r.rcCommand & kCmdMem) != 0U;

    Region regions[8] = {};
    bool cfgAtu = false;
    for (unsigned i = 0; i < 8U; ++i) {
        const unsigned off = 0x1000U + i * 0x200U;
        const uint32_t ctrl = bus.read(off + 4U);
        if (ctrl == UINT32_MAX) return "atu-invalid";
        if (!(ctrl & kOn) || bus.read(off + 12U)) continue;
        if (bus.read(off + 32U)) return "atu-range";
        const uint32_t type = bus.read(off) & 31U;
        Region &w = regions[i];
        w = {type, bus.read(off + 8U), bus.read(off + 16U),
             bus.read(off + 20U) | (uint64_t(bus.read(off + 24U)) << 32)};
        if (w.limit < w.base) return "atu-range";
        for (unsigned j = 0; j < i; ++j) {
            if ((r.windows & (1U << j)) && regions[j].base <= w.limit &&
                w.base <= regions[j].limit) return "atu-overlap";
        }
        r.windows |= (1U << i);
        r.types   |= (type & 0xfU) << (4U * i);
        if (type == 0U && !r.firstLimit) {
            r.firstBase   = w.base;
            r.firstLimit  = w.limit;
            r.firstTarget = static_cast<uint32_t>(w.target);
        }
        if (type == 4U && w.base == kCfgBase && w.limit >= kCfgBase + 0xfffU &&
            w.target == (1U << 24)) {
            cfgAtu = true;
        }
    }
    if (!cfgAtu) return "cfg-atu";
    if (bus.read(0x04U) & kCmdBme) return "rc-bme";
    r.linkAfter = bus.read(0x80U) >> 16;
    r.debug1After = bus.read(0x72cU);
    r.linkSamples = 2;
    if (!linkHealthy(r.debug1After, r.linkAfter)) return "link-changed";

    // 5. Endpoint CFG0 inspection (read-only; strict BME=0 check).
    if (!bus.map(kCfgBase, kCfgSize)) return "cfg";
    r.id = bus.read(0x00U);
    if (!(r.id & 0xffffU) || (r.id & 0xffffU) == 0xffffU) return "absent";
    r.classCode = bus.read(0x08U) >> 8;
    if (r.id != kExpectedId) return "device";
    if ((r.classCode >> 16) != 2U) return "class";
    r.epCommand = bus.read(0x04U) & 0xffffU;
    if (r.epCommand & kCmdBme) return "ep-bme";
    r.bar = bus.read(0x10U);
    const uint32_t kind = r.bar & 7U;
    if ((kind != 0U && kind != 4U) || (kind == 4U && bus.read(0x14U) != 0U)) return "bar-type";
    const uint32_t addr = r.bar & ~0xfU;
    const bool needEpMem = !(r.epCommand & kCmdMem);
    if (!addr || (addr & 0xfffU) || !rcDecode ||
        (needEpMem && (!IsCfgWritable<CfgBus>::value || !cfgWrite))) return "decode";
    const uint32_t bridgeLimit = bridge | 0xfffffU;
    if (addr < ((bridge & 0xfff0U) << 16) || addr > bridgeLimit) return "bridge-mem";

    // 6. Locate existing outbound MEM ATU mapping for BAR0.
    for (const Region &w : regions) {
        if (w.type != 0U || w.limit < w.base || addr < w.target) continue;
        const uint64_t pa = w.base + (addr - w.target);
        if (pa < kMemBase || pa + kMinMapBytes - 1U >= kMemEnd || (pa & 0xfffU)) continue;
        if (pa + kMinMapBytes - 1U > w.limit) continue;
        const uint64_t availWin = uint64_t(w.limit) - pa + 1ULL;
        const uint64_t availMem = uint64_t(kMemEnd) - pa;
        const uint64_t availBridge = uint64_t(bridgeLimit) - addr + 1U;
        uint64_t span = availWin < availMem ? availWin : availMem;
        if (span > availBridge) span = availBridge;
        if (span < kMinMapBytes) return "bridge-mem";
        if (span > kProbeMapBytes) span = kProbeMapBytes;
        if (r.mapped) return "atu-ambiguous";
        r.mapped = static_cast<uint32_t>(pa);
        r.mapLen = static_cast<uint32_t>(span);
    }
    if (r.mapped) {
        if constexpr (IsCfgWritable<CfgBus>::value) {
            if (needEpMem && cfgWrite) {
                // W2 gated path: temporarily enable ONLY kCmdMem (BME stays 0),
                // read BAR0 MHI/BHI via read-only bus, then restore CFG0+0x04.
                if (!cfgWrite->map(kCfgBase, kCfgSize)) return "cfg-rw";
                if (cfgWrite->read(0x00U) != kExpectedId) return "device";
                const uint32_t origCmd = cfgWrite->read(0x04U) & 0xffffU;
                if (origCmd != r.epCommand || (origCmd & kCmdBme)) return "ep-command";
                if (cfgWrite->read(0x10U) != r.bar || (kind == 4U && cfgWrite->read(0x14U))) return "bar-changed";
                const uint32_t wantCmd = origCmd | kCmdMem;
                cfgWrite->write(0x04U, wantCmd);
                const uint32_t activeCmd = cfgWrite->read(0x04U) & 0xffffU;
                const char *res = "ep-enable";
                if ((activeCmd & (kCmdMem | kCmdBme)) == kCmdMem &&
                    cfgWrite->read(0x10U) == r.bar && (kind != 4U || cfgWrite->read(0x14U) == 0U)) {
                    r.epCommand = activeCmd;
                    res = readMhiBhi(bus, r);
                }
                cfgWrite->write(0x04U, origCmd);
                const uint32_t restoredCmd = cfgWrite->read(0x04U) & 0xffffU;
                if (restoredCmd != origCmd) return "ep-restore";
                return res;
            }
        }
        if ((bus.read(0x04U) & (kCmdMem | kCmdBme)) != kCmdMem) return "ep-command";
        if (bus.read(0x10U) != r.bar || (kind == 4U && bus.read(0x14U))) return "bar-changed";
        return readMhiBhi(bus, r);
    }
    if constexpr (IsCfgWritable<DbiBus>::value) {
        if (dbi && (!needEpMem || (IsCfgWritable<CfgBus>::value && cfgWrite))) {
            return temporaryProbe(bus, *dbi, r, addr, cfgWrite, needEpMem, kind);
        }
    }
    (void)dbi;
    return "mem-atu";
}

template <typename Bus>
const char *probeReadOnly(Bus &bus, Report &r) {
    return probeInternal<Bus, NoCfgWrite, NoCfgWrite>(bus, r, nullptr, nullptr);
}

template <typename Bus>
const char *probeReadOnly(Bus &bus, Report &r, typename NonDeduced<Bus>::type *dbi) {
    return probeInternal<Bus, Bus, NoCfgWrite>(bus, r, dbi, nullptr);
}

template <typename Bus, typename CfgBus>
const char *probeWithEpMem(Bus &bus, CfgBus &cfgWrite, Report &r) {
    return probeInternal<Bus, NoCfgWrite, CfgBus>(bus, r, nullptr, &cfgWrite);
}

template <typename Bus, typename DbiBus, typename CfgBus>
const char *probeWithEpMem(Bus &bus, DbiBus &dbiWrite, CfgBus &cfgWrite, Report &r) {
    return probeInternal<Bus, DbiBus, CfgBus>(bus, r, &dbiWrite, &cfgWrite);
}

// Split the two suffixes across existing 96-byte HUD rows. A missing
// second sample must be distinguishable from a real zero (link down).
struct LinkText {
    char d1[24] = {};
    char lnk2[12] = {};
    explicit LinkText(const Report &r) {
        if (r.linkSamples == 2) {
            snprintf(d1, sizeof(d1), " d1=%x/%x", r.debug1, r.debug1After);
            snprintf(lnk2, sizeof(lnk2), " lnk2=%x", r.linkAfter);
        } else if (r.linkSamples == 1) {
            snprintf(d1, sizeof(d1), " d1=%x/-", r.debug1);
        }
    }
};

inline size_t formatLine(const char *result, const Report &r, char *buf, size_t n) {
    if (!buf || n == 0U) return 0U;
    const LinkText link(r);
    const int wrote = snprintf(
        buf, n,
        "WIFI1 end=%s pwr=%x clk=%x pins=%x sid=%x/%x/%x rc=%x lnk=%x/%x atu=%x "
        "id=%x ep=%x bar=%x pa=%x tmp=%u mhi=%x/%x bhi=%x/%x/%x soc=%x%s%s",
        result ? result : "null",
        r.power, r.halted, r.pins, r.sidCfg, r.sidOffset, r.sidEntry,
        r.rcCommand, r.link, r.debug0, r.windows,
        r.id, r.epCommand, r.bar, r.mapped, r.temporary,
        r.mhiVer, r.mhiStat, r.bhiOff, r.bhiEe, r.bhiStat, r.tcsrSoc, link.d1, link.lnk2);
    if (wrote < 0) {
        buf[0] = '\0';
        return 0U;
    }
    return static_cast<size_t>(wrote) >= n ? (n - 1U) : static_cast<size_t>(wrote);
}

} // namespace GaokunWifi
