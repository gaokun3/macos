// SPDX-License-Identifier: GPL-2.0-only
// Optional UniXNU EFI application. Use the qebspil implementation on
// board-owned ADSP, SLPI, and/or NSP0 (CDSP0), with normal firmware auth.
// No public FDT, global boot hook, PAS stop, or change to the XNU loader.
#include <efi.h>
#include <efilib.h>
#include "UniXNULoader.h"
#include "qebspil.h"
#include "GaokunAdspMap.h"
#undef CopyMem

#ifndef GK_HAS_ADSP
#define GK_HAS_ADSP 1
#endif
#ifndef GK_HAS_SLPI
#define GK_HAS_SLPI 0
#endif
#ifndef GK_HAS_NSP0
#define GK_HAS_NSP0 0
#endif
#if !GK_HAS_ADSP && !GK_HAS_SLPI && !GK_HAS_NSP0
#error "Enable at least one of GK_HAS_ADSP, GK_HAS_SLPI, or GK_HAS_NSP0"
#endif

#define GK_ADSP_FW_BYTES 12950508u
#define GK_SLPI_FW_BYTES 6270976u
#define GK_NSP0_FW_BYTES 3571712u
#define GK_MAX_BOOT_ARGS 935u

#ifndef GK_ADSP_TRIAL_HOST_TEST
#if GK_HAS_ADSP
extern const UINT8 gAdspFirmware[];
extern const UINT8 gAdspFirmwareEnd[];
#endif
#if GK_HAS_SLPI
extern const UINT8 gSlpiFirmware[];
extern const UINT8 gSlpiFirmwareEnd[];
#endif
#if GK_HAS_NSP0
extern const UINT8 gNsp0Firmware[];
extern const UINT8 gNsp0FirmwareEnd[];
#endif
#endif

static EFI_GUID loaderGuid = UNIXNU_LOADER_PROTOCOL_GUID;
static EFI_GUID dtbGuid = EFI_DTB_TABLE_GUID;
static EFI_GUID loadedGuid = EFI_LOADED_IMAGE_PROTOCOL_GUID;
static EFI_EVENT event;
static struct pil *adsp;
static struct pil *slpi;
static struct pil *nsp0;
static BOOLEAN finished;
static BOOLEAN scm_ready;
static CHAR16 arguments[1024];
static CHAR16 kernel[] = L"\\EFI\\UniXNU\\Payloads\\kernel-rw2.macho";
#if GK_HAS_ADSP
#define GK_ADSP_HANDOFF L" gk-adsp-pre=0"
#define GK_ADSP_DIGIT_IDX 13u
#else
#define GK_ADSP_HANDOFF L""
#endif
#if GK_HAS_SLPI
#define GK_SLPI_HANDOFF L" gk-slpi-pre=0"
#define GK_SLPI_DIGIT_IDX ((GK_HAS_ADSP ? 14u : 0u) + 13u)
#else
#define GK_SLPI_HANDOFF L""
#endif
#if GK_HAS_NSP0
#define GK_NSP0_HANDOFF L" gk-nsp0-pre=0"
#define GK_NSP0_DIGIT_IDX (((GK_HAS_ADSP ? 14u : 0u) + (GK_HAS_SLPI ? 14u : 0u)) + 13u)
#else
#define GK_NSP0_HANDOFF L""
#endif
static CHAR16 handoff[] = GK_ADSP_HANDOFF GK_SLPI_HANDOFF GK_NSP0_HANDOFF;
_Static_assert(ARRAY_SIZE(handoff) - 1u ==
                   (UINTN)((GK_HAS_ADSP ? 14u : 0u) + (GK_HAS_SLPI ? 14u : 0u) +
                           (GK_HAS_NSP0 ? 14u : 0u)),
               "handoff token length invariant");
#ifndef GK_ADSP_TRIAL_HOST_TEST
EFI_BOOT_SERVICES *BS;

// Only the small part of gnu-efi's library needed by the COFF build.
// No allocation, formatted console output or file IO during EBS.
EFI_STATUS LibLocateProtocol(EFI_GUID *guid, VOID **out) { return BS->LocateProtocol(guid, NULL, out); }
UINTN Print(const CHAR16 *fmt, ...) { (void)fmt; return 0; }
VOID CopyMem_1(VOID *dest, VOID *src, UINTN bytes) { BS->CopyMem(dest,src,bytes); }
VOID ZeroMem(VOID *dest, UINTN bytes) { BS->SetMem(dest,bytes,0); }
void *memcpy(void *dest, const void *src, size_t bytes) { BS->CopyMem(dest,(void *)src,bytes); return dest; }
INTN CompareMem(const VOID *left, const VOID *right, UINTN size) {
    const UINT8 *l=left, *r=right;
    while (size--) { int diff=(int)*l++ - *r++; if (diff) return diff; }
    return 0;
}
BOOLEAN EFIAPI IsZeroGuid(const EFI_GUID *id) {
    static const EFI_GUID zero;
    return CompareMem(id,&zero,sizeof(zero))==0;
}
int strcmp(const char *a, const char *b) {
    while (*a && *a==*b) { ++a; ++b; }
    return (int)(UINT8)*a - (UINT8)*b;
}
#endif

