// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <kern/thread.h>
#include <mach/vm_param.h>
#include <vm/memory_types.h>
extern "C" uint64_t vm_first_phys;
extern "C" unsigned int pmap_cache_attributes(ppnum_t);
extern "C" boolean_t pmap_valid_address(uint64_t);
#include <pexpert/pexpert.h>
#include "GaokunResources.h"
#include "GaokunCp.h"
#include "Firmware.h"

#if GK3_RELAY_VM
namespace gaokun { void relayVm(const Device &); }
#endif
extern "C" void gaokun_platform_probe(void);
extern "C" void gaokun_check_timers(void);
#if GK3_IRQ_VM
extern "C" void gaokun_irq_vm(void);
#endif
#if GK3_CLOCK_VM
extern "C" void gaokun_clock_interface_probe(void);
#endif
#if GK3_CPU_METAL
extern "C" void gaokun_cpu_metal_probe(void);
#endif
#if GK3_DEVICE
extern "C" void gaokun_session_start(void);
extern "C" void gaokun_power_install(void);
extern "C" void gaokun_gpu_log(const char *,...) __attribute__((format(printf,1,2)));
#endif
#if GK3_STORAGE_VM || GK3_DEVICE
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
    bool take(gaokun::Span &span, size_t n, bool wc, uint64_t mask=0xfffffc000ULL) {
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
// Device contains self-references into its translation tables. Never copy it
// or release buffers on worker exit following a claim, even on a failed boot.
struct Resident {
    Buffer heap, cmd, pt0, pt1, pas;
    gaokun::Device device{};
    gaokun::Cp cp{};
    bool validate(const gaokun::Inputs &input, unsigned pass) {
        bool ok = heap.verify(input.heap, true) && cmd.verify(input.command, true) &&
                  pt0.verify(input.pt[0], false) && pt1.verify(input.pt[1], false);
        IOLog("GaokunA690: dma pass=%u ok=%u pages=%u/%u/%u/%u attrs=%x/%x/%x/%x\n",
              pass, unsigned(ok), heap.checked, cmd.checked, pt0.checked, pt1.checked,
              heap.lastAttr, cmd.lastAttr, pt0.lastAttr, pt1.lastAttr);
        return ok;
    }
    // Exercise the very same publication and acquisition code used by the
    // board adapter, before any resources or physical devices are claimed.
    bool verifyDma(const gaokun::Inputs &in) {
        using namespace gaokun;
        auto cmdSpan = [&](size_t off, size_t bytes) -> Span {
            return {static_cast<uint8_t *>(in.command.cpu)+off, in.command.pa+off, bytes};
        };
        const Span ring = cmdSpan(0, 32768), fence = cmdSpan(fenceVa-ringVa, 4096);
        const Span scratch = cmdSpan(scratchVa-ringVa, 4096), sqe = cmdSpan(sqeVa-ringVa, 0xb000);
        const Span meta = cmdSpan(0x10000, 0x4000);
        const Span publish[] = {in.heap, in.command, in.pt[0], in.pt[1], ring, fence, scratch, sqe, meta};
        for (auto &range : publish)
            if (syncOwned(in,range,false)) return false;
        return !syncOwned(in,fence,true) && !syncOwned(in,scratch,true);
    }
    gaokun::Failure prepareMemory(bool dma) {
        using namespace gaokun;
        Inputs input = {{gmu,sizeof(gmu)}, {sqe,sizeof(sqe)}, {zap,sizeof(zap)}, {}, {}, {}};
        if (!heap.take(input.heap, heapBytes, dma) || !cmd.take(input.command, commandBytes, dma) ||
            !pt0.take(input.pt[0], tableBytes, false) || !pt1.take(input.pt[1], tableBytes, false) ||
            (dma && !validate(input, 1))) return Failure::InvalidMemory;
        Failure status = prepare(device, input);
        if (dma && status == Failure::None) {
            __asm__ volatile("dsb sy" ::: "memory");
            if (!validate(input, 2) || !verifyDma(input)) return Failure::InvalidMemory;
            if (auditTables(device, false)) return Failure::Table;
            const auto &graphics=device.bank[0].audit.lower;
            const auto &gmuTable=device.bank[1].audit.lower;
            IOLog("GaokunA690: private descriptors=%lu/%lu leaves=%lu/%lu\n",
                  (unsigned long)graphics.descriptor_reads,(unsigned long)gmuTable.descriptor_reads,
                  (unsigned long)graphics.leaf_pages,(unsigned long)gmuTable.leaf_pages);
        }
        return status;
    }
};

[[maybe_unused]] void reportOffline(gaokun::Failure status, const gaokun::Device &dev) {
    IOLog("GaokunA690: offline status=%u tables=%lu/%lu votes=%u/%u zap=%llu submitted=%u\n",
          unsigned(status),(unsigned long)dev.bank[0].tables.leaf_pages,
          (unsigned long)dev.bank[1].tables.leaf_pages,dev.hfi.gpu_count,dev.hfi.gmu_count,
          (unsigned long long)dev.metadataBytes,dev.cpSubmissions);
}

Resident *resident;
unsigned ownerAttempted;
} // namespace

