// SPDX-License-Identifier: BSD-3-Clause
// Minimal standalone UEFI ARM64 declarations for Gaokun3SlBounce.efi.
// Eliminates any dependency on EDK2 or gnu-efi when building with clang + lld-link.

#ifndef GAOKUN3_EFI_MIN_H
#define GAOKUN3_EFI_MIN_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef uint64_t UINTN;
typedef int64_t  INTN;
typedef uint64_t EFI_STATUS;
typedef void    *EFI_HANDLE;
typedef void    *EFI_EVENT;
typedef uint64_t EFI_PHYSICAL_ADDRESS;
typedef uint64_t EFI_VIRTUAL_ADDRESS;
typedef uint16_t CHAR16;

#define EFI_MEMORY_RP 0x0000000000002000ULL
#define EFIAPI
#define EFI_ERROR_BIT        (1ULL << 63)
#define EFI_ERROR(s)         (((s) & EFI_ERROR_BIT) != 0)
#define EFI_SUCCESS          0ULL
#define EFI_LOAD_ERROR       (EFI_ERROR_BIT | 1ULL)
#define EFI_INVALID_PARAMETER (EFI_ERROR_BIT | 2ULL)
#define EFI_UNSUPPORTED      (EFI_ERROR_BIT | 3ULL)
#define EFI_BUFFER_TOO_SMALL (EFI_ERROR_BIT | 5ULL)
#define EFI_NOT_READY        (EFI_ERROR_BIT | 6ULL)
#define EFI_OUT_OF_RESOURCES (EFI_ERROR_BIT | 9ULL)
#define EFI_NOT_FOUND        (EFI_ERROR_BIT | 14ULL)

typedef struct {
    uint32_t Data1;
    uint16_t Data2;
    uint16_t Data3;
    uint8_t  Data4[8];
} EFI_GUID;

typedef struct {
    uint64_t Signature;
    uint32_t Revision;
    uint32_t HeaderSize;
    uint32_t CRC32;
    uint32_t Reserved;
} EFI_TABLE_HEADER;

typedef enum {
    AllocateAnyPages,
    AllocateMaxAddress,
    AllocateAddress,
    MaxAllocateType
} EFI_ALLOCATE_TYPE;

typedef enum {
    EfiReservedMemoryType,
    EfiLoaderCode,
    EfiLoaderData,
    EfiBootServicesCode,
    EfiBootServicesData,
    EfiRuntimeServicesCode,
    EfiRuntimeServicesData,
    EfiConventionalMemory,
    EfiUnusableMemory,
    EfiACPIReclaimMemory,
    EfiACPIMemoryNVS,
    EfiMemoryMappedIO,
    EfiMemoryMappedIOPortSpace,
    EfiPalCode,
    EfiPersistentMemory,
    EfiMaxMemoryType
} EFI_MEMORY_TYPE;

typedef struct {
    uint32_t             Type;
    uint32_t             Pad;
    EFI_PHYSICAL_ADDRESS PhysicalStart;
    EFI_VIRTUAL_ADDRESS  VirtualStart;
    uint64_t             NumberOfPages;
    uint64_t             Attribute;
} EFI_MEMORY_DESCRIPTOR;

typedef struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL;
struct _EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL {
    EFI_STATUS (EFIAPI *Reset)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, bool ExtendedVerification);
    EFI_STATUS (EFIAPI *OutputString)(EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *This, const CHAR16 *String);
};

#define EFI_VARIABLE_NON_VOLATILE        0x00000001U
#define EFI_VARIABLE_BOOTSERVICE_ACCESS  0x00000002U
#define EFI_VARIABLE_RUNTIME_ACCESS      0x00000004U

typedef EFI_STATUS (EFIAPI *EFI_GET_MEMORY_MAP)(
    UINTN *MemoryMapSize,
    EFI_MEMORY_DESCRIPTOR *MemoryMap,
    UINTN *MapKey,
    UINTN *DescriptorSize,
    uint32_t *DescriptorVersion
);

typedef EFI_STATUS (EFIAPI *EFI_IMAGE_LOAD)(
    uint8_t BootPolicy,
    EFI_HANDLE ParentImageHandle,
    void *DevicePath,
    void *SourceBuffer,
    UINTN SourceSize,
    EFI_HANDLE *ImageHandle
);

typedef EFI_STATUS (EFIAPI *EFI_IMAGE_START)(
    EFI_HANDLE ImageHandle,
    UINTN *ExitDataSize,
    CHAR16 **ExitData
);

typedef EFI_STATUS (EFIAPI *EFI_EXIT_BOOT_SERVICES)(
    EFI_HANDLE ImageHandle,
    UINTN MapKey
);

