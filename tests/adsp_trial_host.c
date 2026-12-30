// SPDX-License-Identifier: GPL-2.0-only
// Host ASan+UBSan harness compiling the real efi/adsp/AdspTrial.c in all seven
// non-empty build modes of (GK_HAS_ADSP, GK_HAS_SLPI, GK_HAS_NSP0) against mock UEFI + qebspil.
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GK_ADSP_TRIAL_HOST_TEST 1

typedef uint8_t UINT8;
typedef uint16_t UINT16;
typedef uint16_t CHAR16;
typedef uint32_t UINT32;
typedef uint64_t UINT64;
typedef uintptr_t UINTN;
typedef intptr_t INTN;
typedef uint8_t BOOLEAN;
typedef void VOID;
typedef void *EFI_HANDLE;
typedef void *EFI_EVENT;
typedef UINT64 EFI_PHYSICAL_ADDRESS;
typedef UINTN EFI_STATUS;

#define EFIAPI
#define TRUE 1
#define FALSE 0
#define ARRAY_SIZE(x) (sizeof(x) / sizeof((x)[0]))
#define EFI_PAGE_SIZE 4096u
#define EFI_MEMORY_DESCRIPTOR_VERSION 1u
#define EFI_MEMORY_RUNTIME (UINT64_C(1) << 63)

enum { EfiReservedMemoryType = 0, EfiLoaderData = 2, EfiConventionalMemory = 7 };
enum { AllocateAnyPages = 0 };

#define EFI_SUCCESS             ((EFI_STATUS)0)
#define EFI_ERR(n)              ((EFI_STATUS)(0x8000000000000000ULL | (UINT64)(n)))
#define EFI_LOAD_ERROR          EFI_ERR(1)
#define EFI_INVALID_PARAMETER   EFI_ERR(2)
#define EFI_UNSUPPORTED         EFI_ERR(3)
#define EFI_BUFFER_TOO_SMALL    EFI_ERR(5)
#define EFI_OUT_OF_RESOURCES    EFI_ERR(9)
#define EFI_DEVICE_ERROR        EFI_ERR(7)
#define EFI_ALREADY_STARTED     EFI_ERR(20)
#define EFI_ERROR(s)            (((int64_t)(s)) < 0)

typedef struct {
    UINT32 Data1;
    UINT16 Data2;
    UINT16 Data3;
    UINT8 Data4[8];
} EFI_GUID;

