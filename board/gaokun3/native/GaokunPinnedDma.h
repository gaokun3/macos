// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
extern "C" uint64_t vm_first_phys;
extern "C" unsigned int pmap_cache_attributes(ppnum_t);
extern "C" boolean_t pmap_valid_address(uint64_t);

namespace gaokun {
inline uint64_t pasMetadataMask() {
    return vm_first_phys < 0xff000000ULL ? 0xffffc000ULL : 0xfffffc000ULL;
}
// Physical spans use the XNU page granule. The 4 KiB SMMU leaves are
// constructed separately by prepare(). No cache-mode repair or force mapping.
struct PinnedDma {
    PinnedDma() = default;
    PinnedDma(const PinnedDma &) = delete;
    PinnedDma &operator=(const PinnedDma &) = delete;
    IOBufferMemoryDescriptor *mem = nullptr;
    IOMemoryMap *map = nullptr;
    bool prepared = false;
    unsigned checked = 0, lastAttr = UINT32_MAX;
    template<class Span> bool take(Span &span, size_t n, bool wc, uint64_t mask=0xfffffc000ULL) {
        auto options = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone |
                       kIOMemoryPhysicallyContiguous;
        if (wc) options |= kIOMapWriteCombineCache;
        mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, n, mask);
        if (!mem || mem->prepare() != kIOReturnSuccess) return false;
        prepared = true;
        IOByteCount bytes = 0;
        span = {mem->getBytesNoCopy(), mem->getPhysicalSegment(0, &bytes, kIOMemoryMapperNone), n};
        if (bytes < n || !span.cpu || !span.pa || ((n | span.pa) & 0x3fff)) return false;
        if (wc) {
            map = mem->createMappingInTask(kernel_task, 0, kIOMapAnywhere | kIOMapWriteCombineCache);
            if (!map || map->getLength() != n || map->getPhysicalAddress() != span.pa) return false;
            span.cpu = reinterpret_cast<void *>(map->getVirtualAddress());
        }
        return span.cpu && !(uintptr_t(span.cpu) & 0x3fff);
    }
    // Queues may be scattered. A nonzero first PA additionally requires a
    // contiguous span, as for PAS metadata. Never repair a mismatched alias.
    static bool verifyPages(IOBufferMemoryDescriptor *descriptor, size_t bytes,
                            uint64_t first, bool wc, unsigned &count, unsigned &attr) {
        count = 0;
        attr = UINT32_MAX;
        if (!descriptor || !bytes || PAGE_SIZE != 16384 || PAGE_SHIFT != 14 ||
            bytes % PAGE_SIZE || descriptor->getLength() < bytes) return false;
        for (size_t off = 0; off < bytes; off += PAGE_SIZE) {
            IOByteCount length = 0;
            const auto pa = descriptor->getPhysicalSegment(off, &length, kIOMemoryMapperNone);
            if (!pa || (pa & PAGE_MASK) || length < PAGE_SIZE || !pmap_valid_address(pa) ||
                (first && (pa < first || pa - first != off))) return false;
            attr = pmap_cache_attributes(ppnum_t(pa >> PAGE_SHIFT)) & VM_WIMG_MASK;
            if (attr != (wc ? VM_WIMG_WCOMB : VM_WIMG_COPYBACK)) return false;
            ++count;
        }
        return true;
    }
    template<class Span> bool verify(const Span &span, bool wc) {
        return prepared && span.pa && verifyPages(mem,span.bytes,span.pa,wc,checked,lastAttr);
    }
    // Transfer prepared ownership to a long-lived trivial slot (caller must complete/release).
    void detach(IOBufferMemoryDescriptor *&outMem, IOMemoryMap *&outMap) {
        outMem = mem;
        outMap = map;
        mem = nullptr;
        map = nullptr;
        prepared = false;
    }
    // Only on failed hardware shutdown. No access is safe before reboot.
    void retainForReboot() {
        mem = nullptr;
        map = nullptr;
        prepared = false;
    }
    ~PinnedDma() {
        OSSafeReleaseNULL(map);
        if (prepared) mem->complete();
        OSSafeReleaseNULL(mem);
    }
};
} // namespace gaokun
