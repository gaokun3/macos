// SPDX-License-Identifier: GPL-2.0-only
// sc8280xp.dtsi pil_adsp_mem, pil_slpi_mem & pil_nsp0_mem. No guesses about unnamed holes or RAM.
#pragma once
#define GK_ADSP_BASE    0x86c00000u
#define GK_ADSP_SIZE    0x02000000u
#define GK_SLPI_BASE    0x88c00000u
#define GK_SLPI_SIZE    0x01500000u
#define GK_NSP0_BASE    0x8a100000u
#define GK_NSP0_SIZE    0x01e00000u
#define GK_GPU_ZAP_BASE 0x8bf00000u

_Static_assert((UINT64)GK_ADSP_BASE + (UINT64)GK_ADSP_SIZE == (UINT64)GK_SLPI_BASE,
               "ADSP and SLPI carveouts must be contiguous and disjoint");
_Static_assert((UINT64)GK_SLPI_BASE + (UINT64)GK_SLPI_SIZE == (UINT64)GK_NSP0_BASE,
               "SLPI and NSP0 carveouts must be contiguous and disjoint");
_Static_assert((UINT64)GK_NSP0_BASE + (UINT64)GK_NSP0_SIZE == (UINT64)GK_GPU_ZAP_BASE,
               "NSP0 carveout must abut pil_gpu_mem without overlap");

static inline int gk_region_reserved(const void *map, UINTN bytes, UINTN stride,
                                     UINT64 base, UINT64 size)
{
    if (!map || ((UINTN)map & 7) || stride < sizeof(EFI_MEMORY_DESCRIPTOR) || stride > 1024 ||
        (stride & 7) || bytes % stride || !bytes || bytes / stride > 4096 ||
        !size || (base & 4095) || (size & 4095) || base > (~(UINT64)0 - size)) return 0;
    const UINT64 last = base + size;
    UINT64 coverage = 0;
    // Firmware descriptors need not be sorted. Reject overlapping areas
    // (including a nested reservation), runtime regions and usable RAM.
    for (UINTN i = 0; i < bytes; i += stride) {
        const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)((const UINT8 *)map + i);
        if (!d->NumberOfPages || (d->PhysicalStart & 4095) ||
            d->NumberOfPages > ((~(UINT64)0 - d->PhysicalStart) >> 12)) return 0;
        const UINT64 end = d->PhysicalStart + (d->NumberOfPages << 12);
        if (end <= base || d->PhysicalStart >= last) continue;
        if (d->Type != EfiReservedMemoryType || (d->Attribute & EFI_MEMORY_RUNTIME)) return 0;
        const UINT64 lo = d->PhysicalStart < base ? base : d->PhysicalStart;
        const UINT64 hi = end > last ? last : end;
        for (UINTN j = 0; j < i; j += stride) {
            const EFI_MEMORY_DESCRIPTOR *p = (const EFI_MEMORY_DESCRIPTOR *)((const UINT8 *)map + j);
            if (p->PhysicalStart < hi && p->PhysicalStart + (p->NumberOfPages << 12) > lo) return 0;
        }
        coverage += hi - lo;
    }
    return coverage == size;
}

static inline int gk_adsp_reserved(const void *map, UINTN bytes, UINTN stride)
{
    return gk_region_reserved(map, bytes, stride, GK_ADSP_BASE, GK_ADSP_SIZE);
}

static inline int gk_slpi_reserved(const void *map, UINTN bytes, UINTN stride)
{
    return gk_region_reserved(map, bytes, stride, GK_SLPI_BASE, GK_SLPI_SIZE);
}

static inline int gk_nsp0_reserved(const void *map, UINTN bytes, UINTN stride)
{
    return gk_region_reserved(map, bytes, stride, GK_NSP0_BASE, GK_NSP0_SIZE);
}