typedef struct {
    EFI_TABLE_HEADER Hdr;

    // Task Priority Services
    void *RaiseTPL;
    void *RestoreTPL;

    // Memory Services
    EFI_STATUS (EFIAPI *AllocatePages)(
        EFI_ALLOCATE_TYPE Type,
        EFI_MEMORY_TYPE MemoryType,
        UINTN Pages,
        EFI_PHYSICAL_ADDRESS *Memory
    );
    EFI_STATUS (EFIAPI *FreePages)(EFI_PHYSICAL_ADDRESS Memory, UINTN Pages);
    EFI_GET_MEMORY_MAP GetMemoryMap;
    EFI_STATUS (EFIAPI *AllocatePool)(EFI_MEMORY_TYPE PoolType, UINTN Size, void **Buffer);
    EFI_STATUS (EFIAPI *FreePool)(void *Buffer);

    // Event & Timer Services
    void *CreateEvent;
    void *SetTimer;
    void *WaitForEvent;
    void *SignalEvent;
    void *CloseEvent;
    void *CheckEvent;

    // Protocol Handler Services
    void *InstallProtocolInterface;
    void *ReinstallProtocolInterface;
    void *UninstallProtocolInterface;
    EFI_STATUS (EFIAPI *HandleProtocol)(EFI_HANDLE Handle, const EFI_GUID *Protocol, void **Interface);
    void *Reserved;
    void *RegisterProtocolNotify;
    void *LocateHandle;
    void *LocateDevicePath;
    void *InstallConfigurationTable;

    // Image Services
    EFI_IMAGE_LOAD LoadImage;
    EFI_IMAGE_START StartImage;
    void *Exit;
    void *UnloadImage;
    EFI_EXIT_BOOT_SERVICES ExitBootServices;

    // Miscellaneous Services
    void *GetNextMonotonicCount;
    void *Stall;
    void *SetWatchdogTimer;

    // DriverSupport Services
    void *ConnectController;
    void *DisconnectController;

    // Open and Close Protocol Services
    void *OpenProtocol;
    void *CloseProtocol;
    void *OpenProtocolInformation;

    // Library Services
    void *ProtocolsPerHandle;
    void *LocateHandleBuffer;
    EFI_STATUS (EFIAPI *LocateProtocol)(const EFI_GUID *Protocol, void *Registration, void **Interface);
    void *InstallMultipleProtocolInterfaces;
    void *UninstallMultipleProtocolInterfaces;

    // 32-bit CRC Services
    EFI_STATUS (EFIAPI *CalculateCrc32)(const void *Data, UINTN DataSize, uint32_t *Crc32);

    // Miscellaneous Services
    void (EFIAPI *CopyMem)(void *Destination, const void *Source, UINTN Length);
    void (EFIAPI *SetMem)(void *Buffer, UINTN Size, uint8_t Value);
    void *CreateEventEx;
} EFI_BOOT_SERVICES;

_Static_assert(__builtin_offsetof(EFI_BOOT_SERVICES, GetMemoryMap) == 0x38,
               "EFI_BOOT_SERVICES.GetMemoryMap offset mismatch");
_Static_assert(__builtin_offsetof(EFI_BOOT_SERVICES, LoadImage) == 0xC8,
               "EFI_BOOT_SERVICES.LoadImage offset mismatch");
_Static_assert(__builtin_offsetof(EFI_BOOT_SERVICES, StartImage) == 0xD0,
               "EFI_BOOT_SERVICES.StartImage offset mismatch");
_Static_assert(__builtin_offsetof(EFI_BOOT_SERVICES, ExitBootServices) == 0xE8,
               "EFI_BOOT_SERVICES.ExitBootServices offset mismatch");

typedef struct {
    EFI_TABLE_HEADER Hdr;

    // Time Services
    void *GetTime;
    void *SetTime;
    void *GetWakeupTime;
    void *SetWakeupTime;

    // Virtual Memory Services
    void *SetVirtualAddressMap;
    void *ConvertPointer;

    // Variable Services
    EFI_STATUS (EFIAPI *GetVariable)(
        const CHAR16 *VariableName,
        const EFI_GUID *VendorGuid,
        uint32_t *Attributes,
        UINTN *DataSize,
        void *Data
    );
    void *GetNextVariableName;
    EFI_STATUS (EFIAPI *SetVariable)(
        const CHAR16 *VariableName,
        const EFI_GUID *VendorGuid,
        uint32_t Attributes,
        UINTN DataSize,
        void *Data
    );
} EFI_RUNTIME_SERVICES;

_Static_assert(__builtin_offsetof(EFI_RUNTIME_SERVICES, GetVariable) == 0x48,
               "EFI_RUNTIME_SERVICES.GetVariable offset mismatch");
