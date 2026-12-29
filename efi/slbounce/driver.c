// SPDX-License-Identifier: BSD-3-Clause
// Gaokun3SlBounce.efi: Resident UEFI driver that switches Qualcomm SC8280XP
// from EL1 to EL2 at ExitBootServices() via Qualcomm Secure Launch.
// Derived from TravMurav/slbounce (3-Clause BSD).

#include "sl.h"
#include "sl_bypass.h"
#include "sl_map.h"

static EFI_BOOT_SERVICES     *gBS;
static EFI_RUNTIME_SERVICES  *gRT;
static EFI_IMAGE_LOAD         gOrigLoadImage;
static EFI_IMAGE_START        gOrigStartImage;
static EFI_GET_MEMORY_MAP     gOrigGetMemoryMap;
static EFI_EXIT_BOOT_SERVICES gOrigExitBootServices;

static sl_map_t               gMap;
static sl_state_t             gSl;
static sl_bypass_state_t      gBypass;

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

    static const CHAR16 kPathDrivers[]  = u"\\EFI\\UniXNU\\Drivers\\tcblaunch.exe";
    static const CHAR16 kPathUniXnu[]   = u"\\EFI\\UniXNU\\tcblaunch.exe";
    static const CHAR16 kPathRoot[]     = u"\\tcblaunch.exe";
    static const CHAR16 *const kPaths[] = { kPathDrivers, kPathUniXnu, kPathRoot };

    EFI_FILE_PROTOCOL *file = NULL;
    status = EFI_NOT_FOUND;
    for (UINTN i = 0; i < sizeof(kPaths) / sizeof(kPaths[0]); ++i) {
        status = root->Open(root, &file, kPaths[i], EFI_FILE_MODE_READ, 0);
        if (!EFI_ERROR(status) && file) {
            break;
        }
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

    // Read raw PE into temporary pool; sl_create_data() unpacks PE sections
    // by VirtualAddress into the 2 MiB loader buffer expected by QHEE.
    void *buf = NULL;
    status = gBS->AllocatePool(EfiBootServicesData, file_sz, &buf);
    if (EFI_ERROR(status) || !buf) {
        file->Close(file);
        return EFI_ERROR(status) ? status : EFI_OUT_OF_RESOURCES;
    }

    UINTN read_sz = file_sz;
    status = file->Read(file, &read_sz, buf);
    file->Close(file);
    if (EFI_ERROR(status) || read_sz != file_sz) {
        gBS->FreePool(buf);
        return EFI_ERROR(status) ? status : EFI_LOAD_ERROR;
    }

    *out_buf = buf;
    *out_size = file_sz;
    return EFI_SUCCESS;
}

static EFI_STATUS EFIAPI hooked_load_image(
    uint8_t BootPolicy,
    EFI_HANDLE ParentImageHandle,
    void *DevicePath,
    void *SourceBuffer,
    UINTN SourceSize,
    EFI_HANDLE *ImageHandle
) {
    return sl_hook_load_image(
        &gBypass, gRT, gOrigLoadImage,
        BootPolicy, ParentImageHandle, DevicePath, SourceBuffer, SourceSize, ImageHandle
    );
}

static EFI_STATUS EFIAPI hooked_start_image(
    EFI_HANDLE ImageHandle,
    UINTN *ExitDataSize,
    CHAR16 **ExitData
) {
    return sl_hook_start_image(
        &gBypass, gBS, gRT, gOrigStartImage, ImageHandle, ExitDataSize, ExitData
    );
}

static EFI_STATUS EFIAPI hooked_get_memory_map(
    UINTN *MemoryMapSize,
    EFI_MEMORY_DESCRIPTOR *MemoryMap,
    UINTN *MapKey,
    UINTN *DescriptorSize,
    uint32_t *DescriptorVersion
) {
    return sl_hook_get_memory_map(
        &gBypass, gBS, &gMap, gOrigGetMemoryMap,
        MemoryMapSize, MemoryMap, MapKey, DescriptorSize, DescriptorVersion
    );
}

// Allocate before installing either hook. The final map must not change
// between a successful GetMemoryMap and the matching ExitBootServices.
static EFI_STATUS reserve_map(void) {
    UINTN bytes = 0, key, stride;
    uint32_t version;
    EFI_STATUS rc = gBS->GetMemoryMap(&bytes, NULL, &key, &stride, &version);
    if (rc != EFI_BUFFER_TOO_SMALL || !bytes || bytes > UINT64_MAX / 2) {
        return EFI_OUT_OF_RESOURCES;
    }
    gMap.capacity = bytes < 32768 ? 65536 : 2 * bytes;
    return gBS->AllocatePool(EfiBootServicesData, gMap.capacity, (void **)&gMap.data);
}

static uint64_t flush_memory_regions(uint64_t sp) {
    uint64_t stack_end = 0;
    const uint32_t mask = (1U << EfiLoaderCode) | (1U << EfiLoaderData) |
                          (1U << EfiBootServicesCode) | (1U << EfiBootServicesData) |
                          (1U << EfiRuntimeServicesCode) | (1U << EfiRuntimeServicesData) |
                          (1U << EfiACPIReclaimMemory);
    for (UINTN off = 0; off < gMap.bytes; off += gMap.stride) {
        const EFI_MEMORY_DESCRIPTOR *d = (const EFI_MEMORY_DESCRIPTOR *)(gMap.data + off);
        if (d->Type > EfiACPIReclaimMemory || !((mask >> d->Type) & 1U) ||
            (d->Attribute & EFI_MEMORY_RP)) continue;
        uint64_t end;
        if (!sl_region_end(d, &end)) return 0;
        if (d->PhysicalStart <= sp && sp < end) stack_end = end;
        sl_dcache_clean_invalidate((const void *)(uintptr_t)d->PhysicalStart, end - d->PhysicalStart);
    }
    return stack_end;
}