static BOOLEAN has_arg_prefix(const CHAR16 *args, UINTN n, const CHAR16 *prefix, UINTN plen) {
    for (UINTN i = 0; i + plen <= n; ++i) {
        if (i != 0 && args[i - 1] != L' ') continue;
        BOOLEAN match = TRUE;
        for (UINTN j = 0; j < plen; ++j) {
            if (args[i + j] != prefix[j]) { match = FALSE; break; }
        }
        if (match) return TRUE;
    }
    return FALSE;
}

static BOOLEAN reserved_region(UINT64 base, UINT64 span) {
    UINTN size=0,key=0,stride=0;
    UINT32 version=0;
    EFI_MEMORY_DESCRIPTOR *map=NULL;
    if (BS->GetMemoryMap(&size,NULL,&key,&stride,&version)!=EFI_BUFFER_TOO_SMALL ||
        !size || size>(1u<<20)) return FALSE;
    size+=4096;
    if (EFI_ERROR(BS->AllocatePool(EfiLoaderData,size,(VOID **)&map))) return FALSE;
    EFI_STATUS rc=BS->GetMemoryMap(&size,map,&key,&stride,&version);
    BOOLEAN ok=!EFI_ERROR(rc) && version==EFI_MEMORY_DESCRIPTOR_VERSION &&
               gk_region_reserved(map,size,stride,base,span);
    BS->FreePool(map);
    return ok;
}

static void release_slot(struct pil **slot) {
    if (!slot || !*slot) return;
    if ((*slot)->fw[PIL_MAIN].metadata) {
        BS->FreePages((*slot)->fw[PIL_MAIN].metadata,4);
        (*slot)->fw[PIL_MAIN].metadata=0;
    }
    ZeroMem(*slot,sizeof(**slot));
    *slot=NULL;
}

static EFI_STATUS late(void) {
    if (finished) return EFI_ALREADY_STARTED;
    finished=TRUE;
    return pil_finish_all();
}

// The marker describes preparation only. A successful boot of each DSP
// must subsequently be established independently via SMP2P and GLINK.
// Any failure after pil_alloc() frees metadata and zeroes the slot so
// pil_finish_all() never sees a half-prepared entry or a NULL gap.
static UINT16 prepare_slot(const char *compat, UINT8 expected_pas,
                           UINT32 base, UINT32 span,
                           const UINT8 *fw_start, const UINT8 *fw_end,
                           UINTN expected_bytes, struct pil **out_slot) {
    const struct pil_type *type=pil_types_find(compat);
    if (!type || type->id[PIL_MAIN].full!=expected_pas || type->id[PIL_MAIN].lite ||
        type->id[PIL_DTB].full || type->id[PIL_DTB].lite) return 1;
    if (!reserved_region(base,span)) return 2;
    if (!scm_ready) {
        if (EFI_ERROR(scm_init())) return 3;
        scm_ready=TRUE;
    }
    struct pil *slot=pil_alloc(type);
    if (!slot) return 4;
    struct pil_fw *fw=&slot->fw[PIL_MAIN];
    fw->mem_addr=base;
    fw->mem_size=span;
    fw->elf_data=(VOID *)fw_start;
    fw->elf_size=(fw_end>=fw_start) ? (UINTN)(fw_end-fw_start) : 0;
    if (fw_end<fw_start || fw->elf_size!=expected_bytes || EFI_ERROR(fw_check(fw))) {
        release_slot(&slot);
        return 5;
    }
    if (EFI_ERROR(BS->AllocatePages(AllocateAnyPages,EfiLoaderData,4,&fw->metadata))) {
        release_slot(&slot);
        return 6;
    }
    ZeroMem((VOID *)fw->metadata,4*EFI_PAGE_SIZE);
    if (EFI_ERROR(pil_prepare(slot))) {
        release_slot(&slot);
        return 7;
    }
    *out_slot=slot;
    return 0;
}

static void cleanup(void) {
    if (event) { BS->CloseEvent(event); event=NULL; }
    release_slot(&nsp0);
    release_slot(&slpi);
    release_slot(&adsp);
    finished=FALSE;
    scm_ready=FALSE;
}

