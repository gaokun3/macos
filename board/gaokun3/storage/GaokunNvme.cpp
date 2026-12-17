// SPDX-License-Identifier: BSD-2-Clause-Patent
// QEMU virt only. No tablet PCIe writes or deployment hooks.
#include <IOKit/IOLib.h>
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOKitKeys.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <mach/kmod.h>
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1
#include "GaokunNvme.h"
#if GK3_VERIFIED_VM
#include "VerifiedRead.h"
#endif
#include "GaokunNvmeBlock.h"
#include "GaokunNvmeGpt.h"
#include "PcieSmmu.h"
#include "Apfs.h"

OSDefineMetaClassAndStructors(GaokunNvmeBlock, IOBlockStorageDevice) extern "C" {
    extern kmod_info_t g_kernel_kmod_info;
#if GK3_DATA_VM
    void initData() __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");
#endif
    void initBlock() __asm__("__GLOBAL__sub_I_GaokunNvme.cpp");
    uint32_t gk_storage_requests, gk_storage_published, gk_storage_media;
    uint64_t gk_storage_bytes;
    uint32_t gk_storage_fault, gk_storage_event, gk_storage_verified;
}

namespace {
using namespace GkPcie;
struct Map {
    IOMemoryMap *window;
    uintptr_t base;
    bool open(uint64_t pa, size_t length) {
        auto *mem = IODeviceMemory::withRange(pa, length);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        OSSafeReleaseNULL(mem);
        base = window ? window->getVirtualAddress() : 0;
        return base != 0;
    }
    uint32_t read(unsigned reg) const { return *reinterpret_cast<volatile uint32_t *>(base + reg); }
    void write(unsigned reg, uint32_t value) const {
        *reinterpret_cast<volatile uint32_t *>(base + reg) = value;
        asm volatile("dsb sy" ::: "memory");
    }
    void write64(unsigned reg, uint64_t value) const {
        *reinterpret_cast<volatile uint64_t *>(base + reg) = value;
        asm volatile("dsb sy" ::: "memory");
    }
};
Map iommu, ecam;
struct Bus : Map {
    // QEMU virt is coherent. Order normal memory and MMIO at both ends.
    void sync(uint32_t *, unsigned) { asm volatile("dmb osh" ::: "memory"); }
    void spin() { IODelay(2); }
    void pause() { IOSleep(1); }
};
Bus bus;
GaokunNvme::Report report;
// VM lifetime. Do not return active DMA or translation pages to the allocator.
struct Buffer {
    IOBufferMemoryDescriptor *mem;
    void *va;
    uint64_t pa;
    bool allocate() {
        auto opt =
            IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone | kIOMemoryPhysicallyContiguous;
        mem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(kernel_task, opt, TableSize,
                                                               0xffffc000ULL);
        if (!mem || mem->prepare() != kIOReturnSuccess)
            return false;
        IOByteCount bytes = 0;
        pa = mem->getPhysicalSegment(0, &bytes, kIOMemoryMapperNone);
        va = mem->getBytesNoCopy();
        return pa && va && bytes >= TableSize && !(pa & 16383);
    }
};
Buffer tables, dma;
bool clean() {
    gk_storage_fault = iommu.read(0x60) ^ iommu.read(0x64);
    gk_storage_event = iommu.read(0x100a8);
    return !(gk_storage_fault | gk_storage_event);
}
bool enable(unsigned val) {
    iommu.write(0x20, val);
    for (unsigned i = 0; i < 1000; ++i) {
        if (iommu.read(0x24) == val)
            return true;
        IODelay(1);
    }
    return false;
}
const char *translate() {
    if (!iommu.open(0x09050000, 0x20000))
        return "smmu-map";
    auto id0 = iommu.read(0), id1 = iommu.read(4), id5 = iommu.read(20);
    IOLog("GK3Storage: IDR %x %x %x CR0 %x\n", id0, id1, id5, iommu.read(0x20));
    if (!(id0 & 2) || !(id0 & (1u << 27)) || !(id0 & 16) || (id1 & 63) < Virt.sidBits ||
        !(id5 & 16) || (id5 & 7) < 1 || ((id1 >> 21) & 31) < 6 || ((id1 >> 16) & 31) < 6)
        return "smmu-profile";
    if (iommu.read(0x20) || iommu.read(0x24) || !clean())
        return "smmu-owned";
    if (!dma.allocate() || !tables.allocate())
        return "allocate";
    uint64_t pages[Pages];
    for (unsigned i = 0; i < Pages; ++i) {
        pages[i] = dma.pa + i * 4096;
        report.dma[i] = Iova + i * 4096;
    }
    if (!make(static_cast<uint64_t *>(tables.va), tables.pa, pages, Virt))
        return "tables";
    asm volatile("dsb sy" ::: "memory");
    constexpr uint64_t ra = 1ULL << 62;
    iommu.write(0x28, 0xd75);
    iommu.write64(0x80, ra | tables.pa);
    iommu.write(0x88, config(Virt));
    iommu.write64(0x90, ra | (tables.pa + Cmd) | 6);
    iommu.write(0x98, 0);
    iommu.write(0x9c, 0);
    iommu.write64(0xa0, ra | (tables.pa + Event) | 6);
    iommu.write(0x100a8, 0);
    iommu.write(0x100ac, 0);
    if (!enable(8))
        return "command-enable";
    iommu.write(0x98, 4);
    for (unsigned i = 0; i < 1000 && iommu.read(0x9c) != 4 && clean(); ++i)
        IODelay(1);
    if (iommu.read(0x9c) != 4 || !clean())
        return "command-sync";
    if (!enable(13) || !clean())
        return "smmu-enable";
    IOLog("GK3Storage: SMMUv3 sid=%x cr0=%x cons=%u iova=%x pa=%llx\n", Virt.sid, iommu.read(0x24),
          iommu.read(0x9c), Iova, (unsigned long long)dma.pa);
    return nullptr;
}

bool matched(void *, void *, IOService *service, IONotifier *) {
    auto *uuid = OSDynamicCast(OSString, service->getProperty("UUID"));
    auto *writable = OSDynamicCast(OSBoolean, service->getProperty("Writable"));
    auto *content = OSDynamicCast(OSString, service->getProperty("Content"));
    __atomic_fetch_add(&gk_storage_media, 1, __ATOMIC_RELAXED);
    IOLog("GK3Storage: media %s %s content=%s uuid=%s write=%d\n",
          service->getMetaClass()->getClassName(), service->getName(),
          content ? content->getCStringNoCopy() : "-", uuid ? uuid->getCStringNoCopy() : "-",
          writable ? int(writable->isTrue()) : -1);
    return true;
}

const char *publish(GaokunNvme::Report &r, uint32_t *pages) {
    if (!clean() || !r.headerOk || !r.arrayOk || !r.protective ||
#if GK3_SYSTEMOS_VM
        r.partitions != 2 || r.parts[1].index != 2 || r.typeId[1] != 0x7c3457ef ||
#else
        r.partitions != 1 ||
#endif
        r.typeId[0] != 0x7c3457ef || r.parts[0].index != 1 || r.parts[0].start % 8 ||
        r.parts[0].blocks % 8)
        return "unexpected-gpt";
    GaokunNvme::Queue<Bus> q{bus, r, pages};
    if (auto e = q.read(r.parts[0].start, 8))
        return e;
    if (!clean() || !GkApfs::valid(pages + 2048, r.parts[0].blocks))
        return "bad-nxsb";
#if GK3_VERIFIED_VM
    if (!GkVerified::prepare(r))
        return "policy-invalid";
#endif
#if GK3_SYSTEMOS_VM
    if (auto e = q.read(r.parts[1].start, 8))
        return e;
    if (!clean() || !GkApfs::valid(pages + 2048, r.parts[1].blocks))
        return "cache-nxsb";
#endif
    gk_storage_verified = 1;
    IOLog("GK3Storage: GPT CRC OK APFS NXSB OK reads=%u\n", r.reads);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle)
        return "meta-load";
    initBlock();
#if GK3_DATA_VM
    initData();
#endif
    if (OSMetaClass::postModLoad(handle))
        return "meta-init";
    auto *dev = OSTypeAlloc(GaokunNvmeBlock);
    auto *platform = IOService::getPlatform();
    if (!dev || !platform || !dev->init(nullptr) || !dev->configure(r) || !dev->attach(platform))
        return "attach";
    if (!dev->start(platform))
        return "start";
#if GK3_DATA_VM
    auto *data=OSDynamicCast(IOService,OSMetaClass::allocClassWithName("NativeRamBlock"));
    if (!data || !data->init() || !data->attach(platform) || !data->start(platform)) return "ram-data";
    IOLog("GK3Storage: VM Data disk started\n");
#endif
    dev->setName("GaokunNVMe");
    auto *type = OSSymbol::withCString(kIOMatchedNotification);
    auto *match = IOService::serviceMatching("IOMedia");
    if (!type || !match || !IOService::addMatchingNotification(type, match, matched, nullptr))
        return "notify";
    type->release();
#if GK3_VERIFIED_VM
    __atomic_store_n(&GkVerified::provider, static_cast<IOService *>(dev), __ATOMIC_RELEASE);
#endif
    gk_storage_published = 1;
    IOLog("GK3Storage: registering read-only IOBlockStorageDevice\n");
    dev->registerService(kIOServiceAsynchronous);
    return dev->serve(q, gk_storage_requests, gk_storage_bytes);
}
const char *probe() {
    if (!ecam.open(0x3f000000 + Virt.sid * 4096, 0x4000))
        return "pci-map";
    auto &r = report;
    r.id = ecam.read(0);
    uint32_t bar = ecam.read(16), cmd = ecam.read(4) & 65535;
    IOLog("GK3Storage: PCI %x class=%x cmd=%x bar=%x\n", r.id, ecam.read(8) >> 8, cmd, bar);
    if (r.id != 0x00101b36 || (ecam.read(8) >> 8) != 0x010802 || (bar & 7) != 4 || ecam.read(20) ||
        (bar & ~15U) < 0x10000000 || (bar & ~15U) > 0x3efec000)
        return "pci-profile";
    if (!(cmd & 2))
        ecam.write(4, cmd | 2);
    if (!bus.open(bar & ~15U, 0x4000))
        return "nvme-map";
    r.capLo = bus.read(0);
    r.capHi = bus.read(4);
    r.cc = bus.read(0x14);
    r.csts = bus.read(0x1c);
    IOLog("GK3Storage: cap=%x/%x cc=%x csts=%x\n", r.capLo, r.capHi, r.cc, r.csts);
    if ((r.capLo & 65535) < 15 || (r.capHi & 0xf000f) || !(r.capHi & 32) || (r.csts & 2))
        return "cap";
    // Stop firmware queues before changing the stream table. No DMA in flight.
    if (r.cc & 1) {
        bus.write(0x14, 0);
        unsigned n = 500U * (1 + (r.capLo >> 24));
        while ((bus.read(0x1c) & 1) && n) {
            --n;
            bus.pause();
        }
        r.cc = bus.read(0x14);
        r.csts = bus.read(0x1c);
    }
    if (r.cc || r.csts)
        return "not-stopped";
    ecam.write(4, (cmd | 2) & ~4U);
    if (ecam.read(4) & 4)
        return "dma-enabled";
    if (auto e = translate())
        return e;
    ecam.write(4, cmd | 6);
    r.enableIo = r.fast = true;
    r.diagnose = [](GaokunNvme::Report &info, uint32_t *pages) {
        return GaokunNvme::probeGpt(bus, info, pages);
    };
    r.serve = publish;
    return GaokunNvme::identify(bus, r, static_cast<uint32_t *>(dma.va));
}
void worker(void *, wait_result_t) {
    auto e = probe();
    if (iommu.base)
        clean();
    IOLog("GK3Storage: stopped %s status=%x cid=%u cqe=%x GERROR=%x EVENT=%x\n", e ? e : "done",
          report.finalStatus, report.cid, report.completion, gk_storage_fault, gk_storage_event);
    thread_terminate(current_thread());
}
} // namespace
extern "C" void gaokun_nvme_probe(void) {
    DTEntry node;
    const void *tag = nullptr;
    unsigned bytes = 0, mode = 0;
    if (!PE_parse_boot_argn("gaokun-test-nvme", &mode, sizeof(mode)) || mode != 1 ||
        SecureDTLookupEntry(nullptr, "/chosen", &node) != kSuccess ||
        SecureDTGetProperty(node, "gaokun-virtual-nvme", &tag, &bytes) != kSuccess || bytes != 4 ||
        *static_cast<const uint32_t *>(tag) != 1)
        return;
    static unsigned once;
    if (__atomic_exchange_n(&once, 1u, __ATOMIC_ACQ_REL))
        return;
    thread_t t = nullptr;
    if (kernel_thread_start(worker, nullptr, &t) == KERN_SUCCESS)
        thread_deallocate(t);
}