gaokun::Failure gaokun::attachResident(Platform &p) {
    if (__atomic_exchange_n(&ownerAttempted, 1u, __ATOMIC_ACQ_REL)) return Failure::State;
    Resident *run = new Resident;
    if (!run) return Failure::InvalidMemory;
#if GK3_DEVICE
    gaokun_gpu_log("allocating DMA heap and command ring");
#endif
    auto status = run->prepareMemory(true);
    if (status == Failure::None) {
#if GK3_DEVICE
        gaokun_gpu_log("firmware verified, DMA pages=%u/%u tables=%u/%u",run->heap.checked,
                       run->cmd.checked,run->pt0.checked,run->pt1.checked);
#else
        reportOffline(status, run->device);
#endif
        // The PAS call can temporarily protect its metadata. Give SCM
        // an independent pinned NC page for the entire boot. Never borrow
        // RAM excluded by UEFI, or truncate a physical address for SMC64.
        const bool low=vm_first_phys<0xff000000ULL;
        const uint64_t mask=low?0xffffc000ULL:0xfffffc000ULL;
        if (!run->pas.take(p.zap.metadata,0x4000,true,mask) ||
            !run->pas.verify(p.zap.metadata,true) ||
            (p.zap.metadata.pa & ~mask)) {
            status=Failure::InvalidMemory;
        } else {
#if GK3_DEVICE
            gaokun_gpu_log("PAS isolated NC page low=%u dma32=%u bytes=%llu",
                unsigned(low),unsigned(p.zap.metadata.pa<0x100000000ULL),
                (unsigned long long)run->device.metadataBytes);
#endif
            status = startHardware(run->device, p, run->cp);
        }
    }
    const auto &d = run->device;
#if GK3_DEVICE
    if (status==Failure::InvalidMemory)
        gaokun_gpu_log("DMA validation pages=%u/%u/%u/%u attrs=%x/%x/%x/%x",
                       run->heap.checked,run->cmd.checked,run->pt0.checked,run->pt1.checked,
                       run->heap.lastAttr,run->cmd.lastAttr,run->pt0.lastAttr,run->pt1.lastAttr);
#endif
    // p.device is set before the first mapping/claim attempt. A failed claim
    // can have side effects that are not captured in d.retain yet.
    bool keep = p.device == &d || d.retain || d.claimed;
    IOLog("GaokunA690: resident status=%u step=%u detail=%d submitted=%u completed=%u pinned=%u\n",
          unsigned(status), unsigned(d.step), d.detail, d.cpSubmissions, d.cpCompleted, unsigned(keep));
#if GK3_DEVICE
    // An IRQ only records a source and masks it. Capture the first fault
    // on this worker, before a reset or an attempt to release the banks.
    if (status!=Failure::None && p.held && d.step>=Step::Translation &&
        p.rsc.stage==Rsc::Ready && p.io[5].register_bytes==0x20000) {
        auto &io=p.io[5];
        uint32_t id1=0,gfsr=0;
        if (!io.read32(io.cookie,0x24,&id1) && id1==0x3000000a &&
            !io.read32(io.cookie,0x48,&gfsr)) {
            for (unsigned bank=0;bank<2;++bank) {
                const unsigned cb=0x10000+bank*0x1000;
                uint32_t fsr=0,syn0=0,syn1=0,sid=0;
                uint64_t far=0;
                if (io.read32(io.cookie,cb+0x58,&fsr) ||
                    io.read64(io.cookie,cb+0x60,&far) ||
                    io.read32(io.cookie,cb+0x68,&syn0) ||
                    io.read32(io.cookie,cb+0x6c,&syn1) ||
                    io.read32(io.cookie,0x1400+4*bank,&sid) || io.barrier(io.cookie)) continue;
                // FAR and syndrome registers are not fault evidence when FSR is clear.
                if(!gfsr && !(fsr&0xc00001feu))continue;
                gaokun_gpu_log("fault CB%u gfsr=%x fsr=%x far=%llx syn=%x/%x sid=%x write=%u priv=%u insn=%u",
                    bank,gfsr,fsr,(unsigned long long)far,syn0,syn1,sid,
                    (syn0>>4)&1u,(syn0>>5)&1u,(syn0>>6)&1u);
            }
        }
    }
    gaokun_gpu_log("GMU version=%x init=%x hfi=%x ready=%u ack=%x",
        d.start.load.firmware_version,d.start.load.firmware_init_result,d.start.load.hfi_status,
        d.start.load.firmware_ready_observed,d.start.protocol.acknowledged_stages);
    gaokun_gpu_log("status=%u step=%u detail=%d RSC=%u/%d HFI=%x load=%u PAS=%u smc=%lld svc=%llu irq=%u",
        unsigned(status),unsigned(d.step),d.detail,p.rsc.confirmed,p.rsc.error,
        unsigned(d.start.protocol.acknowledged_stages),unsigned(d.start.load.phase),
        unsigned(p.zap.stage),(long long)p.zap.monitor,(unsigned long long)p.zap.service,p.events.first);
    auto &cp=run->cp;
    const bool verified=status==Failure::None && d.step==Step::CpVerified &&
        d.cpSubmissions && cp.trialFence && cp.trialFence==cp.seen && d.cpCompleted==cp.trialFence &&
        (p.zap.stage==Zap::TrustCleared || p.zap.stage==Zap::Verified) && !faulted(p.events) && !cp.check.src_errors &&
        !cp.check.dst_errors && !cp.check.guard_errors;
    gaokun_gpu_log("submitted=%u completed=%u init=%u trial=%u seen=%u errors=%u/%u/%u verified=%u",
        d.cpSubmissions,d.cpCompleted,cp.initFence,cp.trialFence,cp.seen,
        cp.check.src_errors,cp.check.dst_errors,cp.check.guard_errors,unsigned(verified));
#endif
    if (keep) {
        __atomic_store_n(&resident, run, __ATOMIC_RELEASE);
    } else {
        delete run;
    }
#if GK3_DEVICE
    if(keep && verified) {
        int rc=publishDesktop(p,cp);
        gaokun_gpu_log("desktop publish=%d",rc);
        if(rc)return Failure::Runtime;
    }
#endif
    return status;
}

