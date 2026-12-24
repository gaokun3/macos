// SPDX-License-Identifier: BSD-3-Clause
// Gaokun3SlBounce.efi: Resident UEFI driver that switches Qualcomm SC8280XP
// from EL1 to EL2 at ExitBootServices() via Qualcomm Secure Launch.
// Derived from TravMurav/slbounce (3-Clause BSD).

#include "sl.h"

static EFI_BOOT_SERVICES     *gBS;
static EFI_GET_MEMORY_MAP     gOrigGetMemoryMap;
static EFI_EXIT_BOOT_SERVICES gOrigExitBootServices;

static EFI_MEMORY_DESCRIPTOR *gLastMap;
static UINTN                  gLastMapSize;
static UINTN                  gLastDescSize;
static sl_state_t             gSl;

static uint64_t current_el(void) {
    uint64_t el;
    __asm__ volatile("mrs %0, CurrentEL" : "=r"(el));
    return (el >> 2) & 3ULL;
}

static void con_puts(EFI_SYSTEM_TABLE *st, const CHAR16 *s) {
    if (st && st->ConOut && st->ConOut->OutputString) {
        st->ConOut->OutputString(st->ConOut, s);
    }
}

static bool wcs_contains(const CHAR16 *haystack, const CHAR16 *needle) {
    if (!haystack || !needle) {
        return false;
    }
    for (UINTN i = 0; haystack[i] != 0; ++i) {
        UINTN j = 0;
        while (needle[j] != 0 && haystack[i + j] == needle[j]) {
            ++j;
        }
        if (needle[j] == 0) {
            return true;
        }
    }
    return false;
}

