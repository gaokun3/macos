// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <string.h>

// PCIe SMMUv3 only. The A690's MMU-500 is a different device.
// The caller owns four 16 KiB table pages, distinct from all queue pages.
namespace GkPcie {
constexpr uint32_t Iova = 0x90000000;
constexpr unsigned Pages = 13;
constexpr unsigned TableSize = 0x10000;
struct Profile {
    uint32_t sid;
    unsigned sidBits;
    bool disableStall;
};
constexpr Profile Virt{4U << 3, 16, false};
// D30 prepareSmmu stores L1[4104 / 8] and STE[0]. PCIe2A RID 01:00.0.
// The physical controller is not touched. STALL_MODEL=0 needs S1STALLD.
constexpr Profile d30(bool stallModelZero) { return {0x20100, 19, stallModelZero}; }
constexpr unsigned Stream = 0x4000, Context = 0x8000, Cmd = 0x9000, Event = 0xa000;
constexpr unsigned L1 = 0xb000, L2 = 0xc000, L3 = 0xd000;
constexpr uint32_t config(Profile p) { return (1U << 16) | (8U << 6) | p.sidBits; }
inline bool make(uint64_t *t, uint64_t pa, const uint64_t *dma, Profile p) {
    constexpr uint64_t limit = 1ULL << 36;
    if (!t || !dma || !pa || (pa & 16383) || pa > limit - TableSize || p.sidBits < 9 ||
        p.sidBits > 19 || p.sid >= (1U << p.sidBits))
        return false;
    for (unsigned i = 0; i < Pages; ++i) {
        if (!dma[i] || (dma[i] & 4095) || dma[i] >= limit ||
            (dma[i] >= pa && dma[i] < pa + TableSize))
            return false;
        for (unsigned j = 0; j < i; ++j)
            if (dma[j] == dma[i])
                return false;
    }
    memset(t, 0, TableSize);
    // One L2 stream table. Every stream except this endpoint faults.
    t[p.sid >> 8] = (pa + Stream) | 9;
    auto *ste = t + Stream / 8 + (p.sid & 255) * 8;
    ste[0] = (pa + Context) | 11;
    ste[1] = 0xd6 | (p.disableStall ? 1ULL << 27 : 0);
    auto *cd = t + Context / 8;
    // ASID 1, ASET, A/R, AArch64, 36-bit PA, EPD1, T0SZ=32, TG0=4 KiB.
    cd[0] = 0x0001e201c0003520ULL;
    cd[1] = pa + L1;
    cd[3] = 0xff;
    t[L1 / 8 + (Iova >> 30)] = (pa + L2) | 3;
    t[L2 / 8 + ((Iova >> 21) & 511)] = (pa + L3) | 3;
    static_assert(((Iova >> 12) & 511) == 0);
    for (unsigned i = 0; i < Pages; ++i) {
        // The controller only reads submission queues 0 and 3. No peer DMA.
        const bool sq = i == 0 || i == 3;
        t[L3 / 8 + i] = dma[i] | 0x0060000000000f43ULL | (sq ? 0x80 : 0);
    }
    // CFGI_ALL, SYNC, TLBI_NSNH_ALL, SYNC. Poll CMDQ_CONS for all four.
    auto *cmd = t + Cmd / 8;
    cmd[0] = 4;
    cmd[1] = 31;
    cmd[2] = 0x46;
    cmd[4] = 0x30;
    cmd[6] = 0x46;
    return true;
}
} // namespace GkPcie
