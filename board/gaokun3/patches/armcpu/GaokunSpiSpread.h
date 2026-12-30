// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure integer GICv3 peripheral SPI E-cluster affinity policy for SC8280XP (gaokun3).
// Distributes high-frequency peripheral SPIs across online Cortex-A78C E-cores
// (MPIDR affinities 0x100, 0x200, 0x300) selected by topology/affinity rather than
// raw logical CPU index, so 7-core compacted fallback ([0, 0x200, 0x300, 0x400, ...])
// never routes peripheral SPIs onto Cortex-X1C P-cores (0x400..0x700).
#pragma once

#include <stdint.h>

namespace gaokun_spi {

constexpr uint32_t kFirstSpi      = 32u;
constexpr uint32_t kIpiSpiBase    = 1008u; // INTID 1008..1015: software SPI-IPI (never touch)
constexpr uint32_t kRscDrv2Spi    = 37u;   // GPU RSC DRV2 stays disabled/polled (never touch)
constexpr uint64_t kAffMask       = 0xff00ffffffULL;
constexpr uint64_t kECoreAff1     = 0x100ULL;
constexpr uint64_t kECoreAff2     = 0x200ULL;
constexpr uint64_t kECoreAff3     = 0x300ULL;

enum class Role : uint8_t {
    Boot = 0,        // cpu0 (0x000): platform/default low-rate & sleep-wake SPIs
    Gpu = 1,         // 0x100 (fallback 0x200/0x300): Adreno 690 exclusive GPU/GMU/SMMU SPIs
    Interactive = 2, // 0x200 (fallback 0x300/0x100): Cover USB, USB-C hosts, ADSP IPCC
    Dma = 3,         // 0x300 (fallback 0x200/0x100): WCN6855 Wi-Fi MSI, Iris VPU2
};

constexpr bool isProtected(uint32_t intid) {
    return intid < kFirstSpi || intid >= kIpiSpiBase || intid == kRscDrv2Spi;
}

constexpr Role classify(uint32_t intid) {
    if (isProtected(intid)) return Role::Boot;
    switch (intid) {
        // Adreno 690 GPU / GMU / GPU SMMU exclusive SPIs (gpu-exclusive.patch, excl. 37).
        case 332u:
        case 336u:
        case 337u:
        case 704u:
        case 705u:
        case 712u:
        case 713u:
            return Role::Gpu;
        // Interactive USB cover (165), TLMM summary/touch GPIO175 (240), ADSP IPCC (261), USB-C C0/C1 (835, 842).
        case 165u:
        case 240u:
        case 261u:
        case 835u:
        case 842u:
            return Role::Interactive;
        // High-throughput DMA: WCN6855 Wi-Fi MSI (32 + 141 = 173), Iris VPU2 (32 + 174 = 206).
        case 173u:
        case 206u:
            return Role::Dma;
        default:
            return Role::Boot;
    }
}

constexpr bool isSpreadEligible(uint32_t intid) {
    return classify(intid) != Role::Boot;
}

constexpr bool isSecondaryECoreAff(uint64_t aff, uint64_t bootAff) {
    const uint64_t cleanBoot = bootAff & kAffMask;
    const uint64_t clean = aff & kAffMask;
    return clean != cleanBoot &&
           (clean == kECoreAff1 || clean == kECoreAff2 || clean == kECoreAff3);
}

// Select the GICD_IROUTER affinity value for `intid` by matching online secondary
// E-cluster MPIDR affinities (0x100/0x200/0x300) rather than raw logical CPU indices.
// Never routes peripheral SPIs to P-cluster affinities (0x400..0x700), even under
// compacted 7-core numbering ([0, 0x200, 0x300, 0x400, ...], mask=0x7f).
inline uint64_t targetAffinity(uint32_t intid, bool enabled, uint32_t onlineMask,
                               const uint64_t cpuAff[8], uint64_t bootAff) {
    const uint64_t cleanBoot = bootAff & kAffMask;
    if (!enabled || !isSpreadEligible(intid)) return cleanBoot;

    uint64_t pref[3] = {0ULL, 0ULL, 0ULL};
    switch (classify(intid)) {
        case Role::Gpu:         pref[0] = kECoreAff1; pref[1] = kECoreAff2; pref[2] = kECoreAff3; break;
        case Role::Interactive: pref[0] = kECoreAff2; pref[1] = kECoreAff3; pref[2] = kECoreAff1; break;
        case Role::Dma:         pref[0] = kECoreAff3; pref[1] = kECoreAff2; pref[2] = kECoreAff1; break;
        case Role::Boot:
        default:
            return cleanBoot;
    }
    for (unsigned p = 0; p < 3u; ++p) {
        if (pref[p] == cleanBoot) continue;
        for (unsigned c = 0; c < 8u; ++c) {
            if ((onlineMask & (1u << c)) == 0u) continue;
            const uint64_t aff = cpuAff[c] & kAffMask;
            if (aff == pref[p]) return aff;
        }
    }
    return cleanBoot;
}

} // namespace gaokun_spi
