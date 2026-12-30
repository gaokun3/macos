// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Gaokun3 macOS contributors
//
// Host regression tests for GaokunNvme::probe() controller detection, version
// gating, firmware profile checks, and Identify VID matching.

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <unordered_map>

#define GK3_SHARED_APFS 1
#include "../board/gaokun3/native/GaokunNvme.h"

namespace GaokunNvme {
bool sharedMutable(uint64_t, uint64_t, uint64_t) { return false; }
} // namespace GaokunNvme

namespace {

struct MockBus {
    uint32_t mappedBase = 0;
    uint32_t pciId = 0x1001126fU;
    uint32_t pciClassRev = 0x01080200U;
    uint32_t pciCommand = 0x0006U;
    uint32_t pciBar0 = 0x3de00004U;
    uint32_t pciBar1 = 0x00000000U;

    uint32_t capLo = 0x000f00ffU;
    uint32_t capHi = 0x00000020U;
    uint32_t vs = 0x00010300U;
    uint32_t cc = 0x00460001U;
    uint32_t csts = 0x00000001U;
    uint32_t aqa = 0x00010001U;
    uint64_t asq = 0x90000000ULL;
    uint64_t acq = 0x90001000ULL;

    bool mapPermanentMemAtu = false;
    bool runIdentifyCalled = false;
    uint8_t flbas = 0, nlbaf = 0;
    unsigned identifyCount = 0;
    uint16_t identifyVidOverride = 0;
    bool useIdentifyVidOverride = false;
    char identifySerial[20] = {'S','N','1','2','3','4','5','6','7','8',' ',' ',' ',' ',' ',' ',' ',' ',' ',' '};
    char identifyFirmware[8] = {'F','W','0','1','2','A',' ',' '};

    std::unordered_map<uint32_t, uint32_t> dbiRegs;
    uint32_t pages[6 * 1024] = {};

    MockBus() {
        dbiRegs[0x0004] = 0x0006U;        // Bridge command: Memory + Bus Master
        dbiRegs[0x0008] = 0x06040000U;    // PCI-to-PCI bridge
        dbiRegs[0x0018] = 0x00010100U;    // Secondary bus 1, subordinate 1
        dbiRegs[0x0020] = 0x3df03c30U;    // Bridge memory window 0x3c300000..0x3dffffff
        dbiRegs[0x0080] = 0x00440000U;    // Link status: x4 Gen4
        dbiRegs[0x0728] = 0x00000011U;    // LTSSM L0
        dbiRegs[0x072c] = 0x00000010U;    // Link up

        // Outbound ATU 0 disabled (available for temporaryProbe);
        // Outbound ATU 1: CFG0 window at kCfg -> bus 1 dev 0 fn 0
        dbiRegs[0x1200 + 0x00] = 4U;
        dbiRegs[0x1200 + 0x04] = GaokunNvme::kOn;
        dbiRegs[0x1200 + 0x08] = GaokunNvme::kCfg;
        dbiRegs[0x1200 + 0x0c] = 0U;
        dbiRegs[0x1200 + 0x10] = GaokunNvme::kCfg + 0x0fffU;
        dbiRegs[0x1200 + 0x14] = 1U << 24;
        dbiRegs[0x1200 + 0x18] = 0U;
    }

    bool map(uint64_t base, uint32_t) {
        mappedBase = static_cast<uint32_t>(base);
        return true;
    }

    bool enabled(bool want) {
        const bool isOn = (dbiRegs[0x1004] & GaokunNvme::kOn) != 0;
        return isOn == want;
    }

    void sync(void *, size_t) {}
    void pause() {}
    void spin() {}