namespace {
#if !GK3_DEVICE
void inspect() {
    using namespace gaokun;
    unsigned test = 0;
    const bool dma = PE_parse_boot_argn("gaokun-dma-check", &test, sizeof(test)) && test == 1;
    if (dma) {
        // Same memory and ownership path as the physical driver. This private
        // negative control provides no capabilities, handlers or mappings.
        Platform none{};
        const auto rc = attachResident(none);
        IOLog("GaokunA690: absent owner refused=%u retained=%u\n", unsigned(rc == Failure::NoOwner),
              unsigned(__atomic_load_n(&resident, __ATOMIC_ACQUIRE) != nullptr));
        return;
    }
    Resident *run = new Resident;
    if (!run) return;
#if GK3_RELAY_VM
    const auto status = run->prepareMemory(true);
    reportOffline(status, run->device);
    if (status == Failure::None) relayVm(run->device);
    // Keep the WC mapping live until this one-shot virtual machine exits,
    // even if the host or network fails with a request in flight.
    __atomic_store_n(&resident, run, __ATOMIC_RELEASE);
#else
    const auto status = run->prepareMemory(false);
    const auto &dev = run->device;
    reportOffline(status, dev);
    delete run;
#endif
}
#endif
void worker(void *, wait_result_t) {
#if GK3_DEVICE
    gaokun_power_install();
#endif
    unsigned check = 0;
    if (PE_parse_boot_argn("gaokun-timer-check", &check, sizeof(check)) && check == 1)
        gaokun_check_timers();
#if !GK3_DEVICE
    inspect();
#endif
#if GK3_PROVIDER_VM
    gaokun::exerciseProvider();
#endif
#if GK3_IRQ_VM
    unsigned irqTest = 0;
    if (PE_parse_boot_argn("gaokun-irq-vm", &irqTest, sizeof(irqTest)) && irqTest == 1)
        gaokun_irq_vm();
#endif
#if GK3_CLOCK_VM
    gaokun_clock_interface_probe();
#endif
#if GK3_CPU_METAL
    gaokun_cpu_metal_probe();
#endif
#if GK3_STORAGE_VM || GK3_DEVICE
    gaokun_nvme_probe();
#endif
#if GK3_DEVICE
    gaokun_session_start();
#endif
    thread_terminate(current_thread());
}
}
extern "C" void gaokun_platform_probe(void) {
    static unsigned once;
    unsigned mode=0;
#if GK3_DEVICE
    const char *key="gaokun-native";
#else
    const char *key="gaokun-a690";
#endif
    if(!PE_parse_boot_argn(key,&mode,sizeof(mode)) || mode!=1 ||
       __atomic_exchange_n(&once,1u,__ATOMIC_ACQ_REL))return;
    thread_t thread=nullptr;
    if(kernel_thread_start(worker,nullptr,&thread)==KERN_SUCCESS) thread_deallocate(thread);
}
