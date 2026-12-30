// SPDX-License-Identifier: GPL-2.0-only
#include <stdint.h>
#include <assert.h>
#include <stdio.h>
typedef uintptr_t UINTN;
typedef uint8_t UINT8;
typedef uint64_t UINT64;
enum {EfiReservedMemoryType = 0, EfiConventionalMemory = 7};
#define EFI_MEMORY_RUNTIME (UINT64_C(1)<<63)
typedef struct {
    uint32_t Type, pad;
    UINT64 PhysicalStart, VirtualStart, NumberOfPages, Attribute;
} EFI_MEMORY_DESCRIPTOR;
#include "../efi/adsp/GaokunAdspMap.h"

static void test_adsp(void) {
    struct {EFI_MEMORY_DESCRIPTOR d; UINT64 tail;} map[3]={
        {{.PhysicalStart=GK_ADSP_BASE+0x1000, .NumberOfPages=(GK_ADSP_SIZE>>12)-1}, 0},
        {{.PhysicalStart=GK_ADSP_BASE-0x2000, .NumberOfPages=3}, 0},
        {{.PhysicalStart=GK_ADSP_BASE+GK_ADSP_SIZE, .NumberOfPages=400, .Type=EfiConventionalMemory}, 0},
    };
    const UINTN stride=sizeof(map[0]);
#define VALID_ADSP() gk_adsp_reserved(map,sizeof(map),stride)
    assert(VALID_ADSP());
    assert(!gk_adsp_reserved(map,sizeof(map)-1,stride));
    assert(!gk_adsp_reserved(map,sizeof(map),0));
    assert(!gk_adsp_reserved((UINT8 *)map+1,sizeof(map),stride));
    assert(!gk_slpi_reserved(map,sizeof(map),stride));
    --map[1].d.NumberOfPages;
    assert(!VALID_ADSP());
    map[1].d.NumberOfPages+=2;
    assert(!VALID_ADSP());
    --map[1].d.NumberOfPages;
    map[1].d.Type=EfiConventionalMemory;
    assert(!VALID_ADSP());
    map[1].d.Type=0;
    map[0].d.Attribute=EFI_MEMORY_RUNTIME;
    assert(!VALID_ADSP());
    map[0].d.Attribute=0;
    assert(VALID_ADSP());
    map[2].d.Type=0; map[2].d.PhysicalStart=GK_ADSP_BASE+0x2000;
    assert(!VALID_ADSP());
    map[2].d.NumberOfPages=UINT64_MAX;
    assert(!VALID_ADSP());
#undef VALID_ADSP
}

static void test_slpi_and_coexistence(void) {
    // Disjointness invariant: ADSP [0x86c00000..0x88c00000) directly abuts SLPI [0x88c00000..0x8a100000).
    assert((UINT64)GK_ADSP_BASE + (UINT64)GK_ADSP_SIZE == (UINT64)GK_SLPI_BASE);
    assert(GK_SLPI_BASE == 0x88c00000u && GK_SLPI_SIZE == 0x01500000u);

    struct {EFI_MEMORY_DESCRIPTOR d; UINT64 tail;} map[4]={
        {{.PhysicalStart=GK_ADSP_BASE, .NumberOfPages=GK_ADSP_SIZE>>12, .Type=EfiReservedMemoryType}, 0},
        {{.PhysicalStart=GK_SLPI_BASE, .NumberOfPages=(GK_SLPI_SIZE>>12)-2, .Type=EfiReservedMemoryType}, 0},
        {{.PhysicalStart=GK_SLPI_BASE+GK_SLPI_SIZE-0x2000, .NumberOfPages=2, .Type=EfiReservedMemoryType}, 0},
        {{.PhysicalStart=GK_SLPI_BASE+GK_SLPI_SIZE, .NumberOfPages=512, .Type=EfiConventionalMemory}, 0},
    };
    const UINTN stride=sizeof(map[0]);
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(gk_slpi_reserved(map,sizeof(map),stride));

    // Corrupting SLPI must leave ADSP valid and fail only SLPI.
    map[2].d.Type=EfiConventionalMemory;
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(!gk_slpi_reserved(map,sizeof(map),stride));
    map[2].d.Type=EfiReservedMemoryType;

    // Runtime attribute on SLPI fails only SLPI.
    map[1].d.Attribute=EFI_MEMORY_RUNTIME;
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(!gk_slpi_reserved(map,sizeof(map),stride));
    map[1].d.Attribute=0;

    // 1-page gap inside SLPI fails only SLPI.
    --map[1].d.NumberOfPages;
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(!gk_slpi_reserved(map,sizeof(map),stride));
    ++map[1].d.NumberOfPages;

    // Overlapping SLPI descriptors fail only SLPI.
    ++map[1].d.NumberOfPages;
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(!gk_slpi_reserved(map,sizeof(map),stride));
    --map[1].d.NumberOfPages;

    // Bad base/size arguments to gk_region_reserved.
    assert(!gk_region_reserved(map,sizeof(map),stride,GK_SLPI_BASE,0));
    assert(!gk_region_reserved(map,sizeof(map),stride,GK_SLPI_BASE+1,GK_SLPI_SIZE));
    assert(!gk_region_reserved(map,sizeof(map),stride,GK_SLPI_BASE,GK_SLPI_SIZE+1));
    assert(!gk_region_reserved(map,sizeof(map),stride,~(UINT64)0xfff,0x2000));
    assert(gk_slpi_reserved(map,sizeof(map),stride));
}

