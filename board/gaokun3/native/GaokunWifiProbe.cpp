extern "C" unsigned gaokun_nvme_esp_slot(void);
// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunWifiProbe.cpp: Kernel wrapper for W1/W2/W3 WCN6855 PCIe4 / MHI / BHI
// probe & firmware boot on Huawei MateBook E Go (SC8280XP). Boot-arg gated:
//   gaokun-wifi=1  -> pure read-only probe (zero writes, existing ATU only)
//   gaokun-wifi=2  -> reversible EP MSE-only toggle (BME=0, zero DMA/SMMU)
//   gaokun-wifi=3  -> W2-Live PCIe SMMUv3 SID 0x60100 attach/detach selftest
//   gaokun-wifi=4  -> W3 live SMMU attach + BHI SBL + MHI M0 + BHIe AMSS boot
//   gaokun-wifi=5  -> Tab S8 ath11k, mutually exclusive with W3/W6.
// Default off (0).
#include "GaokunWifiProbe.h"
#include "GaokunAthDma.h"
#include "GaokunWifiHold.h"
#include "GaokunWifiDrain.h"
#include "GaokunPciePower.h"
GaokunWifiDrain::Gate GaokunWifiDrain::gate{};
#include "GaokunWifiSmmu.h"
#include "GaokunWifiMhi.h"
#include "GaokunWifiMhiRings.h"
#include "GaokunMhiBoot.h"
#include "GaokunWifiFw.h"
#include "GaokunWifiPaging.h"
#include "GaokunWifiBridgeGate.h"
#include "GaokunWifiLink.h"
#include "GaokunWifiW4Event.h"
#include "GaokunWifiCe.h"
#include <mach/vm_param.h>
#include <vm/memory_types.h>
#include <kern/clock.h>
extern "C" unsigned int pmap_cache_attributes(ppnum_t);
#include <libkern/crypto/sha2.h>
#include "GaokunReadBus.h"
extern "C" void gaokun_wifi_inventory(char *,size_t);
extern "C" void gaokun_wifi_smmu_selftest(bool,char *,size_t);
extern "C" const char *gaokun_wifi_smmu_attach_raw(bool,const uint64_t *,const uint8_t *,unsigned,
                                                   uint64_t *,uint32_t *,bool *,char *,size_t);
extern "C" uint32_t gaokun_wifi_smmu_status(uint32_t *outEvtProd, uint32_t before,
    GaokunNvme::Pcie::EventInfo *event, GaokunWifi::Paging::Stats *paging);
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <sys/errno.h>
#include <sys/fcntl.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <sys/uio.h>
#include <sys/vnode.h>
// XNU bsd/sys/random.h, unstable declaration hidden from external kexts.
extern "C" void read_random(void *, unsigned int);