typedef struct {
    UINT32 Type;
    UINT32 Pad;
    UINT64 PhysicalStart;
    UINT64 VirtualStart;
    UINT64 NumberOfPages;
    UINT64 Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef struct {
    EFI_GUID VendorGuid;
    VOID *VendorTable;
} EFI_CONFIGURATION_TABLE;

typedef struct {
    EFI_HANDLE DeviceHandle;
    VOID *LoadOptions;
    UINT32 LoadOptionsSize;
} EFI_LOADED_IMAGE_PROTOCOL;

#define UNIXNU_LOADER_REVISION   1u
#define UNIXNU_LOADER_REVISION_1 2u
#define UNIXNU_LOADER_PROTOCOL_GUID {0x11111111,0x2222,0x3333,{0,1,2,3,4,5,6,7}}
#define EFI_DTB_TABLE_GUID          {0xb1b621d5,0xf19c,0x41a5,{0x83,0x0b,0xd9,0x15,0x2c,0x69,0xaa,0xe0}}
#define EFI_LOADED_IMAGE_PROTOCOL_GUID {0x5b1b31a1,0x9562,0x11d2,{0x8e,0x3f,0x00,0xa0,0xc9,0x69,0x72,0x3b}}

typedef struct {
    EFI_HANDLE Volume;
    CHAR16 *KernelPath;
    CHAR16 *BootArgs;
} UNIXNU_LOADER_BOOT_REQUEST;

typedef struct UNIXNU_LOADER_PROTOCOL {
    UINT32 Revision;
    EFI_STATUS (EFIAPI *Boot)(struct UNIXNU_LOADER_PROTOCOL *self, UNIXNU_LOADER_BOOT_REQUEST *req);
} UNIXNU_LOADER_PROTOCOL;

typedef struct {
    EFI_STATUS (*GetMemoryMap)(UINTN *size, EFI_MEMORY_DESCRIPTOR *map, UINTN *key, UINTN *stride, UINT32 *ver);
    EFI_STATUS (*AllocatePool)(int type, UINTN size, VOID **out);
    EFI_STATUS (*FreePool)(VOID *p);
    EFI_STATUS (*AllocatePages)(int alloc_type, int mem_type, UINTN pages, EFI_PHYSICAL_ADDRESS *addr);
    EFI_STATUS (*FreePages)(EFI_PHYSICAL_ADDRESS addr, UINTN pages);
    EFI_STATUS (*HandleProtocol)(EFI_HANDLE h, EFI_GUID *guid, VOID **out);
    EFI_STATUS (*LocateProtocol)(EFI_GUID *guid, VOID *reg, VOID **out);
    EFI_STATUS (*CloseEvent)(EFI_EVENT ev);
    VOID (*CopyMem)(VOID *dst, VOID *src, UINTN n);
    VOID (*SetMem)(VOID *dst, UINTN n, UINT8 val);
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_BOOT_SERVICES *BootServices;
    UINTN NumberOfTableEntries;
    EFI_CONFIGURATION_TABLE *ConfigurationTable;
} EFI_SYSTEM_TABLE;

/* ---- Mock qebspil types (matching stephan-gh/qebspil@8e4d9e67) ---- */
enum pil_component { PIL_DTB, PIL_MAIN, PIL_COMPONENTS };
struct pil_id { UINT8 full; UINT8 lite; };
struct pil_type { const char *compatible; struct pil_id id[PIL_COMPONENTS]; };
struct pil_fw { VOID *elf_data; UINTN elf_size; EFI_PHYSICAL_ADDRESS metadata; UINT32 mem_addr; UINT32 mem_size; };
struct pil { const struct pil_type *type; struct pil_fw fw[PIL_COMPONENTS]; };
typedef EFI_STATUS (*event_callback_fn)(void);

/* ---- Mock state ---- */
#define MAX_PIL_NUM 4
static struct pil gMockSlots[MAX_PIL_NUM];
static const struct pil_type gTypeAdsp = { "qcom,sc8280xp-adsp-pas", {{0,0}, {1,0}} };
static const struct pil_type gTypeSlpi = { "qcom,sc8280xp-slpi-pas", {{0,0}, {12,0}} };
static const struct pil_type gTypeNsp0 = { "qcom,sc8280xp-nsp0-pas", {{0,0}, {18,0}} };

static EFI_BOOT_SERVICES *BS;
static EFI_MEMORY_DESCRIPTOR gMockMap[5];
static UINTN gMockMapCount;
static EFI_LOADED_IMAGE_PROTOCOL gMockLoaded;
static UNIXNU_LOADER_PROTOCOL gMockLoader;
static EFI_CONFIGURATION_TABLE gMockTables[1];
static EFI_SYSTEM_TABLE gMockSystem;

static int gScmInitCalls;
static int gFailScmInit;
static int gFailFwCheckPas;
static int gFailAllocPagesAt;
static int gAllocPagesCount;
static int gPagesAllocated;
static int gPagesFreed;
static int gFailPilPreparePas;
static int gFailEbsReg;
static int gEbsCloseCount;
static int gBootCalls;
static int gFireEbsInBoot;
static EFI_STATUS gBootReturn;
static event_callback_fn gEbsFn;
static int gFinishedCount;
static UINT8 gFinishedPas[MAX_PIL_NUM];
static UINT32 gFinishedBase[MAX_PIL_NUM];
static UINT32 gFinishedSize[MAX_PIL_NUM];
static char gLastBootArgs[1024];

static VOID CopyMem_1(VOID *dst, VOID *src, UINTN n) { memmove(dst, src, n); }
static VOID ZeroMem(VOID *dst, UINTN n) { memset(dst, 0, n); }
static INTN CompareMem(const VOID *l, const VOID *r, UINTN n) { return memcmp(l, r, n); }
static EFI_STATUS LibLocateProtocol(EFI_GUID *guid, VOID **out) { return BS->LocateProtocol(guid, NULL, out); }

static const struct pil_type *pil_types_find(const char *compat) {
    if (strcmp(compat, "qcom,sc8280xp-adsp-pas") == 0) return &gTypeAdsp;
    if (strcmp(compat, "qcom,sc8280xp-slpi-pas") == 0) return &gTypeSlpi;
    if (strcmp(compat, "qcom,sc8280xp-nsp0-pas") == 0) return &gTypeNsp0;
    return NULL;
}
static EFI_STATUS scm_init(void) {
    gScmInitCalls++;
    return gFailScmInit ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}
static struct pil *pil_alloc(const struct pil_type *type) {
    for (UINTN i = 0; i < MAX_PIL_NUM; ++i) {
        if (gMockSlots[i].type) {
            if (gMockSlots[i].type == type) return NULL;
            continue;
        }
        gMockSlots[i].type = type;
        return &gMockSlots[i];
    }
    return NULL;
}
static EFI_STATUS fw_check(const struct pil_fw *fw) {
    UINT8 pas = (fw->mem_addr == 0x86c00000u) ? 1 : ((fw->mem_addr == 0x88c00000u) ? 12 : 18);
    return (gFailFwCheckPas == pas) ? EFI_LOAD_ERROR : EFI_SUCCESS;
}
static EFI_STATUS pil_prepare(struct pil *pil) {
    return (gFailPilPreparePas == pil->type->id[PIL_MAIN].full) ? EFI_DEVICE_ERROR : EFI_SUCCESS;
}
static EFI_STATUS event_register_late_ebs_callback(EFI_EVENT *ev, event_callback_fn fn) {
    if (gFailEbsReg) return EFI_OUT_OF_RESOURCES;
    gEbsFn = fn;
    *ev = (EFI_EVENT)(uintptr_t)0xfeedfaceu;
    return EFI_SUCCESS;
}
static EFI_STATUS pil_finish_all(void) {
    /* Mirrors stephan-gh/qebspil src/pil.c: stops at first NULL type! */
    EFI_STATUS found = EFI_LOAD_ERROR;
    for (UINTN i = 0; i < MAX_PIL_NUM; ++i) {
        if (!gMockSlots[i].type) break;
        gFinishedPas[gFinishedCount] = gMockSlots[i].type->id[PIL_MAIN].full;
        gFinishedBase[gFinishedCount] = gMockSlots[i].fw[PIL_MAIN].mem_addr;
        gFinishedSize[gFinishedCount] = gMockSlots[i].fw[PIL_MAIN].mem_size;
        gFinishedCount++;
        found = EFI_SUCCESS;
    }
    return found;
}

/* Fake firmware symbols with exact byte spans via static buffers (adjustable for size-mismatch tests) */
#if GK_HAS_ADSP
static UINT8 gFakeAdsp[12950508u];
static const UINT8 *gAdspFirmware = gFakeAdsp;
static const UINT8 *gAdspFirmwareEnd = gFakeAdsp + sizeof(gFakeAdsp);
#endif
#if GK_HAS_SLPI
static UINT8 gFakeSlpi[6270976u];
static const UINT8 *gSlpiFirmware = gFakeSlpi;
static const UINT8 *gSlpiFirmwareEnd = gFakeSlpi + sizeof(gFakeSlpi);
#endif
#if GK_HAS_NSP0
static UINT8 gFakeNsp0[3571712u];
static const UINT8 *gNsp0Firmware = gFakeNsp0;
static const UINT8 *gNsp0FirmwareEnd = gFakeNsp0 + sizeof(gFakeNsp0);
#endif

/* Include the real production AdspTrial.c with dummy headers satisfied above */
#define _EFI_H_
#include "../efi/adsp/GaokunAdspMap.h"

/* Satisfy AdspTrial.c's includes using local stub headers via -I<tmpdir> */
#include "../efi/adsp/AdspTrial.c"

static EFI_STATUS mock_get_mem_map(UINTN *size, EFI_MEMORY_DESCRIPTOR *map, UINTN *key, UINTN *stride, UINT32 *ver) {
    UINTN need = gMockMapCount * sizeof(EFI_MEMORY_DESCRIPTOR);
    *stride = sizeof(EFI_MEMORY_DESCRIPTOR);
    *ver = EFI_MEMORY_DESCRIPTOR_VERSION;
    *key = 1;
    if (!map || *size < need) { *size = need; return EFI_BUFFER_TOO_SMALL; }
    memcpy(map, gMockMap, need);
    *size = need;
    return EFI_SUCCESS;
}
static EFI_STATUS mock_alloc_pool(int type, UINTN size, VOID **out) {
    (void)type; *out = calloc(1, size); return *out ? EFI_SUCCESS : EFI_OUT_OF_RESOURCES;
}
static EFI_STATUS mock_free_pool(VOID *p) { free(p); return EFI_SUCCESS; }
static EFI_STATUS mock_alloc_pages(int at, int mt, UINTN pages, EFI_PHYSICAL_ADDRESS *addr) {
    (void)at; (void)mt;
    gAllocPagesCount++;
    if (gFailAllocPagesAt && gAllocPagesCount == gFailAllocPagesAt) return EFI_OUT_OF_RESOURCES;
    void *p = calloc(pages, EFI_PAGE_SIZE);
    if (!p) return EFI_OUT_OF_RESOURCES;
    gPagesAllocated += (int)pages;
    *addr = (EFI_PHYSICAL_ADDRESS)(uintptr_t)p;
    return EFI_SUCCESS;
}
static EFI_STATUS mock_free_pages(EFI_PHYSICAL_ADDRESS addr, UINTN pages) {
    gPagesFreed += (int)pages;
    free((void *)(uintptr_t)addr);
    return EFI_SUCCESS;
}
static EFI_STATUS mock_handle_proto(EFI_HANDLE h, EFI_GUID *g, VOID **out) {
    (void)h;
    EFI_GUID li = EFI_LOADED_IMAGE_PROTOCOL_GUID;
    if (memcmp(g, &li, sizeof(li)) != 0) return EFI_UNSUPPORTED;
    *out = &gMockLoaded;
    return EFI_SUCCESS;
}
static EFI_STATUS mock_locate_proto(EFI_GUID *g, VOID *r, VOID **out) {
    (void)r;
    EFI_GUID lg = UNIXNU_LOADER_PROTOCOL_GUID;
    if (memcmp(g, &lg, sizeof(lg)) != 0) return EFI_UNSUPPORTED;
    *out = &gMockLoader;
    return EFI_SUCCESS;
}
static EFI_STATUS mock_close_event(EFI_EVENT ev) {
    (void)ev;
    gEbsCloseCount++;
    gEbsFn = NULL;
    return EFI_SUCCESS;
}
static VOID mock_copy_mem(VOID *d, VOID *s, UINTN n) { memmove(d, s, n); }
static VOID mock_set_mem(VOID *d, UINTN n, UINT8 v) { memset(d, v, n); }

static EFI_STATUS EFIAPI mock_boot(UNIXNU_LOADER_PROTOCOL *self, UNIXNU_LOADER_BOOT_REQUEST *req) {
    (void)self;
    gBootCalls++;
    UINTN i = 0;
    while (req->BootArgs[i] && i + 1 < sizeof(gLastBootArgs)) {
        gLastBootArgs[i] = (char)req->BootArgs[i];
        ++i;
    }
    gLastBootArgs[i] = '\0';
    if (gFireEbsInBoot && gEbsFn) {
        (void)gEbsFn();
    }
    return gBootReturn;
}

static EFI_BOOT_SERVICES gMockBs = {
    mock_get_mem_map, mock_alloc_pool, mock_free_pool, mock_alloc_pages, mock_free_pages,
    mock_handle_proto, mock_locate_proto, mock_close_event, mock_copy_mem, mock_set_mem,
};

static CHAR16 gOptsBuf[1024];
static void set_opts(const char *s) {
    size_t n = strlen(s);
    for (size_t i = 0; i <= n; ++i) gOptsBuf[i] = (CHAR16)(unsigned char)s[i];
    gMockLoaded.DeviceHandle = (EFI_HANDLE)(uintptr_t)1;
    gMockLoaded.LoadOptions = gOptsBuf;
    gMockLoaded.LoadOptionsSize = (UINT32)((n + 1) * sizeof(CHAR16));
}

static void reset_env_all(int reserve_adsp, int reserve_slpi, int reserve_nsp0) {
    memset(gMockSlots, 0, sizeof(gMockSlots));
    memset(gMockMap, 0, sizeof(gMockMap));
    gMockMapCount = 0;
    if (reserve_adsp) {
        gMockMap[gMockMapCount++] = (EFI_MEMORY_DESCRIPTOR){EfiReservedMemoryType, 0, GK_ADSP_BASE, 0, GK_ADSP_SIZE >> 12, 0};
    }
    if (reserve_slpi) {
        gMockMap[gMockMapCount++] = (EFI_MEMORY_DESCRIPTOR){EfiReservedMemoryType, 0, GK_SLPI_BASE, 0, GK_SLPI_SIZE >> 12, 0};
    }
    if (reserve_nsp0) {
        gMockMap[gMockMapCount++] = (EFI_MEMORY_DESCRIPTOR){EfiReservedMemoryType, 0, GK_NSP0_BASE, 0, GK_NSP0_SIZE >> 12, 0};
    }
    gMockMap[gMockMapCount++] = (EFI_MEMORY_DESCRIPTOR){EfiConventionalMemory, 0, 0x90000000ULL, 0, 4096, 0};
    gMockLoader.Revision = UNIXNU_LOADER_REVISION_1;
    gMockLoader.Boot = mock_boot;
    gMockSystem.BootServices = &gMockBs;
    gMockSystem.NumberOfTableEntries = 0;
    gMockSystem.ConfigurationTable = gMockTables;
    gScmInitCalls = 0;
    gFailScmInit = 0;
    gFailFwCheckPas = 0;
    gFailAllocPagesAt = 0;
    gAllocPagesCount = 0;
    gPagesAllocated = 0;
    gPagesFreed = 0;
    gFailPilPreparePas = 0;
    gFailEbsReg = 0;
    gEbsCloseCount = 0;
    gBootCalls = 0;
    gFireEbsInBoot = 1;
    gBootReturn = EFI_SUCCESS;
    gEbsFn = NULL;
    gFinishedCount = 0;
    memset(gFinishedPas, 0, sizeof(gFinishedPas));
    memset(gFinishedBase, 0, sizeof(gFinishedBase));
    memset(gFinishedSize, 0, sizeof(gFinishedSize));
    memset(gLastBootArgs, 0, sizeof(gLastBootArgs));
    set_opts("gk3=1 gkh=8");
}

#if !GK_HAS_NSP0
static void reset_env(int reserve_adsp, int reserve_slpi) {
    reset_env_all(reserve_adsp, reserve_slpi, 0);
}
#endif

static void assert_all_freed(void) {
    assert(gPagesAllocated == gPagesFreed);
    for (UINTN i = 0; i < MAX_PIL_NUM; ++i) assert(gMockSlots[i].type == NULL);
}

int main(void) {
#if GK_HAS_ADSP && !GK_HAS_SLPI && !GK_HAS_NSP0
    /* Mode 1: ADSP-only (100% backward compatible) */
    reset_env(1, 0);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gBootCalls == 1 && gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(gFinishedBase[0] == GK_ADSP_BASE && gFinishedSize[0] == GK_ADSP_SIZE);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0") == 0);
    assert_all_freed();

    /* Reject manual gk-adsp-pre= spoofing */
    reset_env(1, 0);
    set_opts("gk3=1 gk-adsp-pre=0");
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    assert(gBootCalls == 0 && gScmInitCalls == 0);

    /* Exact 935 B boundary: 921 + 14 == 935 PASS, 922 + 14 == 936 FAIL */
    char big[930];
    memset(big, 'a', 921); big[921] = '\0';
    reset_env(1, 0);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(strlen(gLastBootArgs) == 935);
    assert_all_freed();

    memset(big, 'a', 922); big[922] = '\0';
    reset_env(1, 0);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    assert(gBootCalls == 0);
    puts("PASS AdspTrial host mode=(ADSP-only)");

#elif !GK_HAS_ADSP && GK_HAS_SLPI && !GK_HAS_NSP0
    /* Mode 2: SLPI-only */
    reset_env(0, 1);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gBootCalls == 1 && gFinishedCount == 1 && gFinishedPas[0] == 12);
    assert(gFinishedBase[0] == GK_SLPI_BASE && gFinishedSize[0] == GK_SLPI_SIZE);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-slpi-pre=0") == 0);
    assert(strstr(gLastBootArgs, "gk-adsp-pre=") == NULL);
    assert_all_freed();

    /* Unreserved SLPI carveout -> rc=2, no EBS callback, boot still succeeds */
    reset_env(1, 0);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gBootCalls == 1 && gFinishedCount == 0 && gEbsFn == NULL);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-slpi-pre=2") == 0);
    assert_all_freed();

    /* External FDT -> rc=9, zero SCM calls */
    reset_env(0, 1);
    gMockTables[0].VendorGuid = (EFI_GUID)EFI_DTB_TABLE_GUID;
    gMockTables[0].VendorTable = (VOID *)(uintptr_t)0x1234;
    gMockSystem.NumberOfTableEntries = 1;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gScmInitCalls == 0 && gFinishedCount == 0);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-slpi-pre=9") == 0);

    /* Reject manual gk-slpi-pre= spoofing */
    reset_env(0, 1);
    set_opts("gk3=1 gk-slpi-pre=0");
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    assert(gBootCalls == 0);

    /* Size mismatch -> rc=5, cleans slot cleanly */
    reset_env(0, 1);
    gSlpiFirmwareEnd = gFakeSlpi + 1024;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 0 && strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-slpi-pre=5") == 0);
    gSlpiFirmwareEnd = gFakeSlpi + sizeof(gFakeSlpi);
    assert_all_freed();

    /* Exact 935 B boundary */
    char big[930];
    memset(big, 'b', 921); big[921] = '\0';
    reset_env(0, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(strlen(gLastBootArgs) == 935);
    assert_all_freed();

    memset(big, 'b', 922); big[922] = '\0';
    reset_env(0, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    puts("PASS AdspTrial host mode=(SLPI-only)");

#elif GK_HAS_ADSP && GK_HAS_SLPI && !GK_HAS_NSP0
    /* Mode 3: ADSP + SLPI coexistence (ADSP slot 0, SLPI slot 1, single scm_init & single EBS) */
    reset_env(1, 1);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gBootCalls == 1 && gScmInitCalls == 1 && gFinishedCount == 2);
    assert(gFinishedPas[0] == 1 && gFinishedBase[0] == GK_ADSP_BASE && gFinishedSize[0] == GK_ADSP_SIZE);
    assert(gFinishedPas[1] == 12 && gFinishedBase[1] == GK_SLPI_BASE && gFinishedSize[1] == GK_SLPI_SIZE);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-slpi-pre=0") == 0);
    assert_all_freed();

    /* SLPI failure (unreserved rc=2) must NOT affect ADSP slot 0 */
    reset_env(1, 0);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-slpi-pre=2") == 0);
    assert_all_freed();

    /* SLPI size mismatch (rc=5) cleans ONLY SLPI slot 1, ADSP slot 0 still boots */
    reset_env(1, 1);
    gSlpiFirmwareEnd = gFakeSlpi + 1234;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-slpi-pre=5") == 0);
    gSlpiFirmwareEnd = gFakeSlpi + sizeof(gFakeSlpi);
    assert_all_freed();

    /* SLPI fw_check failure (rc=5) cleans ONLY SLPI slot 1, ADSP slot 0 still boots */
    reset_env(1, 1);
    gFailFwCheckPas = 12;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-slpi-pre=5") == 0);
    assert_all_freed();

    /* SLPI AllocatePages failure (rc=6) cleans ONLY SLPI slot 1, ADSP slot 0 still boots */
    reset_env(1, 1);
    gFailAllocPagesAt = 2;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-slpi-pre=6") == 0);
    assert_all_freed();

    /* SLPI pil_prepare (PIL_PROXY_SLPI_GUID) failure (rc=7) frees SLPI pages & preserves ADSP */
    reset_env(1, 1);
    gFailPilPreparePas = 12;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-slpi-pre=7") == 0);
    assert_all_freed();

    /* ADSP failure (rc=7) frees slot 0 BEFORE SLPI allocates, so SLPI gets slot 0 & still boots! */
    reset_env(1, 1);
    gFailPilPreparePas = 1;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 12);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=7 gk-slpi-pre=0") == 0);
    assert_all_freed();

    /* EBS registration failure cleans BOTH slots & marks both rc=8 */
    reset_env(1, 1);
    gFailEbsReg = 1;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 0);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=8 gk-slpi-pre=8") == 0);
    assert_all_freed();

    /* External FDT skips both -> rc=9/9 */
    reset_env(1, 1);
    gMockTables[0].VendorGuid = (EFI_GUID)EFI_DTB_TABLE_GUID;
    gMockTables[0].VendorTable = (VOID *)(uintptr_t)0x5678;
    gMockSystem.NumberOfTableEntries = 1;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gScmInitCalls == 0 && gFinishedCount == 0);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=9 gk-slpi-pre=9") == 0);

    /* Reject manual gk-adsp-pre= or gk-slpi-pre= spoofing in combined mode */
    reset_env(1, 1);
    set_opts("gk3=1 gk-adsp-pre=0");
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    set_opts("gk3=1 gk-slpi-pre=0");
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    assert(gBootCalls == 0 && gScmInitCalls == 0);

    /* Exact 935 B boundary for 28 B combined handoff: 907+28==935 PASS, 908+28==936 FAIL */
    char big[930];
    memset(big, 'c', 907); big[907] = '\0';
    reset_env(1, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(strlen(gLastBootArgs) == 935);
    assert_all_freed();

    memset(big, 'c', 908); big[908] = '\0';
    reset_env(1, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    puts("PASS AdspTrial host mode=(ADSP+SLPI)");

#elif !GK_HAS_ADSP && !GK_HAS_SLPI && GK_HAS_NSP0
    /* Mode 4: NSP0-only (speaker-free CDSP0 PAS 18) */
    reset_env_all(0, 0, 1);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gBootCalls == 1 && gScmInitCalls == 1 && gFinishedCount == 1 && gFinishedPas[0] == 18);
    assert(gFinishedBase[0] == GK_NSP0_BASE && gFinishedSize[0] == GK_NSP0_SIZE);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-nsp0-pre=0") == 0);
    assert(strstr(gLastBootArgs, "gk-adsp-pre=") == NULL && strstr(gLastBootArgs, "gk-slpi-pre=") == NULL);
    assert_all_freed();

    /* Unreserved NSP0 carveout -> rc=2, no EBS callback, boot still succeeds */
    reset_env_all(1, 1, 0);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gBootCalls == 1 && gFinishedCount == 0 && gEbsFn == NULL);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-nsp0-pre=2") == 0);
    assert_all_freed();

    /* External FDT -> rc=9, zero SCM calls */
    reset_env_all(0, 0, 1);
    gMockTables[0].VendorGuid = (EFI_GUID)EFI_DTB_TABLE_GUID;
    gMockTables[0].VendorTable = (VOID *)(uintptr_t)0x1234;
    gMockSystem.NumberOfTableEntries = 1;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gScmInitCalls == 0 && gFinishedCount == 0);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-nsp0-pre=9") == 0);

    /* Reject manual gk-nsp0-pre= spoofing */
    reset_env_all(0, 0, 1);
    set_opts("gk3=1 gk-nsp0-pre=0");
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    assert(gBootCalls == 0);

    /* Size mismatch -> rc=5, cleans slot cleanly */
    reset_env_all(0, 0, 1);
    gNsp0FirmwareEnd = gFakeNsp0 + 1024;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 0 && strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-nsp0-pre=5") == 0);
    gNsp0FirmwareEnd = gFakeNsp0 + sizeof(gFakeNsp0);
    assert_all_freed();

    /* Exact 935 B boundary: 921+14==935 PASS, 922+14==936 FAIL */
    char big[930];
    memset(big, 'n', 921); big[921] = '\0';
    reset_env_all(0, 0, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(strlen(gLastBootArgs) == 935);
    assert_all_freed();

    memset(big, 'n', 922); big[922] = '\0';
    reset_env_all(0, 0, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    puts("PASS AdspTrial host mode=(NSP0-only)");

#elif GK_HAS_ADSP && !GK_HAS_SLPI && GK_HAS_NSP0
    /* Mode 5: ADSP + NSP0 coexistence */
    reset_env_all(1, 0, 1);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gBootCalls == 1 && gScmInitCalls == 1 && gFinishedCount == 2);
    assert(gFinishedPas[0] == 1 && gFinishedBase[0] == GK_ADSP_BASE && gFinishedSize[0] == GK_ADSP_SIZE);
    assert(gFinishedPas[1] == 18 && gFinishedBase[1] == GK_NSP0_BASE && gFinishedSize[1] == GK_NSP0_SIZE);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-nsp0-pre=0") == 0);
    assert_all_freed();

    /* NSP0 failures (rc=2/5/6/7) never affect ADSP slot 0 */
    reset_env_all(1, 0, 0);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-nsp0-pre=2") == 0);
    assert_all_freed();

    reset_env_all(1, 0, 1);
    gFailFwCheckPas = 18;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-nsp0-pre=5") == 0);
    assert_all_freed();

    reset_env_all(1, 0, 1);
    gFailAllocPagesAt = 2;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-nsp0-pre=6") == 0);
    assert_all_freed();

    reset_env_all(1, 0, 1);
    gFailPilPreparePas = 18;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 1);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-nsp0-pre=7") == 0);
    assert_all_freed();

    /* ADSP failure frees slot 0 before NSP0 allocates -> NSP0 takes slot 0 & still boots */
    reset_env_all(1, 0, 1);
    gFailPilPreparePas = 1;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 18);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=7 gk-nsp0-pre=0") == 0);
    assert_all_freed();

    /* EBS failure cleans both slots -> 8/8 */
    reset_env_all(1, 0, 1);
    gFailEbsReg = 1;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 0 && strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=8 gk-nsp0-pre=8") == 0);
    assert_all_freed();

    /* Exact 935 B boundary: 907+28==935 PASS, 908+28==936 FAIL */
    char big[930];
    memset(big, 'd', 907); big[907] = '\0';
    reset_env_all(1, 0, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(strlen(gLastBootArgs) == 935);
    assert_all_freed();

    memset(big, 'd', 908); big[908] = '\0';
    reset_env_all(1, 0, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    puts("PASS AdspTrial host mode=(ADSP+NSP0)");

#elif !GK_HAS_ADSP && GK_HAS_SLPI && GK_HAS_NSP0
    /* Mode 6: SLPI + NSP0 coexistence */
    reset_env_all(0, 1, 1);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gBootCalls == 1 && gScmInitCalls == 1 && gFinishedCount == 2);
    assert(gFinishedPas[0] == 12 && gFinishedPas[1] == 18);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-slpi-pre=0 gk-nsp0-pre=0") == 0);
    assert_all_freed();

    reset_env_all(0, 1, 1);
    gFailPilPreparePas = 12;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 1 && gFinishedPas[0] == 18);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-slpi-pre=7 gk-nsp0-pre=0") == 0);
    assert_all_freed();
    puts("PASS AdspTrial host mode=(SLPI+NSP0)");