_Static_assert(__builtin_offsetof(EFI_RUNTIME_SERVICES, SetVariable) == 0x58,
               "EFI_RUNTIME_SERVICES.SetVariable offset mismatch");

typedef struct {
    EFI_TABLE_HEADER                 Hdr;
    CHAR16                          *FirmwareVendor;
    uint32_t                         FirmwareRevision;
    EFI_HANDLE                       ConsoleInHandle;
    void                            *ConIn;
    EFI_HANDLE                       ConsoleOutHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *ConOut;
    EFI_HANDLE                       StandardErrorHandle;
    EFI_SIMPLE_TEXT_OUTPUT_PROTOCOL *StdErr;
    EFI_RUNTIME_SERVICES            *RuntimeServices;
    EFI_BOOT_SERVICES               *BootServices;
    UINTN                            NumberOfTableEntries;
    void                            *ConfigurationTable;
} EFI_SYSTEM_TABLE;

_Static_assert(__builtin_offsetof(EFI_SYSTEM_TABLE, RuntimeServices) == 0x58,
               "EFI_SYSTEM_TABLE.RuntimeServices offset mismatch");
_Static_assert(__builtin_offsetof(EFI_SYSTEM_TABLE, BootServices) == 0x60,
               "EFI_SYSTEM_TABLE.BootServices offset mismatch");

typedef struct {
    uint32_t          Revision;
    EFI_HANDLE        ParentHandle;
    EFI_SYSTEM_TABLE *SystemTable;
    EFI_HANDLE        DeviceHandle;
    void             *FilePath;
    void             *Reserved;
    uint32_t          LoadOptionsSize;
    void             *LoadOptions;
    void             *ImageBase;
    uint64_t          ImageSize;
    EFI_MEMORY_TYPE   ImageCodeType;
    EFI_MEMORY_TYPE   ImageDataType;
    void             *Unload;
} EFI_LOADED_IMAGE_PROTOCOL;

_Static_assert(__builtin_offsetof(EFI_LOADED_IMAGE_PROTOCOL, FilePath) == 0x20,
               "EFI_LOADED_IMAGE_PROTOCOL.FilePath offset mismatch");

#define EFI_DP_MEDIA_TYPE        0x04U
#define EFI_DP_FILEPATH_SUBTYPE  0x04U
#define EFI_DP_END_TYPE          0x7FU
#define EFI_DP_END_INSTANCE      0x01U
#define EFI_DP_END_ENTIRE        0xFFU

typedef struct _EFI_FILE_PROTOCOL EFI_FILE_PROTOCOL;
struct _EFI_FILE_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (EFIAPI *Open)(
        EFI_FILE_PROTOCOL *This,
        EFI_FILE_PROTOCOL **NewHandle,
        const CHAR16 *FileName,
        uint64_t OpenMode,
        uint64_t Attributes
    );
    EFI_STATUS (EFIAPI *Close)(EFI_FILE_PROTOCOL *This);
    void *Delete;
    EFI_STATUS (EFIAPI *Read)(EFI_FILE_PROTOCOL *This, UINTN *BufferSize, void *Buffer);
    void *Write;
    void *GetPosition;
    void *SetPosition;
    EFI_STATUS (EFIAPI *GetInfo)(
        EFI_FILE_PROTOCOL *This,
        const EFI_GUID *InformationType,
        UINTN *BufferSize,
        void *Buffer
    );
};

typedef struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;
struct _EFI_SIMPLE_FILE_SYSTEM_PROTOCOL {
    uint64_t Revision;
    EFI_STATUS (EFIAPI *OpenVolume)(
        EFI_SIMPLE_FILE_SYSTEM_PROTOCOL *This,
        EFI_FILE_PROTOCOL **Root
    );
};

typedef struct {
    uint64_t Size;
    uint64_t FileSize;
    uint64_t PhysicalSize;
    uint8_t  CreateTime[16];
    uint8_t  LastAccessTime[16];
    uint8_t  ModificationTime[16];
    uint64_t Attribute;
    CHAR16   FileName[1];
} EFI_FILE_INFO;

#define EFI_FILE_MODE_READ 0x0000000000000001ULL

static const EFI_GUID gEfiLoadedImageProtocolGuid = {
    0x5B1B31A1, 0x9562, 0x11D2, {0x8E, 0x3F, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}
};
static const EFI_GUID gEfiSimpleFileSystemProtocolGuid = {
    0x0964E5B22, 0x6459, 0x11D2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}
};
static const EFI_GUID gEfiFileInfoGuid = {
    0x09576E92, 0x6D3F, 0x11D2, {0x8E, 0x39, 0x00, 0xA0, 0xC9, 0x69, 0x72, 0x3B}
};

#endif // GAOKUN3_EFI_MIN_H