    uint32_t read(uint32_t off) {
        if (mappedBase == 0x0f180000U) return 0U;
        if (mappedBase == 0x0019d000U) {
            if (off == 0) return 0U;
            if (off == 4) return GaokunNvme::kOn;
            return 0U;
        }
        if (mappedBase == GaokunNvme::kDbi) {
            if (mapPermanentMemAtu && off >= 0x1400 && off < 0x1420) {
                switch (off - 0x1400) {
                case 0x00: return 0U;
                case 0x04: return GaokunNvme::kOn;
                case 0x08: return 0x3de00000U;
                case 0x0c: return 0U;
                case 0x10: return 0x3de0ffffU;
                case 0x14: return 0x3de00000U;
                case 0x18: return 0U;
                default: return 0U;
                }
            }
            auto it = dbiRegs.find(off);
            return it == dbiRegs.end() ? 0U : it->second;
        }
        if (mappedBase == GaokunNvme::kCfg) {
            switch (off) {
            case 0x00: return pciId;
            case 0x04: return pciCommand;
            case 0x08: return pciClassRev;
            case 0x10: return pciBar0;
            case 0x14: return pciBar1;
            default: return 0U;
            }
        }
        // NVMe controller MMIO registers
        switch (off) {
        case 0x00: return capLo;
        case 0x04: return capHi;
        case 0x08: return vs;
        case 0x14: return cc;
        case 0x1c: return csts;
        case 0x24: return aqa;
        case 0x28: return static_cast<uint32_t>(asq);
        case 0x2c: return static_cast<uint32_t>(asq >> 32);
        case 0x30: return static_cast<uint32_t>(acq);
        case 0x34: return static_cast<uint32_t>(acq >> 32);
        default: return 0U;
        }
    }

    void write(uint32_t off, uint32_t value) {
        if (mappedBase == GaokunNvme::kDbi) {
            dbiRegs[off] = value;
            return;
        }
        switch (off) {
        case 0x14:
            cc = value;
            if (value & (1U << 14)) {
                csts = (csts & ~12U) | 8U;
            } else if (value & 1U) {
                csts = 1U;
            } else {
                csts = 0U;
            }
            break;
        case 0x24: aqa = value; break;
        case 0x28: asq = (asq & 0xffffffff00000000ULL) | value; break;
        case 0x2c: asq = (asq & 0x00000000ffffffffULL) | (uint64_t(value) << 32); break;
        case 0x30: acq = (acq & 0xffffffff00000000ULL) | value; break;
        case 0x34: acq = (acq & 0x00000000ffffffffULL) | (uint64_t(value) << 32); break;
        case 0x1000: {
            // Admin submission queue doorbell: complete Identify command synchronously
            assert(value >= 1 && value <= 3);
            const unsigned n = value - 1;
            const uint32_t *sq = pages + 16 * n;
            assert((sq[0] & 255U) == 6U && sq[10] == (n==0 ? 1U : n==1 ? 2U : 0U));
            assert(n != 1 || vs >= 0x10100U);
            ++identifyCount;
            uint32_t *cq = pages + 1024 + 4 * n;
            uint32_t *data = pages + 2048;
            memset(data, 0, 4096);
            if (n == 0) {
                const uint16_t vid = useIdentifyVidOverride
                    ? identifyVidOverride
                    : static_cast<uint16_t>(pciId & 0xffffU);
                data[0] = vid;
                memcpy(reinterpret_cast<uint8_t *>(data) + 4, identifySerial, 20);
                memcpy(reinterpret_cast<uint8_t *>(data) + 24, "Mock NVMe Controller                    ", 40);
                memcpy(reinterpret_cast<uint8_t *>(data) + 64, identifyFirmware, 8);
                data[129] = 1U;
            } else if (n == 1) {
                data[0] = 1U; // NSID 1
            } else {
                data[0] = 1048576U; // 512 MiB
                data[1] = 0U;
                auto *bytes = reinterpret_cast<uint8_t *>(data);
                bytes[25] = nlbaf;
                bytes[26] = flbas;
                bytes[130] = 9;
                bytes[130 + 4 * 16] = 12;
                bytes[130 + 4 * 32] = 12;
                bytes[130 + 4 * 63] = 12;
            }
            cq[0] = 0;
            cq[1] = 0;
            cq[2] = 0;
            cq[3] = 0x10000U | (sq[0] >> 16);
            break;
        }
        default: break;
        }
    }