namespace {

static_assert(GaokunWifi::Smmu::kWifiSid == GaokunWifi::kExpectedSid);
static_assert(GaokunWifi::Smmu::kWifiL1 == 0x601U);

// Strictly scoped CFG0 command-register writer for W2 (gaokun-wifi=2).
// Can ONLY map kCfgBase/kCfgSize and ONLY write offset 0x04 with BME=0.
struct CfgCommandBus {
    IOMemoryMap *window = nullptr;
    ~CfgCommandBus() {
        if (window) window->release();
    }
    bool map(uint32_t address, uint32_t length) {
        if (address != GaokunWifi::kCfgBase || length != GaokunWifi::kCfgSize) return false;
        if (window) {
            window->release();
            window = nullptr;
        }
        IODeviceMemory *mem = IODeviceMemory::withRange(address, length);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        return window && window->getVirtualAddress() && window->getPhysicalAddress() == address &&
               window->getLength() == length &&
               (window->getMapOptions() & kIOMapCacheMask) == kIOMapInhibitCache;
    }
    uint32_t read(unsigned offset) const {
        if (!window || (offset & 3U) || uint64_t(offset) + 4 > window->getLength()) return UINT32_MAX;
        const auto v = reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void write(unsigned offset, uint32_t value) {
        // Hard hardware-enforced guard: only PCI Command (0x04), never BME, never upper bits.
        if (!window || offset != 0x04U || (value & GaokunWifi::kCmdBme) || (value & ~0xffffU)) return;
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset / 4U] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

// Strictly scoped DBI ATU0 writer for W2 (gaokun-wifi=2).
// Can ONLY map kDbiBase/kDbiSize and ONLY write ATU0 offsets [0x1000, 0x1024].
struct DbiAtu0Bus {
    IOMemoryMap *window = nullptr;
    ~DbiAtu0Bus() {
        if (window) window->release();
    }
    bool map(uint32_t address, uint32_t length) {
        if (address != GaokunWifi::kDbiBase || length != GaokunWifi::kDbiSize) return false;
        if (window) {
            window->release();
            window = nullptr;
        }
        IODeviceMemory *mem = IODeviceMemory::withRange(address, length);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        return window && window->getVirtualAddress() && window->getPhysicalAddress() == address &&
               window->getLength() == length &&
               (window->getMapOptions() & kIOMapCacheMask) == kIOMapInhibitCache;
    }
    uint32_t read(unsigned offset) const {
        if (!window || (offset & 3U) || uint64_t(offset) + 4 > window->getLength()) return UINT32_MAX;
        const auto v = reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void write(unsigned offset, uint32_t value) {
        // Hard guard: ATU0 region only (0x1000..0x1024), never ATU1..7 or RC command.
        if (!window || (offset & 3U) || offset < 0x1000U || offset > 0x1024U) return;
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset / 4U] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    bool enabled(bool want) const {
        for (unsigned i = 0; i < 100U; ++i) {
            if (bool(read(0x1004U) & GaokunWifi::kOn) == want) return true;
            IODelay(10);
        }
        return false;
    }
};

// General uncached MMIO window for W3 (gaokun-wifi=4) DBI, CFG0, and BAR0.
struct MmioBus {
    IOMemoryMap *window = nullptr;
    uint32_t mappedLen = 0U;
    ~MmioBus() {
        if (window) window->release();
    }
    bool map(uint32_t address, uint32_t length) {
        if (window) {
            window->release();
            window = nullptr;
            mappedLen = 0U;
        }
        IODeviceMemory *mem = IODeviceMemory::withRange(address, length);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        if (!window || !window->getVirtualAddress() || window->getPhysicalAddress() != address ||
            window->getLength() != length ||
            (window->getMapOptions() & kIOMapCacheMask) != kIOMapInhibitCache) {
            return false;
        }
        mappedLen = length;
        return true;
    }
    uint32_t read(uint32_t offset) const {
        if (!window || (offset & 3U) || mappedLen<4U || offset > mappedLen-4U) return UINT32_MAX;
        const auto v = reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void write(uint32_t offset, uint32_t value) {
        if (!window || (offset & 3U) || mappedLen<4U || offset > mappedLen-4U) return;
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset / 4U] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void ringDoorbell(uint32_t offset, uint64_t val) {
        write(offset + 4U, static_cast<uint32_t>(val >> 32));
        write(offset, static_cast<uint32_t>(val & 0xFFFFFFFFULL));
    }
};

void cleanDmaRange(const void *ptr, size_t bytes) {
    if (!ptr || !bytes) return;
    uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(63U);
    const uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + bytes + 63U) & ~uintptr_t(63U);
    for (uintptr_t va = start; va < end; va += 64U)
        __asm__ volatile("dc civac, %0" :: "r"(va) : "memory");
    __asm__ volatile("dsb sy" ::: "memory");
}

// Permanently retains the pinned W3 DMA buffer once SMMU SID 0x60100 is live.
IOBufferMemoryDescriptor *gWifiLiveDmaMem = nullptr;
char gEventRow[96] = {}; // Published with gStatus after the one-shot probe.
char gPagingRow[96] = {};

// Allocate a zeroed DMA descriptor holding `ctrlPages` + ceiling(fwBytes / 4096) pages.
IOBufferMemoryDescriptor *allocWifiFwDma(uint32_t fwBytes, unsigned ctrlPages,
                                         unsigned maxTotalPages, uint8_t **outBase,
                                         const char **outFail) {
    namespace W = GaokunWifi::Smmu;
    const unsigned fwPages = (fwBytes + 4095U) / 4096U;
    const unsigned totalPages = ctrlPages + fwPages;
    if (totalPages > maxTotalPages) {
        if (outFail) *outFail = "pages";
        return nullptr;
    }
    const IOOptionBits opts = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone;
    auto *dmaMem = IOBufferMemoryDescriptor::withOptions(opts, size_t(totalPages) * 4096U, W::kPage);
    if (!dmaMem || dmaMem->prepare() != kIOReturnSuccess) {
        if (dmaMem) { dmaMem->complete(); dmaMem->release(); }
        if (outFail) *outFail = "dma-alloc";
        return nullptr;
    }
    auto *dmaBase = static_cast<uint8_t *>(dmaMem->getBytesNoCopy());
    if (!dmaBase) {
        dmaMem->complete(); dmaMem->release();
        if (outFail) *outFail = "dma-va";
        return nullptr;
    }
    bzero(dmaBase, size_t(totalPages) * 4096U);
    *outBase = dmaBase;
    return dmaMem;
}

// Attempt to load a firmware file via standard XNU VFS.
bool tryLoadFwVfs(const char *path, uint32_t minBytes, uint32_t maxBytes,
                  unsigned ctrlPages, unsigned maxTotalPages,
                  IOBufferMemoryDescriptor **outMem, uint8_t **outBase,
                  uint32_t *outBytes, int *outRc, const char **outFail) {
    vfs_context_t ctx = vfs_context_kernel();
    vnode_t vp = nullptr;
    int ferr = vnode_open(path, FREAD, 0, 0, &vp, ctx);
    if (ferr || !vp) {
        *outRc = ferr;
        *outFail = "open";
        return false;
    }
    struct vnode_attr va;
    VATTR_INIT(&va);
    VATTR_WANTED(&va, va_data_size);
    ferr = vnode_getattr(vp, &va, ctx);
    const uint64_t fwSize64 = (!ferr && vnode_vtype(vp) == VREG) ? va.va_data_size : 0ULL;
    if (ferr || fwSize64 < minBytes || fwSize64 > maxBytes) {
        vnode_close(vp, FREAD, ctx);
        *outRc = ferr ? ferr : EINVAL;
        *outFail = "size";
        return false;
    }
    const uint32_t fwBytes = static_cast<uint32_t>(fwSize64);
    uint8_t *dmaBase = nullptr;
    const char *allocFail = "alloc";
    auto *dmaMem = allocWifiFwDma(fwBytes, ctrlPages, maxTotalPages, &dmaBase, &allocFail);
    if (!dmaMem) {
        vnode_close(vp, FREAD, ctx);
        *outRc = ENOMEM;
        *outFail = allocFail;
        return false;
    }
    int resid = 0;
    ferr = vn_rdwr(UIO_READ, vp, reinterpret_cast<caddr_t>(dmaBase + ctrlPages * 4096U),
                   static_cast<int>(fwBytes), 0, UIO_SYSSPACE, IO_NOAUTH,
                   vfs_context_ucred(ctx), &resid, vfs_context_proc(ctx));
    vnode_close(vp, FREAD, ctx);
    if (ferr || resid != 0) {
        dmaMem->complete(); dmaMem->release();
        *outRc = ferr ? ferr : EIO;
        *outFail = "read";
        return false;
    }
    *outMem = dmaMem;
    *outBase = dmaBase;
    *outBytes = fwBytes;
    *outRc = 0;
    *outFail = nullptr;
    return true;
}

// Attempt direct read-only FAT32 load of p5:/WIFI_FW/<fileName> from MAC27EFI
// (/dev/rdisk0s5 or /dev/disk0s5). Works even when p5 is not auto-mounted.
bool tryLoadFwMac27Efi(const char *fileName, uint32_t minBytes, uint32_t maxBytes,
                       unsigned ctrlPages, unsigned maxTotalPages,
                       IOBufferMemoryDescriptor **outMem, uint8_t **outBase,
                       uint32_t *outBytes, int *outRc, const char **outFail) {
    namespace FW = gaokun::wifi::fw;
    const unsigned slot=gaokun_nvme_esp_slot();
    if (!slot || slot>1024) {
        *outRc=ENOENT;
        *outFail="esp-not-ready";
        return false;
    }
    char kDevPaths[2][32];
    snprintf(kDevPaths[0], sizeof(kDevPaths[0]), "/dev/rdisk0s%u", slot);
    snprintf(kDevPaths[1], sizeof(kDevPaths[1]), "/dev/disk0s%u", slot);
    vfs_context_t ctx = vfs_context_kernel();
    auto *ws = static_cast<FW::Workspace *>(IOMallocData(sizeof(FW::Workspace)));
    if (!ws) {
        *outRc = ENOMEM;
        *outFail = "ws-alloc";
        return false;
    }
    int lastRc = ENOENT;
    const char *lastFail = "dev-open";
    for (unsigned d = 0U; d < 2U; ++d) {
        vnode_t diskVp = nullptr;
        int ferr = vnode_open(kDevPaths[d], FREAD, 0, 0, &diskVp, ctx);
        if (ferr || !diskVp) {
            lastRc = ferr;
            lastFail = "dev-open";
            continue;
        }
        int ioRc = 0;
        auto readFn = [&](uint64_t byteOff, uint8_t *dst, uint32_t len) -> bool {
            int resid = 0;
            const int rc = vn_rdwr(UIO_READ, diskVp, reinterpret_cast<caddr_t>(dst),
                                   static_cast<int>(len), static_cast<off_t>(byteOff),
                                   UIO_SYSSPACE, IO_NOAUTH, vfs_context_ucred(ctx),
                                   &resid, vfs_context_proc(ctx));
            if (rc != 0 || resid != 0) {
                ioRc = rc ? rc : EIO;
                return false;
            }
            return true;
        };
        IOBufferMemoryDescriptor *dmaMem = nullptr;
        uint8_t *dmaBase = nullptr;
        const char *allocFail = "alloc";
        auto allocFn = [&](uint32_t sz) -> uint8_t * {
            dmaMem = allocWifiFwDma(sz, ctrlPages, maxTotalPages, &dmaBase, &allocFail);
            return dmaMem ? (dmaBase + ctrlPages * 4096U) : nullptr;
        };
        uint32_t loadedBytes = 0U;
        const int fRc = FW::readFile(*ws, readFn, allocFn, "WIFI_FW", fileName,
                                     minBytes, maxBytes, loadedBytes, true);
        vnode_close(diskVp, FREAD, ctx);
        if (fRc == FW::Ok && dmaMem && dmaBase) {
            IOFreeData(ws, sizeof(FW::Workspace));
            *outMem = dmaMem;
            *outBase = dmaBase;
            *outBytes = loadedBytes;
            *outRc = 0;
            *outFail = nullptr;
            return true;
        }
        if (dmaMem) {
            if(dmaBase)GkWifiCrypto::secureZero(dmaBase,dmaMem->getLength());
            dmaMem->complete();
            dmaMem->release();
        }
        lastRc = (fRc == FW::ErrIo && ioRc) ? ioRc : fRc;
        lastFail = (fRc == FW::ErrBpb) ? "fat-bpb" :
                   (fRc == FW::ErrNotFound) ? "fat-miss" :
                   (fRc == FW::ErrSize) ? "fat-size" :
                   (fRc == FW::ErrChain) ? "fat-chain" :
                   (fRc == FW::ErrAlloc) ? allocFail : "fat-io";
    }
    IOFreeData(ws, sizeof(FW::Workspace));
    *outRc = lastRc;
    *outFail = lastFail;
    return false;
}

// 4-tier zero-sudo firmware loader (reusable for W3 amss.bin and W4 m3/board-2/regdb):
//   src=0: /private/var/db/gaokun-wifi/<fileName>
//   src=1: /Users/Shared/gaokun-wifi/<fileName>
//   src=2: /Volumes/MAC27EFI/WIFI_FW/<fileName>
//   src=3: direct read-only FAT32 read of p5:/WIFI_FW/<fileName> (/dev/rdisk0s5)
bool loadWifiFirmware(const char *fileName, uint32_t minBytes, uint32_t maxBytes,
                      unsigned ctrlPages, unsigned maxTotalPages,
                      IOBufferMemoryDescriptor **outMem, uint8_t **outBase,
                      uint32_t *outBytes, unsigned *outSrc, int *outRc,
                      const char **outFail) {
    static constexpr const char *kDirs[3] = {
        "/private/var/db/gaokun-wifi",
        "/Users/Shared/gaokun-wifi",
        "/Volumes/MAC27EFI/WIFI_FW",
    };
    char path[128];
    int lastRc = ENOENT;
    const char *lastFail = "open";
    unsigned lastSrc = 0U;

    for (unsigned attempt = 0U; attempt < 5U; ++attempt) {
        const unsigned startTier = (attempt == 0U) ? 0U : 2U;
        for (unsigned src = startTier; src < 3U; ++src) {
            snprintf(path, sizeof(path), "%s/%s", kDirs[src], fileName);
            int rc = 0;
            const char *fail = nullptr;
            if (tryLoadFwVfs(path, minBytes, maxBytes, ctrlPages, maxTotalPages,
                             outMem, outBase, outBytes, &rc, &fail)) {
                *outSrc = src;
                *outRc = 0;
                *outFail = nullptr;
                return true;
            }
            lastSrc = src;
            lastRc = rc;
            lastFail = fail;
            if (rc != ENOENT) {
                // Found a file/dir error other than missing; continue to next tier.
                IOLog("[GAOKUN-WIFI] fw tier=%u path=%s fail=%s rc=%d\n",
                      src, path, fail ? fail : "err", rc);
            }
        }
        int rc = 0;
        const char *fail = nullptr;
        if (tryLoadFwMac27Efi(fileName, minBytes, maxBytes, ctrlPages, maxTotalPages,
                              outMem, outBase, outBytes, &rc, &fail)) {
            *outSrc = 3U;
            *outRc = 0;
            *outFail = nullptr;
            return true;
        }
        lastSrc = 3U;
        lastRc = rc;
        lastFail = fail;
        if (attempt + 1U < 5U) IOSleep(1000);
    }
    *outSrc = lastSrc;
    *outRc = lastRc;
    *outFail = lastFail;
    return false;
}

#include "GaokunWifiOwner.inc"

// Both owners use the same exclusive, halted RC and one outbound BAR.
static bool radioWindows(RadioBar &io,const GaokunWifi::Report &rep,unsigned kW3BarBytes) {
    bool stopped=io.dbi.map(GaokunWifi::kDbiBase,GaokunWifi::kDbiSize) && io.link() &&
        io.cfg.map(GaokunWifi::kCfgBase,GaokunWifi::kCfgSize) &&
        io.cfg.read(0)==GaokunWifi::kExpectedId &&
        (io.cfg.read(0x10)&~15U)==rep.mapped &&
        !(io.dbi.read(0x1004)&GaokunWifi::kOn) &&
        !((io.cfg.read(4)|io.dbi.read(4)) & GaokunWifi::kCmdBme) &&
        io.smmu.read(GaokunNvme::Pcie::kEvtProd)==0 &&
        io.bar.map(rep.mapped,kW3BarBytes);
    // Reject any active outbound window overlapping the full MiB,
    // including portions beyond W1's short BAR inspection.
    for(unsigned i=1;stopped && i<8;++i) {
        const unsigned off=0x1000U+i*0x200U;
        const uint32_t ctrl=io.dbi.read(off+4);
        if(ctrl==UINT32_MAX) {stopped=false;break;}
        if(!(ctrl&GaokunWifi::kOn) || io.dbi.read(off+12))continue;
        if(io.dbi.read(off+8)<rep.mapped+kW3BarBytes &&
           (io.dbi.read(off+32) || io.dbi.read(off+16)>=rep.mapped))stopped=false;
    }
    return stopped;
}

static const char *enableRadio(MmioBus &dbi,MmioBus &cfg,RadioBar *watch,
                               const GaokunWifi::Report &rep,unsigned kW3BarBytes) {
    // Program ATU0 outbound MEM window for full 1 MiB BAR0 (dynamic window at 0x80000..0x100000).
    constexpr unsigned kOb0 = 0x1000U;
    {
        const uint32_t base = rep.mapped;
        const uint32_t limit = base + kW3BarBytes - 1U;
        dbi.write(kOb0 + 4U, 0U);
        dbi.write(kOb0 + 8U, base);
        dbi.write(kOb0 + 12U, 0U);
        dbi.write(kOb0 + 16U, limit);
        dbi.write(kOb0 + 32U, 0U);
        dbi.write(kOb0 + 20U, base);
        dbi.write(kOb0 + 24U, 0U);
        dbi.write(kOb0 + 0U, 0U);
        dbi.write(kOb0 + 4U, GaokunWifi::kOn);
        bool atuUp = false;
        for (unsigned i = 0; i < 100U; ++i) {
            if (dbi.read(kOb0 + 4U) & GaokunWifi::kOn) { atuUp = true; break; }
            IODelay(10);
        }
        if (watch && (!watch->healthy() || dbi.read(kOb0+8)!=base ||
                     dbi.read(kOb0+16)!=limit || dbi.read(kOb0+20)!=base ||
                     dbi.read(kOb0+4)!=GaokunWifi::kOn))atuUp=false;
        if (!atuUp) {
            return "atu-enable";
        }
    }

    // Enable MSE | BME on EP and RC (SMMU SID 0x60100 is already active).
    const uint32_t epCmd = cfg.read(0x04U) & 0xFFFFU;
    if(watch && ((epCmd & GaokunWifi::kCmdBme) || !watch->healthy())) {
        return "bme-guard";
    }
    if(watch && (cfg.read(0)!=GaokunWifi::kExpectedId ||
                (dbi.read(4)&GaokunWifi::kCmdBme))) {
        return "bme-guard";
    }
    cfg.write(0x04U, epCmd | GaokunWifi::kCmdMem | GaokunWifi::kCmdBme);
    const uint32_t rcCmd = dbi.read(0x04U) & 0xFFFFU;
    dbi.write(0x04U, rcCmd | GaokunWifi::kCmdMem | GaokunWifi::kCmdBme);
    IODelay(100);

    if(watch && (!watch->healthy() || cfg.read(0)!=GaokunWifi::kExpectedId ||
       (cfg.read(4)&dbi.read(4)&6U)!=6U)) {
        return "bme-guard";
    }

    return nullptr;
}

#include "GaokunAth11k.inc"

// W3 (gaokun-wifi=4): load amss.bin via 4-tier loader, attach SID 0x60100
// over PCIe SMMUv3, expand ATU0/BAR0 to 1 MiB, run UniXNU-gts8wifi's verified
// WCN6855 chipReset() + MSI sink setup + MhiBoot state machine -> Mission Mode.
void runW3Boot(bool epQuiescent, const GaokunWifi::Report &rep, char *row, size_t size) {
    namespace M = gaokun::wifi::mhi;
    namespace MB = gaokun::wifi::mhiboot;
    namespace W = GaokunWifi::Smmu;
    if (!row || !size) return;
    row[0] = '\0';

    if (!epQuiescent) {
        snprintf(row, size, "W3MHI end=ep-active");
        return;
    }
    constexpr uint32_t kW3BarBytes = 0x100000U; // 1 MiB: MHI + dynamic window [0x80000..0x100000)
    if (rep.mapped < GaokunWifi::kMemBase ||
        rep.mapped > GaokunWifi::kMemEnd - kW3BarBytes ||
        (rep.mapped & 0xFFFFFU) != 0U) {
        snprintf(row, size, "W3MHI end=bar-range");
        return;
    }

    // 1. Load amss.bin via 4-tier zero-sudo loader (p9 db -> /Users/Shared ->
    //    /Volumes/MAC27EFI/WIFI_FW -> raw read-only FAT32 on p5).
    constexpr unsigned kCtrlPages = GaokunWifi::Paging::kControlPages; // 64 KiB, unchanged
    IOBufferMemoryDescriptor *dmaMem = nullptr;
    uint8_t *dmaBase = nullptr;
    uint32_t fwBytes = 0U;
    unsigned fwSrc = 0U;
    int ferr = 0;
    const char *fwFail = nullptr;
    if (!loadWifiFirmware("amss.bin", M::kBhieChunkBytes, 8U * 1024U * 1024U,
                          kCtrlPages, W::kMaxBuffers, &dmaMem, &dmaBase,
                          &fwBytes, &fwSrc, &ferr, &fwFail)) {
        snprintf(row, size, "W3MHI end=fw-%s src=%u rc=%d",
                 fwFail ? fwFail : "open", fwSrc, ferr);
        return;
    }
    unsigned verboseWifi=0;
    const bool logWifi = PE_parse_boot_argn("gaokun-verbose",&verboseWifi,sizeof(verboseWifi)) && verboseWifi==1;
    if (logWifi) IOLog("[GAOKUN-WIFI] W3 loaded amss.bin bytes=%u src=%u\n", fwBytes, fwSrc);
    GaokunWifi::Paging::Plan paging{};
    unsigned requested = 0, tailRequested = 0;
    const bool pagingArg = PE_parse_boot_argn("gaokun-wifi-paging", &requested, sizeof(requested));
    const bool tailArg = PE_parse_boot_argn("gaokun-wifi-tail", &tailRequested, sizeof(tailRequested));
    if ((pagingArg && requested) || (tailArg && tailRequested)) {
        if (requested && tailRequested) { dmaMem->complete(); dmaMem->release(); snprintf(row,size,"W3MHI end=fw-policy"); return; }
        if (tailRequested > 3U || (tailRequested >= 2U && (!gOwner || !gQmiRequested)) ||
            (tailRequested == 3U && !gNetRequested)) {
            dmaMem->complete(); dmaMem->release(); snprintf(row,size,"W3MHI end=fw-policy"); return;
        }
        if (requested > 2U) { dmaMem->complete(); dmaMem->release(); snprintf(row,size,"W3MHI end=fw-policy"); return; }
        uint8_t digest[32];
        SHA256_CTX hash;
        SHA256_Init(&hash);
        SHA256_Update(&hash, dmaBase + kCtrlPages * 4096U, fwBytes);
        SHA256_Final(digest, &hash);
        const unsigned mode = tailRequested ? 2U + tailRequested : requested;
        if (!paging.select(mode, fwBytes, digest)) {
            dmaMem->complete(); dmaMem->release();
            snprintf(row, size, "W3MHI end=fw-policy");
            return; // No SMMU attach, BME or submission on an unrecognized image.
        }
    }
    const unsigned fwPages = (fwBytes + 4095U) / 4096U;
    const unsigned bootPages = kCtrlPages + fwPages;
    WifiOwner *const live=gOwner;
    const unsigned totalPages=live ? (gQmiRequested ? (gW6Requested ? WS::kDpCount : gW5Requested ? WS::kCeCount : WS::kQmiCount) :
                                      WL::first+WT::kControlPages) : bootPages;
    if(live) {
        const char *why=(!paging.retained() || bootPages!=WL::first) ? "ipcr-layout" :
            live->allocate(gQmiRequested);
        if(why) {
            dmaMem->complete(); dmaMem->release();
            snprintf(row,size,"W3MHI end=%s",why);
            return;
        }
        live->paging = paging;
        if (logWifi && paging.mode == 5) IOLog("[GAOKUN-WIFI] W6 policy PHDR14+15 rw=%u\n", paging.writablePages());
        if (logWifi && paging.mode == 4) IOLog("[GAOKUN-WIFI] W4 policy PHDR14+tail8 rw=%u\n", paging.writablePages());
    }

    // 2. Collect physical segments and attach SID 0x60100 while BME=0.
    const size_t paBytes = size_t(totalPages) * sizeof(uint64_t);
    const size_t roBytes = size_t(totalPages);
    auto *dmaPa = static_cast<uint64_t *>(IOMallocData(paBytes));
    auto *roFlags = static_cast<uint8_t *>(IOMallocData(roBytes));
    if (!dmaPa || !roFlags) {
        if (dmaPa) IOFreeData(dmaPa, paBytes);
        if (roFlags) IOFreeData(roFlags, roBytes);
        dmaMem->complete(); dmaMem->release();
        snprintf(row, size, "W3MHI end=pa-alloc");
        return;
    }
    bool segOk = true;
    for (unsigned i = 0; i < bootPages; ++i) {
        IOByteCount len = 0;
        dmaPa[i] = dmaMem->getPhysicalSegment(size_t(i) * 4096U, &len, kIOMemoryMapperNone);
        roFlags[i] = paging.readOnly(i) ? 1U : 0U;
        if (len < 4096U || dmaPa[i] == 0ULL) {
            segOk = false;
            break;
        }
    }
    if(live && segOk)segOk=live->append(dmaPa,roFlags,totalPages);
    if (!segOk) {
        IOFreeData(dmaPa, paBytes);
        IOFreeData(roFlags, roBytes);
        dmaMem->complete(); dmaMem->release();
        snprintf(row, size, "W3MHI end=dma-segs");
        return;
    }

    uint64_t iovaBase = 0ULL;
    uint32_t evtBefore = 0U;
    char smmuErr[48] = {};
    bool pinned=false;
    bool stopped=epQuiescent;
    if(live) {
        // Recheck the root port and endpoint after the (possibly slow) file
        // reads. The W1 snapshot alone does not establish quiescence here.
        auto &io=live->io;
        stopped=radioWindows(io,rep,kW3BarBytes);
        if(stopped)live->session.files.subsystem=io.cfg.read(0x2c);
    }
    const char *attErr = gaokun_wifi_smmu_attach_raw(stopped, dmaPa, roFlags, totalPages,
                                                     &iovaBase, &evtBefore,
                                                     &pinned,smmuErr, sizeof(smmuErr));
    IOFreeData(dmaPa, paBytes);
    IOFreeData(roFlags, roBytes);
    if(live) {
        live->pinned=pinned;
        live->boot=pinned ? dmaMem : nullptr;
        live->io.baseline=evtBefore;
    }
    if (attErr) {
        if (pinned) {
            gWifiLiveDmaMem = dmaMem; // Retain permanently if SMMU state is uncertain.
        } else {
            dmaMem->complete(); dmaMem->release();
        }
        snprintf(row, size, "W3MHI end=smmu-%s %s", attErr, smmuErr);
        return;
    }
    // SMMU SID 0x60100 is now live -> retain DMA buffer permanently.
    gWifiLiveDmaMem = dmaMem;

    // 3. Vector at boot+0x5000, AMSS at boot+0x10000. The retained
    // transport uses its own NC sink at transport+0x6000.
    const uint64_t vecIova = iovaBase + 0x5000ULL;
    if(live && (!pinned || iovaBase!=WS::kWifiIova || evtBefore || !live->io.healthy())) {
        snprintf(row,size,"W3MHI end=owner");
        return;
    }
    const uint64_t sinkIova = (live ? WL::transportBase : iovaBase) + 0x6000ULL;
    const uint64_t amssIova = iovaBase + uint64_t(kCtrlPages) * 4096ULL;

    auto *bhieVec = reinterpret_cast<M::BhieVecEntry *>(dmaBase + 0x5000U);
    const unsigned nVec = M::buildBhieVectors(amssIova, fwBytes, bhieVec, 64U);
    if (nVec == 0U) {
        snprintf(row, size, "W3MHI end=bhie-vec");
        return;
    }
    const uint32_t vecBytes = nVec * static_cast<uint32_t>(sizeof(M::BhieVecEntry));
    cleanDmaRange(dmaBase, size_t(bootPages) * 4096U);

    // 4. Map PCIe4 DBI, CFG0, and 1 MiB BAR0; enable 1 MiB ATU0 and MSE|BME.
    MmioBus oldDbi,oldCfg,oldBar;
    auto &dbi=live ? live->io.dbi : oldDbi;
    auto &cfg=live ? live->io.cfg : oldCfg;
    auto &bar=live ? live->io.bar : oldBar;
    if (!live && (!dbi.map(GaokunWifi::kDbiBase, GaokunWifi::kDbiSize) ||
        !cfg.map(GaokunWifi::kCfgBase, GaokunWifi::kCfgSize) ||
        !bar.map(rep.mapped, kW3BarBytes))) {
        snprintf(row, size, "W3MHI end=mmio-map");
        return;
    }

    if(const auto err=enableRadio(dbi,cfg,live ? &live->io : nullptr,rep,kW3BarBytes)) {
        snprintf(row,size,"W3MHI end=%s",err);
        return;
    }

    // 5. WCN6855 hw2.1 sw_reset (reused verbatim from UniXNU-gts8wifi Gts8WifiProbe.cpp).
    uint32_t cachedWin = 0xFFFFFFFFU;
    auto chipRead = [&](uint32_t off) -> uint32_t {
        if (off < MB::kWindowStart) return bar.read(off);
        const uint32_t win = (off >> 19) & 0x3FU;
        if (win != cachedWin) {
            bar.write(MB::kWindowReg, MB::kWindowEnable | win);
            (void)bar.read(MB::kWindowReg);
            cachedWin = win;
        }
        return bar.read(MB::kWindowStart + (off & MB::kWindowMask));
    };
    auto chipWrite = [&](uint32_t off, uint32_t val) {
        if (off < MB::kWindowStart) { bar.write(off, val); return; }
        const uint32_t win = (off >> 19) & 0x3FU;
        if (win != cachedWin) {
            bar.write(MB::kWindowReg, MB::kWindowEnable | win);
            (void)bar.read(MB::kWindowReg);
            cachedWin = win;
        }
        bar.write(MB::kWindowStart + (off & MB::kWindowMask), val);
    };
    {
        IOSleep(100);
        uint32_t v = chipRead(MB::kLtssm);
        for (unsigned i = 0; v != MB::kLtssmValue && i < 5U; ++i) {
            if (v == 0xFFFFFFFFU) IOSleep(5);
            chipWrite(MB::kLtssm, MB::kLtssmValue);
            v = chipRead(MB::kLtssm);
        }
        const uint32_t ltssm = v;
        chipWrite(MB::kHotReset, chipRead(MB::kHotReset) | MB::kHotResetValue);
        const uint32_t hot = chipRead(MB::kHotReset);
        IOSleep(5);
        chipWrite(MB::kIntClear, 0xFFFFFFFFU);
        chipWrite(MB::kQfpromPwrCtrl, chipRead(MB::kQfpromPwrCtrl) & ~0x4U);
        chipWrite(MB::kTxVecDb, 0U);
        chipWrite(MB::kTxVecStatus, 0U);
        chipWrite(MB::kRxVecDb, 0U);
        chipWrite(MB::kRxVecStatus, 0U);
        const uint32_t cookie = chipRead(MB::kQ6Cookie);
        const uint32_t warm = chipRead(MB::kWarmEntry);
        IOSleep(10);
        chipWrite(MB::kWarmEntry, 0U);
        IOSleep(10);
        const uint32_t cause = chipRead(MB::kResetCause);
        const uint32_t grBefore = chipRead(MB::kGlobalReset);
        chipWrite(MB::kGlobalReset, grBefore | 1U);
        IOSleep(10);
        chipWrite(MB::kGlobalReset, grBefore & ~1U);
        IOSleep(10);
        const uint32_t grAfter = chipRead(MB::kGlobalReset);
        cachedWin = 0xFFFFFFFFU;
        const uint32_t stBefore = bar.read(MB::kMhiStatus);
        bar.write(MB::kMhiCtrl, MB::kMhiCtrlReset);
        IOSleep(10);
        const uint32_t socVer = chipRead(MB::kTcsrSocHwVersion);
        if (logWifi)
            IOLog("[GAOKUN-WIFI] W3 chipReset ltssm=%x hot=%x cookie=%x warm=%x cause=%x gr=%x->%x st=%x->%x soc=%x ver=%x\n",
                  ltssm, hot, cookie, warm, cause, grBefore, grAfter,
                  stBefore, bar.read(MB::kMhiStatus), socVer, bar.read(MB::kMhiVer));
    }

    // 6. Disable EP ASPM L0s/L1 and point MSI (4 vectors) at sinkIova (Gts8WifiProbe.cpp).
    {
        uint32_t capPtr = cfg.read(0x34U) & 0xFCU;
        for (unsigned hops = 0; capPtr >= 0x40U && capPtr < 0xFCU && hops < 48U; ++hops) {
            const uint32_t capHdr = cfg.read(capPtr);
            const uint8_t capId = static_cast<uint8_t>(capHdr & 0xFFU);
            if (capId == 0x10U) {
                const uint32_t lcsr = cfg.read(capPtr + 0x10U);
                cfg.write(capPtr + 0x10U, lcsr & ~0x3U);
            } else if (capId == 0x05U) {
                const bool is64 = ((capHdr >> 16) & 0x80U) != 0U;
                if(live) {
                    if(((capHdr>>17)&7U)<2U || capPtr>(is64?0xf0U:0xf4U) || !live->io.healthy()) {
                        snprintf(row,size,"W3MHI end=msi-cap");return;
                    }
                    cfg.write(capPtr,capHdr & ~(1U<<16));
                }
                cfg.write(capPtr + 0x04U, static_cast<uint32_t>(sinkIova));
                if (is64) {
                    cfg.write(capPtr + 0x08U, static_cast<uint32_t>(sinkIova >> 32));
                    cfg.write(capPtr + 0x0cU, 0U);
                } else {
                    cfg.write(capPtr + 0x08U, 0U);
                }
                const uint32_t mc = ((capHdr >> 16) & ~0x70U) | 0x20U | 1U; // 4 vectors, enabled
                cfg.write(capPtr, (capHdr & 0xFFFFU) | (mc << 16));
                if(live) {
                    live->msi=((cfg.read(capPtr)>>16)&0x71)==0x21 &&
                        cfg.read(capPtr+4)==uint32_t(sinkIova) &&
                        (!is64 || cfg.read(capPtr+8)==uint32_t(sinkIova>>32)) &&
                        !(cfg.read(capPtr+(is64?12:8))&0xffffU);
                    if(!live->msi){snprintf(row,size,"W3MHI end=msi-readback");return;}
                }
            }
            capPtr = (capHdr >> 8) & 0xFCU;
        }
    }

    if(live && (!live->msi || !live->io.healthy())) {
        snprintf(row,size,"W3MHI end=msi-sink");return;
    }

    // 7. MHI context layout & helpers (exact match to Gts8WifiProbe.cpp:890-946).
    constexpr uint32_t kCtxBytes = 44U, kChannels = 128U, kEvents = 2U, kEl = 16U;
    constexpr uint32_t kEvOff = kChannels * kCtxBytes; // 0x1600
    constexpr uint32_t kCmdOff = kEvOff + kEvents * kCtxBytes; // 0x1658
    constexpr uint32_t kEvLen[kEvents] = { 32U * kEl, 256U * kEl };
    constexpr uint32_t kCtxRegionBytes = 0x4000U; // 16 KiB [0x0000..0x4000)

    auto put64Reg = [&](uint32_t lowOff, uint64_t v) {
        bar.write(lowOff, static_cast<uint32_t>(v));
        bar.write(lowOff + 4U, static_cast<uint32_t>(v >> 32));
    };
    auto putU32 = [&](uint32_t off, uint32_t v) { memcpy(dmaBase + off, &v, 4U); };
    auto putU64 = [&](uint32_t off, uint64_t v) { memcpy(dmaBase + off, &v, 8U); };
    auto getU64 = [&](uint32_t off) -> uint64_t {
        uint64_t v = 0ULL;
        memcpy(&v, dmaBase + off, 8U);
        return v;
    };

    auto programContexts = [&]() {
        bzero(dmaBase, kCtxRegionBytes);
        uint32_t cur = (kCmdOff + kCtxBytes + 4095U) & ~4095U; // 0x2000
        uint64_t evBase[kEvents];
        for (uint32_t i = 0; i < kEvents; ++i) {
            evBase[i] = iovaBase + cur;
            const uint32_t at = kEvOff + i * kCtxBytes;
            putU32(at + 0U, i == 0U ? 0U : (1U << 16));
            putU32(at + 4U, 1U);     // MHI_ER_TYPE_VALID
            putU32(at + 8U, i + 1U); // MSI vector 1, 2
            putU64(at + 12U, evBase[i]);
            putU64(at + 20U, kEvLen[i]);
            putU64(at + 28U, evBase[i]);
            putU64(at + 36U, evBase[i] + kEvLen[i] - kEl);
            cur += kEvLen[i];
        }
        const uint64_t cmdBase = iovaBase + cur;
        putU64(kCmdOff + 12U, cmdBase);
        putU64(kCmdOff + 20U, 8U * kEl);
        putU64(kCmdOff + 28U, cmdBase);
        putU64(kCmdOff + 36U, cmdBase);
        cleanDmaRange(dmaBase, kCtxRegionBytes);

        put64Reg(0x58U, iovaBase);            // CCABAP
        put64Reg(0x60U, iovaBase + kEvOff);   // ECABAP
        put64Reg(0x68U, iovaBase + kCmdOff);  // CRCBAP
        put64Reg(0x80U, 0ULL); put64Reg(0x88U, 0xFFFFFFFFULL); // CTRL BASE/LIMIT
        put64Reg(0x98U, 0ULL); put64Reg(0xA0U, 0xFFFFFFFFULL); // DATA BASE/LIMIT
        bar.write(MB::kMhiCfg, (bar.read(MB::kMhiCfg) & ~0xFFFF0000U) | (kEvents << 16));
        const uint32_t erdb = bar.read(MB::kMhiErdbOff);
        if (erdb != 0U && erdb + 8U * kEvents <= kW3BarBytes) {
            for (uint32_t i = 0; i < kEvents; ++i) {
                bar.ringDoorbell(erdb + 8U * i, evBase[i] + kEvLen[i] - kEl);
            }
        }
    };

    uint64_t ackedRp[kEvents] = {};
    auto eventAck = [&]() -> unsigned {
        const uint32_t erdb = bar.read(MB::kMhiErdbOff);
        if (erdb == 0U || erdb + 8U * kEvents > kW3BarBytes) return 0U;
        cleanDmaRange(dmaBase + 0x1000U, 0x1000U); // invalidate cached event contexts
        unsigned moved = 0U;
        for (unsigned r = 0U; r < kEvents; ++r) {
            const uint32_t at = kEvOff + r * kCtxBytes;
            const uint64_t base = getU64(at + 12U);
            const uint64_t len = getU64(at + 20U);
            const uint64_t rp = getU64(at + 28U);
            if (rp == ackedRp[r] || rp < base || rp >= base + len) continue;
            ackedRp[r] = rp;
            const uint64_t wp = (rp == base) ? (base + len - kEl) : (rp - kEl);
            putU64(at + 36U, wp);
            cleanDmaRange(dmaBase + 0x1000U, 0x1000U);
            bar.ringDoorbell(erdb + 8U * r, wp);
            ++moved;
        }
        return moved;
    };

    // 8. Drive UniXNU-gts8wifi MhiBoot state machine:
    //    BHI (512 KiB SBL) -> READY -> contexts + M0 -> SBL -> BHIe (full amss.bin) -> AMSS.
    MB::MhiBoot boot{};
    const MB::MhiIo mio{
        [](void *ctx, uint32_t reg) -> uint32_t { return static_cast<MmioBus *>(ctx)->read(reg); },
        [](void *ctx, uint32_t reg, uint32_t val) { static_cast<MmioBus *>(ctx)->write(reg, val); },
        &bar,
        kW3BarBytes,
    };
    if (MB::open(&boot, &mio) != 0 || (live &&
        (boot.bhi>MB::kWindowStart-MB::kBhiErrDbg3-4U ||
         boot.bhie>MB::kWindowStart-MB::kBhieTxVecStatus-4U))) {
        snprintf(row, size, "W3MHI end=layout s=%u bhi=%x bhie=%x", fwSrc, boot.bhi, boot.bhie);
        return;
    }

    // Same aligned context addresses before BHI and at READY. No legacy
    // cursor arithmetic or reinitialization once M0 has been requested.
    if(!live)programContexts();
    else if(!live->io.healthy() || !live->session.ctl.prepare(live->io,true) || !live->io.good) {
        snprintf(row,size,"W3MHI end=ipcr-layout");return;
    }
    const uint32_t sblBytes = (fwBytes < M::kBhieChunkBytes) ? fwBytes : M::kBhieChunkBytes;
    uint32_t phase = MB::begin(&boot, 0U, amssIova, sblBytes, vecIova, vecBytes, 0x5eedU);
    uint32_t lastPhase = phase;
    unsigned phaseMs = 0U;
    unsigned totalMs = 0U;
    unsigned totalAcked = 0U;
    unsigned linkAway = 0U;

    auto link = [&](unsigned ms) { return MB::linkAction(dbi.read(0x728U), ms); };
    auto lost = [&]() { snprintf(row, size, "W3MHI end=link-lost"); };
    while (phase != MB::MhiDone && phase != MB::MhiFailed) {
        // Check DesignWare PORT_DEBUG0 LTSSM (0x11..0x14 = L0/L0s/L1) before reading BAR0.
        const auto action = link(phaseMs);
        if(live && stopping()){snprintf(row,size,"W3MHI end=stopped");return;}
        if (action == MB::LinkAction::Stop) {
            // Retain the live DMA mapping. No endpoint diagnostic reads.
            lost();
            return;
        }
        if (action == MB::LinkAction::Wait) {
            ++linkAway;
            IOSleep(2);
            phaseMs += 2U;
            totalMs += 2U;
            continue;
        }
        if(live && !live->io.healthy()) {snprintf(row,size,"W3MHI end=boot-fault");return;}
        if (phase == MB::MhiNeedContexts) {
            if(live) {
                if(!live->prepareM0()){snprintf(row,size,"W3MHI end=ipcr-layout");return;}
            } else programContexts();
            phase = MB::contextsDone(&boot);
        } else {
            phase = MB::step(&boot);
        }
        if (phase != MB::MhiNeedContexts && phase != MB::MhiDone && phase != MB::MhiFailed) {
            if (link(phaseMs) == MB::LinkAction::Poll) {
                if(!live)totalAcked+=eventAck();
                else if(live->prepared) {
                    totalAcked+=live->session.ctl.service(live->io,nullptr);
                    if(live->session.ctl.halted() || !live->io.good) {
                        snprintf(row,size,"W3MHI end=boot-event");return;
                    }
                }
            }
        }
        if (phase != lastPhase) {
            if (logWifi)
                IOLog("[GAOKUN-WIFI] W3 phase %u->%u ee=%u st=%x ms=%u ack=%u\n",
                      lastPhase, phase, boot.ee, boot.state, totalMs, totalAcked);
            lastPhase = phase;
            phaseMs = 0U;
        } else if (phaseMs >= 10000U) {
            if (link(phaseMs) != MB::LinkAction::Poll) { lost(); return; }
            phase = MB::timeout(&boot);
            break;
        }
        IOSleep(2);
        phaseMs += 2U;
        totalMs += 2U;
    }

    if(!live)cleanDmaRange(dmaBase + 0x6000U, 64U);
    uint32_t msiSink = 0U;
    memcpy(&msiSink, (live?live->transport.base:dmaBase) + 0x6000U, 4U);
    uint32_t evtAfter = 0U;
    GaokunNvme::Pcie::EventInfo event{};
    GaokunWifi::Paging::Stats stats{paging};
    const uint32_t gerr = gaokun_wifi_smmu_status(&evtAfter, evtBefore, &event,
                                                  paging.mode ? &stats : nullptr);
    if (paging.mode) {
        if (evtAfter > 64U || (evtAfter != evtBefore && !event.id)) {
            snprintf(gPagingRow, sizeof(gPagingRow), "W3PG unavailable");
        } else {
            snprintf(gPagingRow, sizeof(gPagingRow),
                     "W3PG mode=%u rw=%u writes=%u hits=%u min=%u max=%u",
                     paging.mode, paging.writablePages(), stats.writes, stats.hits, stats.low, stats.high);
        }
    }
    if (event.id) {
        const bool wifi = event.sid == W::kWifiSid;
        const char *owner = wifi ? "wifi" : event.sid == GaokunNvme::Pcie::kSid ? "nvme" : "other";
        // Address and RnW are only interpreted for S1 translation/address/access/permission faults.
        const bool known = event.id >= 0x10 && event.id <= 0x13 && !event.stage2;
        const char *region = "na";
        if (known && wifi) {
            region = event.address < iovaBase || event.address >= iovaBase + uint64_t(bootPages)*4096 ?
                     "out" : event.address < amssIova ? "ctrl" : "fw";
        }
        const int n = snprintf(gEventRow, sizeof(gEventRow),
                 "W3EV id=%x owner=%s region=%s rw=%s s2=%u stall=%u",
                 event.id, owner, region, known ? (event.read ? "r" : "w") : "na",
                 unsigned(event.stage2), unsigned(event.stall));
        if (event.wifi + event.nvme + event.other > 1) {
            const size_t used = n > 0 && size_t(n) < sizeof(gEventRow) ? size_t(n) : 0;
            const int extra = snprintf(gEventRow + used, sizeof(gEventRow) - used,
                                       " count=%u/%u/%u mixed=%u", event.wifi, event.nvme,
                                       event.other, unsigned(event.mixed));
            if (!used || extra < 0 || size_t(extra) >= sizeof(gEventRow) - used)
                snprintf(gEventRow, sizeof(gEventRow), "W3EV unavailable");
        }
    } else if (evtAfter != evtBefore || evtAfter > 64U) {
        snprintf(gEventRow, sizeof(gEventRow), "W3EV unavailable");
    }
    // The last IOSleep may straddle link retraining. Do not touch BAR0 then.
    if (link(phaseMs) != MB::LinkAction::Poll) { lost(); return; }
    const uint32_t finalEe = MB::readEe(&boot);
    const uint32_t finalMhi = bar.read(MB::kMhiStatus);
    const uint32_t bhiSt = bar.read(boot.bhi + MB::kBhiStatus);
    const uint32_t bhieSt = bar.read(boot.bhie + MB::kBhieTxVecStatus);
    const uint32_t errCode = boot.errcode ? boot.errcode : bar.read(boot.bhi + MB::kBhiErrCode);
    const uint32_t errDbg1 = bar.read(boot.bhi + MB::kBhiErrDbg1);
    const uint32_t errDbg2 = bar.read(boot.bhi + MB::kBhiErrDbg2);
    const uint32_t errDbg3 = bar.read(boot.bhi + MB::kBhiErrDbg3);

    IOLog("[GAOKUN-WIFI] W3 %s ms=%u ph=%u fail=%u/%u ee=%u mhi=%x bhi=%x bhie=%x err=%x dbg=%x/%x/%x ack=%u link=%u sink=%x smmu=%x evt=%u->%u\n",
          phase == MB::MhiDone ? "MISSION" : "FAIL", totalMs, boot.phase, boot.failed_phase,
          boot.error, finalEe, finalMhi, bhiSt, bhieSt, errCode, errDbg1, errDbg2, errDbg3,
          totalAcked, linkAway, msiSink, gerr, evtBefore, evtAfter);

    if(live) {
        live->bhi=boot.bhi;
        live->mission=phase==MB::MhiDone && live->prepared && !boot.error &&
            finalEe==MB::MhiEeAmss && (finalMhi&0xff05U)==0x201U &&
            (bhiSt>>30)==MB::kXferSuccess && !gerr && evtBefore==evtAfter &&
            live->io.healthy() && !live->session.ctl.halted();
    }
    const char *endStr = (phase == MB::MhiDone) ? "ok" :
                         (boot.error == MB::MhiErrTimeout) ? "timeout" :
                         (boot.error == MB::MhiErrBhi) ? "bhi-err" :
                         (boot.error == MB::MhiErrBhie) ? "bhie-err" :
                         (boot.error == MB::MhiErrRddm) ? "rddm" :
                         (boot.error == MB::MhiErrSysErr) ? "syserr" : "fail";
    snprintf(row, size, "W3MHI end=%s s=%u p=%u/%u ee=%u mhi=%x bhi=%x e=%x err=%x evt=%u->%u",
             endStr, fwSrc, boot.failed_phase, boot.error, finalEe, finalMhi, bhiSt,
             errCode, gerr, evtBefore, evtAfter);
}

char gInventory[96] = {};
char gSmmuRow[96] = {};
GaokunWifi::Report gReport = {};
const char *gStatus = nullptr;
unsigned gMode = 0U;
constexpr char kPending[] = "pending";
char gSummary[320] = {};
bool gBridgeRefused = false;
char gRefusalRow[96] = {};

void wifiProbeWorker(void *, wait_result_t) {
    thread_set_thread_name(current_thread(),
                           gMode == 5U ? "gaokun-ath11k" :
                           gMode == 4U ? "gaokun-wifi-w3" :
                           gMode == 3U ? "gaokun-wifi-w2s" :
                           gMode == 2U ? "gaokun-wifi-w2" : "gaokun-wifi-w1");
    {
        gaokun::ReadBus bus;
        gaokun_wifi_inventory(gInventory,sizeof(gInventory));
        gSmmuRow[0] = '\0';
        const char *result = nullptr;
        if (gMode >= 2U) {
            DbiAtu0Bus dbiAtu0;
            CfgCommandBus cfgWrite;
            result = GaokunWifi::probeWithEpMem(bus, dbiAtu0, cfgWrite, gReport);
        } else {
            result = GaokunWifi::probeReadOnly(bus, gReport);
        }
        GaokunWifi::formatLine(result, gReport, gSummary, sizeof(gSummary));
        IOLog("[GAOKUN-WIFI] mode=%u %s\n", gMode, gSummary);
        if (gMode == 3U || gMode == 4U) {
            // Re-verify BME=0 before touching PCIe SMMUv3 SID 0x60100.
            const bool epQuiescent = result && strcmp(result, "ready") == 0 &&
                                     (gReport.epCommand & GaokunWifi::kCmdBme) == 0U &&
                                     (gReport.rcCommand & GaokunWifi::kCmdBme) == 0U;
            if (gMode == 3U) {
                gaokun_wifi_smmu_selftest(epQuiescent, gSmmuRow, sizeof(gSmmuRow));
            } else {
                if(gIpcrRequested)gOwner=new WifiOwner;
                if(gIpcrRequested && !gOwner)snprintf(gSmmuRow,96,"W3MHI end=owner-alloc");
                else runW3Boot(epQuiescent,gReport,gSmmuRow,sizeof(gSmmuRow));
                if(gOwner && !gOwner->mission) {
                    if(gOwner->pinned) {
                        gOwner->fault(WL::Error::Bootstrap);
                        publishRadio(*gOwner);
                    } else {
                        gOwner->discardInactive();
                        delete gOwner;
                        gOwner=nullptr;
                    }
                }
            }
            IOLog("[GAOKUN-WIFI] %s\n", gSmmuRow);
        }
        __atomic_store_n(&gStatus, result, __ATOMIC_RELEASE);
        if(gMode==5 && result && !strcmp(result,"ready") &&
           !((gReport.epCommand|gReport.rcCommand)&GaokunWifi::kCmdBme))startAth(gReport);
        if(gOwner && gOwner->mission)serviceRadio(*gOwner);
        if(gOwner && gOwner->scan)gOwner->scan->path.tx.clear();
    }
    thread_terminate(current_thread());
}

} // namespace

extern "C" void gaokun_wifi_w1_probe(void);
extern "C" unsigned gaokun_wifi_w1_rows(char (*)[96]);
extern "C" void gaokun_wifi_w1_probe(void) {
    unsigned mode = 0U;
    if (!PE_parse_boot_argn("gaokun-wifi", &mode, sizeof(mode)) ||
        (mode != 1U && mode != 2U && mode != 3U && mode != 4U && mode != 5U))
        return;
    // Reject invalid combinations before any PCIe access. The legacy scan flag stays rejected.
    unsigned ipcr=0,tail=0,paging=0,w5=0;
    PE_parse_boot_argn("gaokun-wifi-w5",&w5,sizeof(w5));
    PE_parse_boot_argn("gaokun-wifi-ipcr",&ipcr,sizeof(ipcr));
    PE_parse_boot_argn("gaokun-wifi-tail",&tail,sizeof(tail));
    PE_parse_boot_argn("gaokun-wifi-paging",&paging,sizeof(paging));
    unsigned qmiValue = 0U, scanValue = 0U;
    const bool qmiArg = PE_parse_boot_argn("gaokun-wifi-qmi", &qmiValue, sizeof(qmiValue));
    const bool scanArg = PE_parse_boot_argn("gaokun-wifi-scan", &scanValue, sizeof(scanValue));
    char selector[32]{};
    W5::JoinTarget join{};
    const bool targeted=PE_parse_boot_argn("gaokun-join",selector,sizeof(selector));
    unsigned w6=0;
    PE_parse_boot_argn("w6",&w6,sizeof(w6));
    unsigned ui=0,burst=0;
    PE_parse_boot_argn("wifi-ui",&ui,sizeof(ui));
    PE_parse_boot_argn("w6-burst",&burst,sizeof(burst));
    if ((mode==5U && (ui || burst || targeted || ipcr || tail || paging || w5 || w6 || qmiArg || scanArg)) ||
        ui>1 || burst>1 || ((ui || burst) && (w6!=4 || tail!=3)) ||
        (w6 && (w6>4 || !targeted)) || (targeted && (w5!=1 || !join.parse(selector,joinHash))) ||
        gaokun::wifi_bridge::refuse(mode == 4U, qmiArg, qmiValue, scanArg, scanValue,ipcr,tail,paging,w5,w6)) {
        gaokun::wifi_bridge::formatRefusal(gRefusalRow, sizeof(gRefusalRow), qmiValue, scanValue);
        __atomic_store_n(&gBridgeRefused, true, __ATOMIC_RELEASE);
        return;
    }
    const char *expected = nullptr;
    if (!__atomic_compare_exchange_n(&gStatus, &expected, kPending, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return;
    gMode = mode;
    gIpcrRequested=mode==4U && ipcr==1;
    gQmiRequested=gIpcrRequested && qmiArg && qmiValue==1;
    gW5Requested=gQmiRequested && w5==1;
    gW6Requested=gW5Requested && targeted && w6>=1;
    gPairwiseRequested=gW6Requested && w6>=2;
    gConfirmRequested=gPairwiseRequested && w6>=3;
    gNetRequested=gConfirmRequested && w6==4;
    gMenuRequested=gNetRequested && ui;
    gBurstRequested=gNetRequested && burst;
    gJoin=join;

    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(wifiProbeWorker, nullptr, &thread) == KERN_SUCCESS) {
        thread_deallocate(thread);
    } else {
        __atomic_store_n(&gStatus, "thread", __ATOMIC_RELEASE);
    }
}

extern "C" unsigned gaokun_wifi_w1_rows(char (*rows)[96]) {
    if (__atomic_load_n(&gBridgeRefused, __ATOMIC_ACQUIRE)) {
        snprintf(rows[0], 96, "%s", gRefusalRow);
        return 1U;
    }
    const char *st = __atomic_load_n(&gStatus, __ATOMIC_ACQUIRE);
    if (!st) return 0;
    if (st == kPending) {
        snprintf(rows[0],96,"WIFI1 end=pending");
        return 1;
    }
    const auto &r=gReport;
    const GaokunWifi::LinkText link(r);
    snprintf(rows[0],96,"WIFI1 end=%s pwr=%x clk=%x pins=%x rc=%x ep=%x",
             st,r.power,r.halted,r.pins,r.rcCommand,r.epCommand);
    snprintf(rows[1],96,"WIFI1 cfg=%x off=%x entry=%x link=%x atu=%x id=%x",
             r.sidCfg,r.sidOffset,r.sidEntry,r.link,r.windows,r.id);
    snprintf(rows[2],96,"WIFI1 bar=%x pa=%x bytes=%x ver=%x stat=%x%s",
             r.bar,r.mapped,r.mapLen,r.mhiVer,r.mhiStat,link.lnk2);
    snprintf(rows[3],96,"WIFI1 bhi=%x ee=%x status=%x soc=%x tempAtu=%u%s",
             r.bhiOff,r.bhiEe,r.bhiStat,r.tcsrSoc,r.temporary,link.d1);
    unsigned n = 4U;
    if (gInventory[0]) snprintf(rows[n++],96,"%s",gInventory);
    if(gMode==5U)return n+athRows(rows+n);
    if (gSmmuRow[0]) snprintf(rows[n++],96,"%s",gSmmuRow);
    if (gEventRow[0]) snprintf(rows[n++],96,"%s",gEventRow);
    if (gPagingRow[0]) snprintf(rows[n++],96,"%s",gPagingRow);
    n+=radioSample(rows+n);
    return n;
}

extern "C" void gaokun_wifi_stop(void);
extern "C" void gaokun_wifi_stop(void) {
    __atomic_store_n(&gWifiStopping,1U,__ATOMIC_RELEASE);
#if GK3_MAIN
    wifiHold.stop();
#endif
    // Do not depend on the sleeping pump running before PCIe powers down.
    if(gaokun_wifi_msi_quiesce)gaokun_wifi_msi_quiesce();
}