static EFI_STATUS EFIAPI hooked_exit_boot_services(EFI_HANDLE ImageHandle, UINTN MapKey) {
    if (sl_bypass_active(&gBypass)) {
        return gOrigExitBootServices(ImageHandle, MapKey);
    }
    if (!gMap.bytes || gMap.key != MapKey) return EFI_INVALID_PARAMETER;

    uint64_t sp;
    __asm__ volatile("mov %0, sp" : "=r"(sp));
    uint64_t fp = (uintptr_t)__builtin_frame_address(0);
    UINTN stack_bytes = sl_live_stack(sp, fp, flush_memory_regions(sp));
    if (!stack_bytes) return EFI_LOAD_ERROR;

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
        // Outer frames were cleaned before EBS. No map walk or speculative
        // read of a guard page after the firmware has withdrawn ranges.
        sl_dcache_clean_invalidate((const void *)(uintptr_t)sp, stack_bytes);
        sl_dcache_clean_invalidate(&g_sl_jmp_buf, sizeof(g_sl_jmp_buf));
        // CRITICAL: Never read or flush gSl.tz_data / gSl.tcb_buf after SL_CMD_PREPARE!
        // Qualcomm QHEE unmaps tz_data and tcb_buf from HLOS Stage-2 page tables
        // during SL_CMD_PREPARE to prevent post-verification tampering; any EL1
        // load or `dc civac` on tz_data triggers an immediate Stage-2 Data Abort.
        // tz_data, tcb_buf, tcg_buf, and .text.Sl were already cleaned to PoC in
        // sl_create_data() and flush_memory_regions() before SL_CMD_PREPARE.
        (void)sl_smc(&gSl, SL_CMD_LAUNCH);
        for (;;) {
            __asm__ volatile("wfe");
        }
    }

    // Resumed in EL2 VHE mode (DAIF masked) via sl_el2_entry -> sl_longjmp_el2.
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
    gRT = SystemTable->RuntimeServices;

    if (current_el() == 2ULL) {
        con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: already EL2; hook not needed\r\n");
        return EFI_SUCCESS;
    }

    // Do not filter on SystemTable->FirmwareVendor: OEM BIOSes (e.g. Huawei
    // MateBook E Go GK-W7X BIOS 9.01) report OEM vendor strings rather than
    // "Qualcomm", while SL_CMD_IS_AVAILABLE authoritatively probes QHEE.
    void *tcb_buf = NULL;
    UINTN tcb_size = 0;
    EFI_STATUS status = load_tcblaunch(ImageHandle, &tcb_buf, &tcb_size);
    if (EFI_ERROR(status)) {
        con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: tcblaunch.exe not found or invalid\r\n");
        return status;
    }

    status = sl_create_data(gBS, tcb_buf, tcb_size, &gSl);
    gBS->FreePool(tcb_buf);
    if (EFI_ERROR(status)) {
        con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: sl_create_data failed\r\n");
        return status;
    }

    if (sl_smc(&gSl, SL_CMD_IS_AVAILABLE) != 0ULL) {
        sl_free_data(gBS, &gSl);
        con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: SL_CMD_IS_AVAILABLE rejected\r\n");
        return EFI_UNSUPPORTED;
    }

    status = reserve_map();
    if (EFI_ERROR(status) || !gMap.data) {
        sl_free_data(gBS, &gSl);
        return EFI_OUT_OF_RESOURCES;
    }
    uint32_t crc = gBS->Hdr.CRC32;
    gOrigLoadImage        = gBS->LoadImage;
    gOrigStartImage       = gBS->StartImage;
    gOrigGetMemoryMap     = gBS->GetMemoryMap;
    gOrigExitBootServices = gBS->ExitBootServices;
    gBS->LoadImage        = hooked_load_image;
    gBS->StartImage       = hooked_start_image;
    gBS->GetMemoryMap     = hooked_get_memory_map;
    gBS->ExitBootServices = hooked_exit_boot_services;
    gBS->Hdr.CRC32        = 0;
    if (!gBS->CalculateCrc32 ||
        EFI_ERROR(gBS->CalculateCrc32(gBS, gBS->Hdr.HeaderSize, &gBS->Hdr.CRC32))) {
        gBS->ExitBootServices = gOrigExitBootServices;
        gBS->GetMemoryMap = gOrigGetMemoryMap;
        gBS->StartImage = gOrigStartImage;
        gBS->LoadImage = gOrigLoadImage;
        gBS->Hdr.CRC32 = crc;
        gBS->FreePool(gMap.data);
        sl_free_data(gBS, &gSl);
        return EFI_LOAD_ERROR;
    }

    con_puts(SystemTable, u"GAOKUN3-SLBOUNCE: EL1->EL2 ExitBootServices hook armed [DB2]\r\n");
    return EFI_SUCCESS;
}