static void test_nsp0_and_triple_coexistence(void) {
    // Exact contiguity & disjointness across ADSP + SLPI + NSP0 + GPU ZAP:
    //   ADSP [0x86c00000..0x88c00000) 32 MiB
    //   SLPI [0x88c00000..0x8a100000) 21 MiB
    //   NSP0 [0x8a100000..0x8bf00000) 30 MiB
    //   GPU  [0x8bf00000..0x8bf02000)  8 KiB
    assert(GK_NSP0_BASE == 0x8a100000u && GK_NSP0_SIZE == 0x01e00000u);
    assert(GK_GPU_ZAP_BASE == 0x8bf00000u);
    assert((UINT64)GK_ADSP_BASE + (UINT64)GK_ADSP_SIZE == (UINT64)GK_SLPI_BASE);
    assert((UINT64)GK_SLPI_BASE + (UINT64)GK_SLPI_SIZE == (UINT64)GK_NSP0_BASE);
    assert((UINT64)GK_NSP0_BASE + (UINT64)GK_NSP0_SIZE == (UINT64)GK_GPU_ZAP_BASE);

    struct {EFI_MEMORY_DESCRIPTOR d; UINT64 tail;} map[5]={
        {{.PhysicalStart=GK_ADSP_BASE, .NumberOfPages=GK_ADSP_SIZE>>12, .Type=EfiReservedMemoryType}, 0},
        {{.PhysicalStart=GK_SLPI_BASE, .NumberOfPages=GK_SLPI_SIZE>>12, .Type=EfiReservedMemoryType}, 0},
        {{.PhysicalStart=GK_NSP0_BASE, .NumberOfPages=(GK_NSP0_SIZE>>12)-4, .Type=EfiReservedMemoryType}, 0},
        {{.PhysicalStart=GK_NSP0_BASE+GK_NSP0_SIZE-0x4000, .NumberOfPages=4, .Type=EfiReservedMemoryType}, 0},
        {{.PhysicalStart=GK_GPU_ZAP_BASE, .NumberOfPages=2, .Type=EfiReservedMemoryType}, 0},
    };
    const UINTN stride=sizeof(map[0]);
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(gk_slpi_reserved(map,sizeof(map),stride));
    assert(gk_nsp0_reserved(map,sizeof(map),stride));

    // Corrupting NSP0 type must fail ONLY NSP0 (ADSP & SLPI stay valid).
    map[3].d.Type=EfiConventionalMemory;
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(gk_slpi_reserved(map,sizeof(map),stride));
    assert(!gk_nsp0_reserved(map,sizeof(map),stride));
    map[3].d.Type=EfiReservedMemoryType;

    // Runtime attribute on NSP0 fails ONLY NSP0.
    map[2].d.Attribute=EFI_MEMORY_RUNTIME;
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(gk_slpi_reserved(map,sizeof(map),stride));
    assert(!gk_nsp0_reserved(map,sizeof(map),stride));
    map[2].d.Attribute=0;

    // 1-page gap inside NSP0 fails ONLY NSP0.
    --map[2].d.NumberOfPages;
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(gk_slpi_reserved(map,sizeof(map),stride));
    assert(!gk_nsp0_reserved(map,sizeof(map),stride));
    ++map[2].d.NumberOfPages;

    // Overlapping NSP0 descriptors fail ONLY NSP0.
    ++map[2].d.NumberOfPages;
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(gk_slpi_reserved(map,sizeof(map),stride));
    assert(!gk_nsp0_reserved(map,sizeof(map),stride));
    --map[2].d.NumberOfPages;

    // GPU ZAP descriptor encroaching 1 page below 0x8bf00000 fails ONLY NSP0.
    map[4].d.PhysicalStart=GK_GPU_ZAP_BASE-0x1000;
    assert(gk_adsp_reserved(map,sizeof(map),stride));
    assert(gk_slpi_reserved(map,sizeof(map),stride));
    assert(!gk_nsp0_reserved(map,sizeof(map),stride));
    map[4].d.PhysicalStart=GK_GPU_ZAP_BASE;

    assert(gk_nsp0_reserved(map,sizeof(map),stride));
}

int main(void) {
    test_adsp();
    test_slpi_and_coexistence();
    test_nsp0_and_triple_coexistence();
    puts("PASS ADSP+SLPI+NSP0 reserved memory, disjointness, gaps, aliases and malformed descriptors");
    return 0;
}