#elif GK_HAS_ADSP && GK_HAS_SLPI && GK_HAS_NSP0
    /* Mode 7: Full 3-slot coexistence (ADSP slot 0, SLPI slot 1, NSP0 slot 2) */
    reset_env_all(1, 1, 1);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gBootCalls == 1 && gScmInitCalls == 1 && gFinishedCount == 3);
    assert(gFinishedPas[0] == 1 && gFinishedBase[0] == GK_ADSP_BASE && gFinishedSize[0] == GK_ADSP_SIZE);
    assert(gFinishedPas[1] == 12 && gFinishedBase[1] == GK_SLPI_BASE && gFinishedSize[1] == GK_SLPI_SIZE);
    assert(gFinishedPas[2] == 18 && gFinishedBase[2] == GK_NSP0_BASE && gFinishedSize[2] == GK_NSP0_SIZE);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-slpi-pre=0 gk-nsp0-pre=0") == 0);
    assert_all_freed();

    /* Middle slot (SLPI) failure releases slot 1 BEFORE NSP0 allocates so NSP0 packs into slot 1 with zero NULL hole */
    reset_env_all(1, 1, 1);
    gFailPilPreparePas = 12;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 2 && gFinishedPas[0] == 1 && gFinishedPas[1] == 18);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-slpi-pre=7 gk-nsp0-pre=0") == 0);
    assert_all_freed();

    /* NSP0 failure leaves ADSP + SLPI intact */
    reset_env_all(1, 1, 1);
    gFailPilPreparePas = 18;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 2 && gFinishedPas[0] == 1 && gFinishedPas[1] == 12);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=0 gk-slpi-pre=0 gk-nsp0-pre=7") == 0);
    assert_all_freed();

    /* EBS registration failure cleans all 3 slots -> 8/8/8 */
    reset_env_all(1, 1, 1);
    gFailEbsReg = 1;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gFinishedCount == 0 && strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=8 gk-slpi-pre=8 gk-nsp0-pre=8") == 0);
    assert_all_freed();

    /* External FDT skips all 3 -> 9/9/9 */
    reset_env_all(1, 1, 1);
    gMockTables[0].VendorGuid = (EFI_GUID)EFI_DTB_TABLE_GUID;
    gMockTables[0].VendorTable = (VOID *)(uintptr_t)0x9999;
    gMockSystem.NumberOfTableEntries = 1;
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(gScmInitCalls == 0 && gFinishedCount == 0);
    assert(strcmp(gLastBootArgs, "gk3=1 gkh=8 gk-adsp-pre=9 gk-slpi-pre=9 gk-nsp0-pre=9") == 0);

    /* Reject manual spoofing of any of the 3 markers */
    reset_env_all(1, 1, 1);
    set_opts("gk3=1 gk-adsp-pre=0");
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    set_opts("gk3=1 gk-slpi-pre=0");
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    set_opts("gk3=1 gk-nsp0-pre=0");
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    assert(gBootCalls == 0 && gScmInitCalls == 0);

    /* Exact 935 B boundary for 42 B triple handoff: 893+42==935 PASS, 894+42==936 FAIL */
    char big[930];
    memset(big, 't', 893); big[893] = '\0';
    reset_env_all(1, 1, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_SUCCESS);
    assert(strlen(gLastBootArgs) == 935);
    assert_all_freed();

    memset(big, 't', 894); big[894] = '\0';
    reset_env_all(1, 1, 1);
    set_opts(big);
    assert(AdspEntry((EFI_HANDLE)1, &gMockSystem) == EFI_INVALID_PARAMETER);
    puts("PASS AdspTrial host mode=(ADSP+SLPI+NSP0)");
#endif
    return 0;
}
