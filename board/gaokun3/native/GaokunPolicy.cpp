// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from UniXNU-sheng SourceRootPolicies. Pin the complete board-specific bundle digest.
#include <IOKit/IOService.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include <vm/vm_kern.h>
#include <vm/vm_map.h>
#include <vm/vm_kern_xnu.h>
#include <mach/mach_vm.h>
#include <libkern/crypto/sha2.h>
#include "GaokunImages.h"
namespace GkImages {
const uint8_t *loadPolicy();
const uint8_t *loadPolicy() {
    IORegistryEntry *entry = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    if (!entry) return nullptr;
    OSData *property = OSDynamicCast(OSData, entry->getProperty("RootPolicies"));
    uint64_t physical = 0, length = 0;
    if (property && property->getLength() == 16) {
        const auto *data = static_cast<const uint8_t *>(property->getBytesNoCopy());
        memcpy(&physical,data,sizeof(physical));
        memcpy(&length,data+8,sizeof(length));
    }
    entry->release();
    if (!physical || (physical & 16383) || length != prefix+hashBytes ||
        physical > UINT64_MAX - length) return nullptr;
    IOMemoryDescriptor *descriptor = IOMemoryDescriptor::withPhysicalAddress(physical, length, kIODirectionIn);
    if (!descriptor) return nullptr;
    IOMemoryMap *mapping = descriptor->map();
    if (!mapping) { descriptor->release(); return nullptr; }
    vm_offset_t allocation = 0;
    const vm_size_t allocationBytes = round_page(static_cast<vm_size_t>(length));
    const kern_return_t allocated = kmem_alloc(kernel_map, &allocation, allocationBytes,
        static_cast<kma_flags_t>(KMA_KOBJECT | KMA_DATA), VM_KERN_MEMORY_SECURITY);
    if (allocated == KERN_SUCCESS)
        memcpy(reinterpret_cast<void *>(allocation), reinterpret_cast<const void *>(mapping->getVirtualAddress()), length);
    mapping->release();
    descriptor->release();
    if (allocated != KERN_SUCCESS) return nullptr;
    // Protect the copied bytes before authenticating; later firmware or source
    // mappings cannot alter the data from which we publish policy pointers.
    if (mach_vm_protect(kernel_map, allocation, allocationBytes, TRUE, VM_PROT_READ) != KERN_SUCCESS)
        return nullptr;
    const auto *bytes = reinterpret_cast<const uint8_t *>(allocation);
    uint8_t digest[32];
    SHA256_CTX sha;
    SHA256_Init(&sha);
    SHA256_Update(&sha,bytes,length);
    SHA256_Final(digest,&sha);
    if (memcmp(digest,policyDigest,32)) {
        IOLog("D31: RootPolicies digest rejected\n");
        return nullptr;
    }
    IOLog("D31: pinned root payloads verified, %u chunks\n",hashBytes/32);
    return bytes+prefix;
}
} // namespace GkImages
