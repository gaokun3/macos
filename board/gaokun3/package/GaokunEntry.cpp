// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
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
struct Buffer {
    IOBufferMemoryDescriptor *mem = nullptr;
    bool prepared = false;
    bool take(gaokun::Span &span, size_t n) {
        auto options = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone |
                       kIOMemoryPhysicallyContiguous;
        mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, options, n, 0xffffffc000ULL);
        if (!mem || mem->prepare() != kIOReturnSuccess) return false;
        prepared = true;
        IOByteCount bytes = 0;
        span = {mem->getBytesNoCopy(), mem->getPhysicalSegment(0, &bytes, kIOMemoryMapperNone), n};
        return bytes >= n && span.cpu && span.pa;
    }
    ~Buffer() {
        if (prepared) mem->complete();
        OSSafeReleaseNULL(mem);
    }
};
void inspect() {
    using namespace gaokun;
    // The cold-start state exceeds a small kernel stack. The tables stay
    // private to this worker. No DMA or device activation is permitted here.
    Buffer heap,cmd,pt0,pt1;
    Inputs input = {{gmu,sizeof(gmu)}, {sqe,sizeof(sqe)}, {zap,sizeof(zap)}, {}, {}, {}};
    if(!heap.take(input.heap,heapBytes) || !cmd.take(input.command,commandBytes) ||
       !pt0.take(input.pt[0],tableBytes) || !pt1.take(input.pt[1],tableBytes)) {
        IOLog("GaokunA690: no private contiguous memory, skipped\n");
        return;
    }
    Device *dev = static_cast<Device *>(IOMallocZero(sizeof(Device)));
    if (!dev) return;
    const auto status = prepare(*dev,input);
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
