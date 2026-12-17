// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
extern "C" unsigned int pmap_cache_attributes(ppnum_t);
extern "C" boolean_t pmap_valid_address(uint64_t);
#include <pexpert/pexpert.h>
#include "GaokunA690.h"
#include "Firmware.h"

extern "C" void gaokun_platform_probe(void);
extern "C" void gaokun_check_timers(void);
#if GK3_CLOCK_VM
extern "C" void gaokun_clock_interface_probe(void);
#endif
#if GK3_CPU_METAL
extern "C" void gaokun_cpu_metal_probe(void);
#endif
#if GK3_STORAGE_VM
extern "C" void gaokun_nvme_probe(void);
#endif
namespace {
// Physical spans use the XNU page granule. The 4 KiB SMMU leaves are
// constructed separately by prepare(). No cache-mode repair or force mapping.
struct Buffer {
    IOBufferMemoryDescriptor *mem = nullptr;
    IOMemoryMap *map = nullptr;
    bool prepared = false;
    unsigned checked = 0, lastAttr = UINT32_MAX;
    bool take(gaokun::Span &span, size_t n, bool wc) {
        auto options = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone |
                       kIOMemoryPhysicallyContiguous;
        if (wc) options |= kIOMapWriteCombineCache;
        mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, n, 0xffffffc000ULL);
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
    bool verify(const gaokun::Span &span, bool wc) {
        if (PAGE_SIZE != 16384 || PAGE_SHIFT != 14 || !prepared) return false;
        checked = 0;
        for (size_t off = 0; off < span.bytes; off += 16384) {
            IOByteCount length = 0;
            const auto pa = mem->getPhysicalSegment(off, &length, kIOMemoryMapperNone);
            if (pa != span.pa + off || length < 16384 || !pmap_valid_address(pa)) return false;
            lastAttr = pmap_cache_attributes(ppnum_t(pa >> 14)) & VM_WIMG_MASK;
            if (lastAttr != (wc ? VM_WIMG_WCOMB : VM_WIMG_COPYBACK)) return false;
            ++checked;
        }
        return true;
    }
    ~Buffer() {
        OSSafeReleaseNULL(map);
        if (prepared) mem->complete();
        OSSafeReleaseNULL(mem);
    }
};
void inspect() {
    using namespace gaokun;
    // Non-activating memory test. The SMMU configuration describes NC data
    // and coherent page table walks. All mappings are private to this worker.
    unsigned test = 0;
    const bool dma = PE_parse_boot_argn("gaokun-dma-check", &test, sizeof(test)) && test == 1;
    Buffer heap,cmd,pt0,pt1;
    Inputs input = {{gmu,sizeof(gmu)}, {sqe,sizeof(sqe)}, {zap,sizeof(zap)}, {}, {}, {}};
    if(!heap.take(input.heap,heapBytes,dma) || !cmd.take(input.command,commandBytes,dma) ||
       !pt0.take(input.pt[0],tableBytes,false) || !pt1.take(input.pt[1],tableBytes,false)) {
        IOLog("GaokunA690: no private contiguous memory, skipped\n");
        return;
    }
    auto validate = [&](unsigned pass) {
        bool ok = heap.verify(input.heap,true) && cmd.verify(input.command,true) &&
                  pt0.verify(input.pt[0],false) && pt1.verify(input.pt[1],false);
        IOLog("GaokunA690: dma pass=%u ok=%u pages=%u/%u/%u/%u attrs=%x/%x/%x/%x\n",
              pass, unsigned(ok), heap.checked, cmd.checked, pt0.checked, pt1.checked,
              heap.lastAttr, cmd.lastAttr, pt0.lastAttr, pt1.lastAttr);
        return ok;
    };
    if (dma && !validate(1)) return;
    Device *dev = static_cast<Device *>(IOMallocZero(sizeof(Device)));
    if (!dev) return;
    const auto status = prepare(*dev,input);
    if (dma && status == Failure::None) {
        __asm__ volatile("dsb sy" ::: "memory");
        if (!validate(2)) {
            IOFree(dev,sizeof(Device));
            return;
        }
    }
    IOLog("GaokunA690: offline status=%u tables=%lu/%lu votes=%u/%u zap=%llu submitted=%u\n",
          unsigned(status),(unsigned long)dev->bank[0].tables.leaf_pages,
          (unsigned long)dev->bank[1].tables.leaf_pages,dev->hfi.gpu_count,dev->hfi.gmu_count,
          (unsigned long long)dev->metadataBytes,dev->cpSubmissions);
    IOFree(dev,sizeof(Device));
}
void worker(void *, wait_result_t) {
    unsigned check = 0;
    if (PE_parse_boot_argn("gaokun-timer-check", &check, sizeof(check)) && check == 1)
        gaokun_check_timers();
    inspect();
#if GK3_CLOCK_VM
    gaokun_clock_interface_probe();
#endif
#if GK3_CPU_METAL
    gaokun_cpu_metal_probe();
#endif
#if GK3_STORAGE_VM
    gaokun_nvme_probe();
#endif
    thread_terminate(current_thread());
}
}
extern "C" void gaokun_platform_probe(void) {
    static unsigned once;
    unsigned mode=0;
    if(!PE_parse_boot_argn("gaokun-a690",&mode,sizeof(mode)) || mode!=1 ||
       __atomic_exchange_n(&once,1u,__ATOMIC_ACQ_REL))return;
    thread_t thread=nullptr;
    if(kernel_thread_start(worker,nullptr,&thread)==KERN_SUCCESS) thread_deallocate(thread);
}