    const char *runIdentify(GaokunNvme::Report &r) {
        runIdentifyCalled = true;
        for (unsigned i = 0; i < 6; ++i) r.dma[i] = 0xa0000000ULL + uint64_t(i) * 4096ULL;
        return GaokunNvme::identify(*this, r, pages, nullptr);
    }
};

const char *runProbe(MockBus &bus, GaokunNvme::Report &r) {
    MockBus dbi = bus;
    r.identify = true;
    const char *res = GaokunNvme::probe(bus, r, &dbi);
    return res;
}

void testAcceptedControllers() {
    // 1. Factory Silicon Motion 126f:1001, NVMe 1.3
    {
        MockBus bus;
        GaokunNvme::Report r = {};
        const char *res = runProbe(bus, r);
        assert(strcmp(res, "identified") == 0);
        assert(bus.runIdentifyCalled);
        assert(r.id == 0x1001126fU);
        assert(r.version == 0x00010300U);
        assert(r.sector == 512U);
        assert(r.blocks == 1048576ULL);
        assert(strcmp(r.model, "Mock NVMe Controller") == 0);
        assert(strcmp(r.serial, "SN12345678") == 0);
        assert(strcmp(r.firmware, "FW012A") == 0);
    }

    // 1b. Non-printable control bytes in Identify SN/FR sanitize to spaces and trim cleanly.
    {
        MockBus bus;
        memset(bus.identifySerial, 0x00, sizeof(bus.identifySerial));
        memcpy(bus.identifySerial, "GK3\x01\x7f" "99", 7);
        memset(bus.identifyFirmware, ' ', sizeof(bus.identifyFirmware));
        GaokunNvme::Report r = {};
        const char *res = runProbe(bus, r);
        assert(strcmp(res, "identified") == 0);
        assert(strcmp(r.serial, "GK3  99") == 0);
        assert(strcmp(r.firmware, "") == 0);
    }

    // 2. Alternate OEM NVMe (Samsung 144d:a80a), NVMe 1.4
    {
        MockBus bus;
        bus.pciId = 0xa80a144dU;
        bus.vs = 0x00010400U;
        GaokunNvme::Report r = {};
        const char *res = runProbe(bus, r);
        assert(strcmp(res, "identified") == 0);
        assert(bus.runIdentifyCalled);
        assert(r.id == 0xa80a144dU);
        assert(r.version == 0x00010400U);
    }

    // 3. Third OEM NVMe (YMTC 1e49:0071), NVMe 2.0
    {
        MockBus bus;
        bus.pciId = 0x00711e49U;
        bus.vs = 0x00020000U;
        GaokunNvme::Report r = {};
        const char *res = runProbe(bus, r);
        assert(strcmp(res, "identified") == 0);
        assert(bus.runIdentifyCalled);
        assert(r.id == 0x00711e49U);
        assert(r.version == 0x00020000U);
    }

    // 4. Minimum version with active namespace list support.
    {
        MockBus bus;
        bus.pciId = 0x501715b7U;
        bus.vs = 0x00010100U;
        GaokunNvme::Report r = {};
        const char *res = runProbe(bus, r);
        assert(strcmp(res, "identified") == 0 && bus.identifyCount == 3);
        assert(bus.runIdentifyCalled);
    }
}

void testExtendedFormats() {
    for (unsigned id : {16U, 32U, 63U}) {
        MockBus bus;
        bus.vs = 0x20000U;
        bus.flbas = (id & 15) | ((id & 48) << 1);
        bus.nlbaf = id;
        GaokunNvme::Report r{};
        assert(!strcmp(runProbe(bus, r), "identified"));
        assert(r.sector == 4096 && bus.identifyCount == 3);
        assert(!strcmp(GaokunNvme::createIoQueues(bus, r, bus.pages), "io-format"));
        // Never fall back to a valid but different lower-numbered format.
        MockBus invalid;
        invalid.vs = bus.vs;
        invalid.flbas = bus.flbas;
        invalid.nlbaf = id - 1;
        GaokunNvme::Report bad{};
        assert(!strcmp(runProbe(invalid, bad), "bad-ns") && !bad.sector);
    }
}

void testInvalidIdAndClassRejections() {
    const uint32_t badIds[] = {0x00000000U, 0x10010000U, 0x0000ffffU, 0xffffffffU, 0xffff126fU};
    for (uint32_t id : badIds) {
        MockBus bus;
        bus.pciId = id;
        GaokunNvme::Report r = {};
        const char *res = runProbe(bus, r);
        assert(strcmp(res, "absent") == 0);
        assert(!bus.runIdentifyCalled);
    }

    const uint32_t badClasses[] = {0x01080100U, 0x01060100U, 0x01018000U, 0x02800000U};
    for (uint32_t cls : badClasses) {
        MockBus bus;
        bus.pciClassRev = cls;
        GaokunNvme::Report r = {};
        const char *res = runProbe(bus, r);
        assert(strcmp(res, "class") == 0);
        assert(!bus.runIdentifyCalled);
    }
}

void testVersionAndProfileRejections() {
    // 0 and UINT32_MAX rejected before profile check
    for (uint32_t badVs : {0x00000000U, 0xffffffffU}) {
        MockBus bus;
        bus.vs = badVs;
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "invalid") == 0);
        assert(!bus.runIdentifyCalled);
    }

    // Reject versions that do not support Identify Active Namespace List.
    for (uint32_t vs : {0x0000ff00U, 0x00010000U, 0x000100ffU}) {
        MockBus bus;
        bus.vs = vs;
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "profile") == 0);
        assert(!bus.runIdentifyCalled);
    }

    // Controller state and firmware profile checks still enforced
    {
        MockBus bus;
        bus.cc = 0x00460000U; // EN=0 while RDY=1 -> transition
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "transition") == 0);
    }
    {
        MockBus bus;
        bus.cc = 0x00460000U;
        bus.csts = 0x00000000U; // EN=0 and RDY=0 -> disabled
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "disabled") == 0);
    }
    {
        MockBus bus;
        bus.cc = 0x00460081U; // Non-zero MPS -> profile mismatch
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "profile") == 0);
    }
    {
        MockBus bus;
        bus.aqa = 0x000f000fU; // Not firmware's 0x10001
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "profile") == 0);
    }
    {
        MockBus bus;
        bus.capHi = 0x00000021U; // Non-zero DSTRD
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "profile") == 0);
    }
    {
        MockBus bus;
        bus.capLo = 0x000f000eU; // MQES < 15
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "profile") == 0);
    }
    {
        MockBus bus;
        bus.pciCommand = 0x0002U; // Bus Master disabled
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "profile") == 0);
    }
    {
        MockBus bus;
        bus.mapPermanentMemAtu = true; // Not temporary 0x3de00000 ATU
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "profile") == 0);
    }

    // Identify Controller VID mismatch rejected
    {
        MockBus bus;
        bus.pciId = 0xa80a144dU;
        bus.useIdentifyVidOverride = true;
        bus.identifyVidOverride = 0x126fU;
        GaokunNvme::Report r = {};
        assert(strcmp(runProbe(bus, r), "bad-id") == 0);
    }
}

} // namespace

int main() {
    testAcceptedControllers();
    testExtendedFormats();
    testInvalidIdAndClassRejections();
    testVersionAndProfileRejections();
    std::puts("gaokun_nvme_probe_host: PASS");
    return 0;
}