EFI_STATUS EFIAPI AdspEntry(EFI_HANDLE image, EFI_SYSTEM_TABLE *system) {
    if (!system || !system->BootServices) return EFI_INVALID_PARAMETER;
    BS=system->BootServices;
    event=NULL;
    adsp=NULL;
    slpi=NULL;
    nsp0=NULL;
    finished=FALSE;
    scm_ready=FALSE;
    EFI_LOADED_IMAGE_PROTOCOL *loaded=NULL;
    UNIXNU_LOADER_PROTOCOL *loader=NULL;
    const UINTN handoff_chars=ARRAY_SIZE(handoff)-1;
    if (EFI_ERROR(BS->HandleProtocol(image,&loadedGuid,(VOID **)&loaded)) ||
        !loaded || !loaded->DeviceHandle || !loaded->LoadOptions ||
        loaded->LoadOptionsSize<4 || (loaded->LoadOptionsSize&1) ||
        loaded->LoadOptionsSize>sizeof(arguments)-sizeof(handoff)) return EFI_INVALID_PARAMETER;
    UINTN n=loaded->LoadOptionsSize/sizeof(CHAR16)-1;
    if (n+handoff_chars>GK_MAX_BOOT_ARGS) return EFI_INVALID_PARAMETER;
    CopyMem_1(arguments,loaded->LoadOptions,loaded->LoadOptionsSize);
    if (arguments[n]) return EFI_INVALID_PARAMETER;
    for (UINTN i=0;i<n;++i) if (arguments[i]<32 || arguments[i]>126) return EFI_INVALID_PARAMETER;
#if GK_HAS_ADSP
    if (has_arg_prefix(arguments,n,L"gk-adsp-pre=",12)) return EFI_INVALID_PARAMETER;
#endif
#if GK_HAS_SLPI
    if (has_arg_prefix(arguments,n,L"gk-slpi-pre=",12)) return EFI_INVALID_PARAMETER;
#endif
#if GK_HAS_NSP0
    if (has_arg_prefix(arguments,n,L"gk-nsp0-pre=",12)) return EFI_INVALID_PARAMETER;
#endif
    if (EFI_ERROR(LibLocateProtocol(&loaderGuid,(VOID **)&loader)) || !loader || !loader->Boot ||
        (loader->Revision!=UNIXNU_LOADER_REVISION && loader->Revision!=UNIXNU_LOADER_REVISION_1))
        return EFI_UNSUPPORTED;
    // A Linux boot manager may already have armed its own qebspil
    // through an installed FDT. Do not schedule a second DSP boot.
    BOOLEAN external=FALSE;
    for (UINTN i=0;i<system->NumberOfTableEntries;++i) {
        EFI_CONFIGURATION_TABLE *t=&system->ConfigurationTable[i];
        if (t->VendorTable && !CompareMem(&t->VendorGuid,&dtbGuid,sizeof(dtbGuid)))
            external=TRUE;
    }
#if GK_HAS_ADSP
    UINT16 rc_adsp=external ? 9 :
        prepare_slot("qcom,sc8280xp-adsp-pas",1,GK_ADSP_BASE,GK_ADSP_SIZE,
                     gAdspFirmware,gAdspFirmwareEnd,GK_ADSP_FW_BYTES,&adsp);
#endif
#if GK_HAS_SLPI
    // Always prepare SLPI after ADSP so ADSP keeps slot 0 and any SLPI
    // failure releases only SLPI without affecting ADSP or boot.
    UINT16 rc_slpi=external ? 9 :
        prepare_slot("qcom,sc8280xp-slpi-pas",12,GK_SLPI_BASE,GK_SLPI_SIZE,
                     gSlpiFirmware,gSlpiFirmwareEnd,GK_SLPI_FW_BYTES,&slpi);
#endif
#if GK_HAS_NSP0
    // Always prepare NSP0 (CDSP0, PAS 18) last so any NSP0 failure releases
    // only NSP0 without affecting ADSP, SLPI, or boot.
    UINT16 rc_nsp0=external ? 9 :
        prepare_slot("qcom,sc8280xp-nsp0-pas",18,GK_NSP0_BASE,GK_NSP0_SIZE,
                     gNsp0Firmware,gNsp0FirmwareEnd,GK_NSP0_FW_BYTES,&nsp0);
#endif
    if (adsp || slpi || nsp0) {
        if (EFI_ERROR(event_register_late_ebs_callback(&event,late))) {
            cleanup();
#if GK_HAS_ADSP
            if (rc_adsp==0) rc_adsp=8;
#endif
#if GK_HAS_SLPI
            if (rc_slpi==0) rc_slpi=8;
#endif
#if GK_HAS_NSP0
            if (rc_nsp0==0) rc_nsp0=8;
#endif
        }
    }
#if GK_HAS_ADSP
    handoff[GK_ADSP_DIGIT_IDX]=(CHAR16)('0'+rc_adsp);
#endif
#if GK_HAS_SLPI
    handoff[GK_SLPI_DIGIT_IDX]=(CHAR16)('0'+rc_slpi);
#endif
#if GK_HAS_NSP0
    handoff[GK_NSP0_DIGIT_IDX]=(CHAR16)('0'+rc_nsp0);
#endif
    CopyMem_1(&arguments[n],handoff,sizeof(handoff));
    UNIXNU_LOADER_BOOT_REQUEST request={.Volume=loaded->DeviceHandle,.KernelPath=kernel,.BootArgs=arguments};
    EFI_STATUS status=loader->Boot(loader,&request);
    cleanup();
    return status;
}