static EFI_STATUS load_tcblaunch(EFI_HANDLE image, void **out_buf, UINTN *out_size) {
    EFI_LOADED_IMAGE_PROTOCOL *li = NULL;
    EFI_STATUS status = gBS->HandleProtocol(image, &gEfiLoadedImageProtocolGuid, (void **)&li);
    if (EFI_ERROR(status) || !li) {
        return status;
    }

    EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *fs = NULL;
    status = gBS->HandleProtocol(li->DeviceHandle, &gEfiSimpleFileSystemProtocolGuid, (void **)&fs);
    if (EFI_ERROR(status) || !fs) {
        return status;
    }

    EFI_FILE_PROTOCOL *root = NULL;
    status = fs->OpenVolume(fs, &root);
    if (EFI_ERROR(status) || !root) {
        return status;
    }

    static const CHAR16 kPathPrimary[]  = u"\\EFI\\UniXNU\\Drivers\\tcblaunch.exe";
    static const CHAR16 kPathFallback[] = u"\\tcblaunch.exe";

    EFI_FILE_PROTOCOL *file = NULL;
    status = root->Open(root, &file, kPathPrimary, EFI_FILE_MODE_READ, 0);
    if (EFI_ERROR(status)) {
        status = root->Open(root, &file, kPathFallback, EFI_FILE_MODE_READ, 0);
    }
    root->Close(root);
    if (EFI_ERROR(status) || !file) {
        return status;
    }

    UINTN info_sz = 600;
    EFI_FILE_INFO *info = NULL;
    status = gBS->AllocatePool(EfiBootServicesData, info_sz, (void **)&info);
    if (EFI_ERROR(status) || !info) {
        file->Close(file);
        return EFI_OUT_OF_RESOURCES;
    }

    status = file->GetInfo(file, &gEfiFileInfoGuid, &info_sz, info);
    if (EFI_ERROR(status)) {
        gBS->FreePool(info);
        file->Close(file);
        return status;
    }

    UINTN file_sz = (UINTN)info->FileSize;
    gBS->FreePool(info);
    if (file_sz < 0x200 || file_sz > SL_TCB_MAX_BYTES) {
        file->Close(file);
        return EFI_LOAD_ERROR;
    }

    // Allocate a full 2 MiB runtime buffer (zero-padded) so QHEE can verify the PE cleanly.
    EFI_PHYSICAL_ADDRESS tcb_phys = 0;
    UINTN tcb_pages = SL_TCB_MAX_BYTES / 0x1000U;
    status = gBS->AllocatePages(AllocateAnyPages, EfiRuntimeServicesData, tcb_pages, &tcb_phys);
    if (EFI_ERROR(status)) {
        file->Close(file);
        return status;
    }
    void *buf = (void *)(uintptr_t)tcb_phys;
    gBS->SetMem(buf, SL_TCB_MAX_BYTES, 0);

    UINTN read_sz = file_sz;
    status = file->Read(file, &read_sz, buf);
    file->Close(file);
    if (EFI_ERROR(status) || read_sz != file_sz) {
        gBS->FreePages(tcb_phys, tcb_pages);
        return EFI_ERROR(status) ? status : EFI_LOAD_ERROR;
    }

    *out_buf = buf;
    *out_size = file_sz;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI hooked_get_memory_map(
    UINTN *MemoryMapSize,
    EFI_MEMORY_DESCRIPTOR *MemoryMap,
    UINTN *MapKey,
    UINTN *DescriptorSize,
    uint32_t *DescriptorVersion
) {
    EFI_STATUS status = gOrigGetMemoryMap(
        MemoryMapSize, MemoryMap, MapKey, DescriptorSize, DescriptorVersion
    );
    if (!EFI_ERROR(status) && MemoryMap && MemoryMapSize && DescriptorSize &&
        *DescriptorSize >= sizeof(EFI_MEMORY_DESCRIPTOR)) {
        gLastMap = MemoryMap;
        gLastMapSize = *MemoryMapSize;
        gLastDescSize = *DescriptorSize;
    }
    return status;
}

static void flush_memory_regions(void) {
    if (!gLastMap || gLastDescSize < sizeof(EFI_MEMORY_DESCRIPTOR)) {
        return;
    }
    // Flush Loader/BootServices/RuntimeServices/Conventional/ACPI regions (mask 0x27E).
    const uint32_t mask = (1U << EfiLoaderCode) | (1U << EfiLoaderData) |
                          (1U << EfiBootServicesCode) | (1U << EfiBootServicesData) |
                          (1U << EfiRuntimeServicesCode) | (1U << EfiRuntimeServicesData) |
                          (1U << EfiACPIReclaimMemory);
    for (UINTN off = 0; off + gLastDescSize <= gLastMapSize; off += gLastDescSize) {
        const EFI_MEMORY_DESCRIPTOR *d =
            (const EFI_MEMORY_DESCRIPTOR *)((const uint8_t *)gLastMap + off);
        if (d->Type <= EfiACPIReclaimMemory && ((mask >> d->Type) & 1U)) {
            sl_dcache_clean_invalidate(
                (const void *)(uintptr_t)d->PhysicalStart,
                (UINTN)(d->NumberOfPages << 12)
            );
        }
    }
}

static void flush_current_stack(void) {
    if (!gLastMap || gLastDescSize < sizeof(EFI_MEMORY_DESCRIPTOR)) {
        return;
    }
    uint64_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    for (UINTN off = 0; off + gLastDescSize <= gLastMapSize; off += gLastDescSize) {
        const EFI_MEMORY_DESCRIPTOR *d =
            (const EFI_MEMORY_DESCRIPTOR *)((const uint8_t *)gLastMap + off);
        uint64_t start = d->PhysicalStart;
        uint64_t end = start + (d->NumberOfPages << 12);
        if (sp >= start && sp < end) {
            sl_dcache_clean_invalidate((const void *)(uintptr_t)start, (UINTN)(end - start));
            return;
        }
    }
}

static EFI_STATUS EFIAPI hooked_exit_boot_services(EFI_HANDLE ImageHandle, UINTN MapKey) {
    if (!gLastMap || gLastDescSize < sizeof(EFI_MEMORY_DESCRIPTOR)) {
        return EFI_NOT_READY;
    }

    flush_memory_regions();

    EFI_STATUS status = gOrigExitBootServices(ImageHandle, MapKey);
    if (EFI_ERROR(status)) {
        return status;
    }

    if (current_el() == 2ULL) {
        return EFI_SUCCESS;
    }

    if (sl_smc(&gSl, SL_CMD_PREPARE) != 0ULL) {
        for (;;) {
            __asm__ volatile("wfe");
        }
    }

    if (sl_setjmp(&g_sl_jmp_buf) == 0) {
        flush_current_stack();
        sl_dcache_clean_invalidate(&g_sl_el2_ctx, sizeof(g_sl_el2_ctx));
        sl_dcache_clean_invalidate(&g_sl_jmp_buf, sizeof(g_sl_jmp_buf));
        (void)sl_smc(&gSl, SL_CMD_LAUNCH);
        for (;;) {
            __asm__ volatile("wfe");
        }
    }

    // Resumed in EL2 via sl_el2_entry -> sl_longjmp_el2.
    if (current_el() != 2ULL) {
        for (;;) {
            __asm__ volatile("wfe");
        }
    }
    return EFI_SUCCESS;
}

EFI_STATUS EFIAPI EfiDriverEntry(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE *SystemTable) {
    if (!SystemTable || !SystemTable->BootServices) {
        return EFI_INVALID_PARAMETER;
    }
    gBS = SystemTable->BootServices;

    if (current_el() == 2ULL) {
        con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: already EL2; hook not needed\r\n");
        return EFI_SUCCESS;
    }

    if (!wcs_contains(SystemTable->FirmwareVendor, u"Qualcomm")) {
        con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: non-Qualcomm firmware; skipping\r\n");
        return EFI_SUCCESS;
    }

    void *tcb_buf = NULL;
    UINTN tcb_size = 0;
    EFI_STATUS status = load_tcblaunch(ImageHandle, &tcb_buf, &tcb_size);
    if (EFI_ERROR(status)) {
        con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: tcblaunch.exe not found or invalid\r\n");
        return status;
    }

    status = sl_create_data(gBS, tcb_buf, tcb_size, &gSl);
    if (EFI_ERROR(status)) {
        con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: sl_create_data failed\r\n");
        return status;
    }

    if (sl_smc(&gSl, SL_CMD_IS_AVAILABLE) != 0ULL) {
        con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: SL_CMD_IS_AVAILABLE rejected\r\n");
        return EFI_UNSUPPORTED;
    }

    gOrigGetMemoryMap     = gBS->GetMemoryMap;
    gOrigExitBootServices = gBS->ExitBootServices;
    gBS->GetMemoryMap     = hooked_get_memory_map;
    gBS->ExitBootServices = hooked_exit_boot_services;
    gBS->Hdr.CRC32        = 0;
    if (gBS->CalculateCrc32) {
        gBS->CalculateCrc32(gBS, gBS->Hdr.HeaderSize, &gBS->Hdr.CRC32);
    }

    con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: EL1->EL2 ExitBootServices hook armed\r\n");
    return EFI_SUCCESS;
}
