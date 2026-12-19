// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunNvme.cpp: Native PCIe NVMe block driver for Huawei MateBook E Go (SC8280XP).
// Boots macOS 27.3 directly from internal NVMe with read access across the disk
// and LBA-whitelisted write access strictly limited to Apple_APFS "macOS-Data".
#include "GaokunNvme.h"
#include "GaokunNvmeSmmu.h"
#if GK3_MAIN
#include "GaokunWifiSmmu.h"
#endif
#include "GaokunNvmeGpt.h"
#include "GaokunBootLog.h"
#include <stdarg.h>
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1
#include "GaokunNvmeBlock.h"
#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/c++/OSKext.h>
#include <mach/kmod.h>
#include <mach/vm_param.h>
#include <ptrauth.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>

OSDefineMetaClassAndStructors(GaokunNvmeBlock, IOBlockStorageDevice)
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" { uint32_t gk_storage_verified; }
extern "C" int gk_block_authenticates(IOService *service,const char *uuid,uint8_t *digest) {
    if (!service || service!=__atomic_load_n(&GkImages::provider,__ATOMIC_ACQUIRE)) return -1;
    if (!uuid || !__atomic_load_n(&gk_storage_verified,__ATOMIC_ACQUIRE) ||
        __atomic_load_n(&GkImages::rejected,__ATOMIC_ACQUIRE)) return 0;
    for (const auto &im:GkImages::volumes) {
        if (strcmp(uuid,im.uuid)) continue;
        if (digest) memcpy(digest,im.digest,sizeof im.digest);
        return 1;
    }
    return 0;
}
extern "C" void gaokun_nvme_init_class() __asm__("__GLOBAL__sub_I_GaokunNvme.cpp");
extern "C" kern_return_t OSKextLoadKextWithIdentifier(const char *);

namespace {
namespace Pcie = GaokunNvme::Pcie;
IOBufferMemoryDescriptor *pinned = nullptr;
IOBufferMemoryDescriptor *tableMemory = nullptr;
Pcie::Trace dmaTrace = {};
const char *prepareSmmu(GaokunNvme::Report &r);
struct Bus {
    IOMemoryMap *window = nullptr;
    ~Bus() { if (window) window->release(); }
    bool map(uint32_t address, uint32_t length) {
        if (window) window->release();
        IODeviceMemory *mem = IODeviceMemory::withRange(address, length);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        return window && window->getVirtualAddress();
    }
    uint32_t read(unsigned offset) const {
        return reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset / 4];
    }
    void write(unsigned offset, uint32_t value) {
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void write64(unsigned offset, uint64_t value) {
        reinterpret_cast<volatile uint64_t *>(window->getVirtualAddress())[offset / 8] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void acquire() const { __asm__ volatile("dmb oshld" ::: "memory"); }
    void clean(Pcie::Tables &tables) const {
        sync(reinterpret_cast<uint32_t *>(&tables), sizeof(tables));
    }
    bool enabled(bool want) const {
        for (unsigned i = 0; i < 100; ++i) {
            if (bool(read(0x1004) & GaokunNvme::kOn) == want) return true;
            IODelay(10);
        }
        return false;
    }
    void spin() const { IODelay(2); }
    void pause() const { IOSleep(1); }
    void sync(uint32_t *p, unsigned bytes) const {
        bytes = (bytes + 63U) & ~63U;
        for (uintptr_t va = reinterpret_cast<uintptr_t>(p); bytes; bytes -= 64U, va += 64U)
            __asm__ volatile("dc civac, %0" :: "r"(va) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
    const char *runIdentify(GaokunNvme::Report &r) {
        Bus parf = {};
        GaokunNvme::readRouting(parf, r);
        if (r.sidCfg != 1 || r.sidOffset) {
            printf("[GAOKUN-NVME] routing rejected: sidCfg=0x%x sidOffset=0x%x\n",
                   r.sidCfg, r.sidOffset);
            return "routing";
        }
        const unsigned count = GaokunNvme::pageCount(r);
        unsigned translate = 0;
        PE_parse_boot_argn("gaokun-nvme-smmu", &translate, sizeof(translate));
        const IOOptionBits opts = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone;
        if (translate != 1) return "requires-smmu";
        auto *buf = IOBufferMemoryDescriptor::withOptions(opts, count * 4096, Pcie::kPage);
        if (!buf) return "dma-alloc";
        if (buf->prepare() != kIOReturnSuccess) {
            buf->release();
            return "dma-pin";
        }
        auto *pages = static_cast<uint32_t *>(buf->getBytesNoCopy());
        for (unsigned i = 0; i < count; ++i) {
            IOByteCount length = 0;
            const uint64_t pa = buf->getPhysicalSegment(i * 4096, &length, kIOMemoryMapperNone);
            r.dma[i] = length >= 4096 ? pa : 0;
        }
        if (!pages || (reinterpret_cast<uintptr_t>(pages) & 4095U) || !GaokunNvme::validDma(r)) {
            buf->complete();
            buf->release();
            return "dma-range";
        }
        pinned = buf;
        const char *result = GaokunNvme::identify(*this, r, pages, translate ? prepareSmmu : nullptr);
        if (translate && tableMemory && dmaTrace.configured) {
            Bus smmu = {};
            if (smmu.map(Pcie::kBase, Pcie::kMapBytes)) {
                auto *tables = static_cast<Pcie::Tables *>(tableMemory->getBytesNoCopy());
                Pcie::snapshot(smmu, *tables, dmaTrace);
            }
        }
        return result;
    }
};

const char *prepareSmmu(GaokunNvme::Report &r) {
    Bus smmu = {};
    if (!smmu.map(Pcie::kBase, Pcie::kMapBytes)) return "smmu-map";
    // DMA structures stay pinned across all exits, including a failed enable.
    const IOOptionBits opts = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone;
    tableMemory = IOBufferMemoryDescriptor::withOptions(opts, sizeof(Pcie::Tables), Pcie::kPage);
    if (!tableMemory || tableMemory->prepare() != kIOReturnSuccess) return "smmu-alloc";
    auto *tables = static_cast<Pcie::Tables *>(tableMemory->getBytesNoCopy());
    if (!tables || reinterpret_cast<uintptr_t>(tables) % Pcie::kPage) return "smmu-va";
    uint64_t pa[Pcie::kTablePages] = {};
    for (unsigned i = 0; i < Pcie::kTablePages; ++i) {
        IOByteCount length = 0;
        pa[i] = tableMemory->getPhysicalSegment(i * Pcie::kPage, &length, kIOMemoryMapperNone);
        if (length < Pcie::kPage) return "smmu-pa";
    }
    return Pcie::start(smmu, *tables, pa, r.dma, GaokunNvme::pageCount(r), dmaTrace);
}

namespace Log = GaokunNvme::Log;
Log::Journal journal = {};
Log::Stream consoleStream = {};
volatile uint32_t *logMMIO;
const char *logState = "off";
uint8_t logging, recording, firstPanic;
uint32_t committed;
uint64_t lastTick, lastHud;

// The logger never waits for the filesystem, the scheduler or queue 1.
// Use the mapped doorbells directly, even from a panic with IRQs disabled.
struct LogIO {
    uint64_t deadline;
    static uint64_t ms() {
        uint64_t now, freq;
        __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
        __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
        return now / (freq >= 1000 ? freq / 1000 : 19200);
    }
    bool live() const { return ms() < deadline; }
    void sync(void *ptr, unsigned length) const {
        for (uintptr_t addr = uintptr_t(ptr); length; addr += 64, length -= 64)
            __asm__ volatile("dc civac, %0" :: "r"(addr) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void doorbell(unsigned off, unsigned value) const {
        logMMIO[off / 4] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
};

void setLogState(const char *state) {
    __atomic_store_n(&logState, state, __ATOMIC_RELEASE);
}

bool beginLog() {
    if (!__atomic_load_n(&logging, __ATOMIC_ACQUIRE) ||
        __atomic_test_and_set(&recording, __ATOMIC_ACQUIRE)) return false;
    if (__atomic_load_n(&logging, __ATOMIC_ACQUIRE)) return true;
    __atomic_clear(&recording, __ATOMIC_RELEASE);
    return false;
}

void endLog(bool ok) {
    if (!ok) {
        __atomic_store_n(&logging, 0, __ATOMIC_RELEASE);
        setLogState("io-error");
    }
    __atomic_store_n(&committed, journal.submitted, __ATOMIC_RELEASE);
    __atomic_clear(&recording, __ATOMIC_RELEASE);
}

#if GK3_USB_REPORT
// One survey worker, no wrapping. A checkpoint publishes immutable bytes.
// Only the current owner of the journal can advance usbSaved. A busy
// journal defers a batch to the next checkpoint or regular session sample.
char usbReport[sizeof(Log::Record::text)];
unsigned usbUsed,usbPublished,usbSaved;
bool usbOverflow;
void appendUsb(const char *text) {
    if(usbOverflow)return;
    constexpr char overflow[]="GK3USB report truncated\n";
    const size_t room=sizeof(usbReport)-usbUsed;
    const int n=snprintf(usbReport+usbUsed,room,"GK3USB %s\n",text);
    if(n<0 || size_t(n)>room-sizeof(overflow)) {
        memcpy(usbReport+usbUsed,overflow,sizeof(overflow)-1);
        usbUsed+=sizeof(overflow)-1;
        usbOverflow=true;
    } else usbUsed+=unsigned(n);
}
bool flushUsb(LogIO &io) {
    const unsigned end=__atomic_load_n(&usbPublished,__ATOMIC_ACQUIRE);
    if(end==usbSaved || !io.live())return true;
    if(end<usbSaved || end>sizeof(usbReport))return false;
    memcpy(journal.out->text,usbReport+usbSaved,end-usbSaved);
    if(!journal.commit(io,Log::Hud,end-usbSaved))return false;
    usbSaved=end;
    return true;
}
#endif

const char *startLog(GaokunNvme::Queue<Bus> &q) {
    if (!q.r.logRequested) return nullptr;
    const char *state = "init";
    uint64_t next = 0;
    const char *err = Log::checkFile(q, next, state);
    if (err || !next) {
        setLogState(err ? err : state);
        return err;
    }
    logMMIO = reinterpret_cast<volatile uint32_t *>(q.bus.window->getVirtualAddress());
    journal = {next, next, q.r.dma[15], q.r.nsid, 0, q.pages + 13 * 1024,
               q.pages + 14 * 1024, reinterpret_cast<Log::Record *>(q.pages + 15 * 1024)};
    LogIO io{LogIO::ms() + 500};
    constexpr char title[] = "Gaokun3 " GK3_RELEASE " macOS 27.3 26C5035r";
    memcpy(journal.out->text, title, sizeof title - 1);
    if (!journal.commit(io, Log::Start, sizeof title - 1)) {
        setLogState("start-error");
        return nullptr;
    }
    if (auto error = q.read(Log::file + 8*(1+(next-1)%Log::records),8)) return error;
    if (memcmp(q.pages+2048,journal.out,4096) || !journal.drain(io,consoleStream)) {
        setLogState("verify-error");
        return nullptr;
    }
    lastTick = LogIO::ms();
    __atomic_store_n(&committed, journal.submitted, __ATOMIC_RELEASE);
    setLogState("ready");
    __atomic_store_n(&logging, 1, __ATOMIC_RELEASE);
    return nullptr;
}
} // namespace

extern "C" void gaokun_log_putc(char c) {
    consoleStream.put(c);
}

extern "C" void gaokun_mount_summary(char *,size_t);
extern "C" void gaokun_preempt_summary(char *,size_t);
extern "C" void gaokun_log_tick(char (*rows)[96], unsigned count) {
    const uint64_t now = LogIO::ms();
    if (!beginLog()) return;
    if (now - lastTick < 2000) { endLog(true); return; }
    lastTick = now;
    LogIO io{now + 200};
    bool ok = journal.drain(io, consoleStream);
    if (ok && io.live() && now - lastHud >= 2000) {
        lastHud = now;
        unsigned length = 0;
        for (unsigned i = 0; i < count && length + 96 < sizeof(journal.out->text); ++i) {
            const size_t n = strnlen(rows[i], 95);
            memcpy(journal.out->text + length, rows[i], n);
            length += static_cast<unsigned>(n);
            journal.out->text[length++] = '\n';
        }
        gaokun_preempt_summary(journal.out->text+length,sizeof(journal.out->text)-length);
        length+=static_cast<unsigned>(strlen(journal.out->text+length));
        ok = journal.commit(io, Log::Hud, length);
    }
#if GK3_USB_REPORT
    if(ok)ok=flushUsb(io);
#endif
    endLog(ok);
}

#if GK3_USB_HOST
extern "C" void gaokun_cover_panic(char *,size_t);
#endif

namespace {
// Same thread stack and PAC keys as osfmk/kern/backtrace.c. Stay on the
// current kernel stack, including both words of every arm64 frame record.
// An IRQ/exception stack or a damaged chain yields a short or empty trace.
constexpr unsigned maxPanicFrames=8;
size_t panicFrames(char *out,size_t size,void *frame,uintptr_t caller) {
    const uintptr_t base=thread_get_kernel_stack(current_thread());
    const uintptr_t bytes=kernel_stack_size;
    uintptr_t pc[maxPanicFrames]={};
    unsigned n=0;
    if(base && bytes>=2*sizeof(uintptr_t) && base<=UINTPTR_MAX-bytes) {
        const uintptr_t last=base+bytes-2*sizeof(uintptr_t);
        uintptr_t fp=reinterpret_cast<uintptr_t>(ptrauth_strip(frame,ptrauth_key_frame_pointer));
        // Skip the panic wrappers only when the recorded LR identifies
        // them. Always bound the walk, even if a link is self-referential.
        for(unsigned i=0;i<maxPanicFrames+3 && n<maxPanicFrames;++i) {
            if((fp&15u) || fp<base || fp>last)break;
            const auto *words=reinterpret_cast<const volatile uintptr_t *>(fp);
            const uintptr_t next=reinterpret_cast<uintptr_t>(
                ptrauth_strip(reinterpret_cast<void *>(words[0]),ptrauth_key_frame_pointer));
            const uintptr_t lr=reinterpret_cast<uintptr_t>(
                ptrauth_strip(reinterpret_cast<void *>(words[1]),ptrauth_key_return_address));
            if((lr&3u) || lr<VM_MIN_KERNEL_ADDRESS)break;
            if(i<3 && lr==caller)n=0;
            else pc[n++]=lr;
            if(next<=fp)break;
            fp=next;
        }
    }
    // No heap, symbol lookup, MMIO or stack addresses in the trace.
    // Keep raw return PCs. The host looks up LR-4 in the matching image.
    size_t used=0;
    if(size<16+maxPanicFrames*19)return 0;
    used=snprintf(out,size,"GK3BT n=%u",n);
    for(unsigned i=0;i<n;++i)
        used+=snprintf(out+used,size-used," 0x%llx",(unsigned long long)pc[i]);
    out[used++]='\n';
    out[used]=0;
    return used;
}
}

extern "C" void gaokun_log_panic(const char *format, va_list *args, unsigned long caller) {
    if (__atomic_exchange_n(&firstPanic, 1, __ATOMIC_ACQ_REL) || !beginLog()) return;
    LogIO io{LogIO::ms() + 300};
    auto &text = journal.out->text;
    snprintf(text, sizeof text, "PANIC caller 0x%lx ", caller);
    const size_t n = strlen(text);
    if (format && args) {
        va_list copy;
        va_copy(copy, *args);
        // Reserve space for the trace and snapshots even for a long reason.
        vsnprintf(text + n, sizeof text - n - 1024, format, copy);
        va_end(copy);
    }
    size_t used=strlen(text);
    text[used++]='\n';
    used+=panicFrames(text+used,sizeof(text)-used,__builtin_frame_address(0),caller);
#if GK3_USB_HOST
    gaokun_cover_panic(text+used,sizeof(text)-used);
    used+=strnlen(text+used,sizeof(text)-used);
#endif
    gaokun_mount_summary(text+used,sizeof(text)-used);
    used+=strnlen(text+used,sizeof(text)-used);
    if (used<sizeof(text)) gaokun_preempt_summary(text+used,sizeof(text)-used);
    // Commit the first reason before draining the console. A later exception
    // cannot overwrite it or submit another command on a busy queue.
    endLog(journal.commit(io, Log::Panic, static_cast<unsigned>(strlen(text))) &&
           journal.drain(io, consoleStream));
}

// GPU startup runs in its own thread before WindowServer. Use
// journal pages independent of the filesystem, including on failed claims.
extern "C" void gaokun_gpu_log(const char *,...) __attribute__((format(printf,1,2)));
extern "C" void gaokun_gpu_log(const char *format,...) {
    char text[384]={};
    va_list args;
    va_start(args,format);
    vsnprintf(text,sizeof(text),format,args);
    va_end(args);
    IOLog("GK3GPU %s\n",text);
    if (!beginLog()) return;
    LogIO io{LogIO::ms()+150};
    auto *line=journal.out->text;
    snprintf(line,sizeof(journal.out->text),"GK3GPU %s\n",text);
    endLog(journal.commit(io,Log::Hud,static_cast<unsigned>(strlen(line))));
}

#if GK3_USB
// Persist each bring-up boundary. The normal console ring can fill before
// login; never put HID reports or DMA pointers in these records.
extern "C" void gaokun_usb_log(const char *,...) __attribute__((format(printf,1,2)));
extern "C" void gaokun_usb_log(const char *format,...) {
    char text[224]={};
    va_list args;
    va_start(args,format);
    vsnprintf(text,sizeof(text),format,args);
    va_end(args);
    IOLog("GK3USB %s\n",text);
#if GK3_USB_REPORT
    appendUsb(text);
#else
    if(!beginLog())return;
    LogIO io{LogIO::ms()+150};
    auto *line=journal.out->text;
    snprintf(line,sizeof(journal.out->text),"GK3USB %s\n",text);
    endLog(journal.commit(io,Log::Hud,static_cast<unsigned>(strlen(line))));
#endif
}
#if GK3_USB_REPORT
extern "C" void gaokun_usb_checkpoint(void);
extern "C" void gaokun_usb_checkpoint(void) {
    __atomic_store_n(&usbPublished,usbUsed,__ATOMIC_RELEASE);
    if(!beginLog())return;
    LogIO io{LogIO::ms()+150};
    endLog(flushUsb(io));
}
#endif
#endif

// A marker describes the requested transition. Only firmware can confirm
// a successful reset and it never returns control to this kernel.
extern "C" void gaokun_log_transition(const char *);
#if GK3_MAIN
extern "C" void gaokun_dcvs_retire(char *,size_t);
#endif
extern "C" void gaokun_log_transition(const char *phase) {
    char retire[96]={};
#if GK3_MAIN
    if (!strcmp(phase,"notify-restart") || !strcmp(phase,"notify-halt"))
        gaokun_dcvs_retire(retire,sizeof(retire));
#endif
    if (!beginLog()) return;
    LogIO io{LogIO::ms()+150};
    auto *line=journal.out->text;
    snprintf(line,sizeof(journal.out->text),"GK3Power: %s\n%s",phase,retire);
    endLog(journal.commit(io,Log::Hud,static_cast<unsigned>(strlen(line))));
}

namespace {

GaokunNvme::Report report = {};
constexpr char pending[] = "pending";
const char *status = nullptr;
constexpr char registered[] = "registered";
uint32_t requests = 0;
uint64_t servedReadBytes = 0;
uint64_t servedWriteBytes = 0;
Bus *activeBus = nullptr;

const char *diagnose(GaokunNvme::Report &r, uint32_t *pages) {
    return GaokunNvme::probeGpt(*activeBus, r, pages);
}

const char *publish(GaokunNvme::Report &r, uint32_t *pages) {
    GaokunNvme::Queue<Bus> queue{*activeBus, r, pages};
    if (auto error=startLog(queue)) return error;
    struct Lifetime {
        ~Lifetime() {
            __atomic_store_n(&logging, 0, __ATOMIC_RELEASE);
            while (__atomic_test_and_set(&recording, __ATOMIC_ACQUIRE)) IOSleep(1);
            __atomic_clear(&recording, __ATOMIC_RELEASE);
        }
    } lifetime;
    if (!GkImages::setup()) return "auth-memory";
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return "meta-load";
    gaokun_nvme_init_class();
    if (OSMetaClass::postModLoad(handle)) return "meta-init";
    auto *device = OSTypeAlloc(GaokunNvmeBlock);
    IOService *provider = IOService::getPlatform();
    if (!device || !provider || !device->init(nullptr) || !device->configure(r) || !device->attach(provider)) {
        if (device) device->release();
        return "attach";
    }
    if (!device->start(provider)) {
        device->detach(provider);
        device->release();
        return "start";
    }
    device->setName("GaokunNVMe");
    __atomic_store_n(&GkImages::provider,static_cast<IOService *>(device),__ATOMIC_RELEASE);
    __atomic_store_n(&gk_storage_verified,1u,__ATOMIC_RELEASE);
    __atomic_store_n(&status, registered, __ATOMIC_RELEASE);
    printf("[GAOKUN-NVME] registered model=\"%s\" pa=0x%x blocks=%llu(%uB) parts=%u rw=%u(p%u:%llu+%llu)\n",
           r.model, r.mapped, (unsigned long long)r.blocks, r.sector, r.partitions,
           r.writeEnable ? 1U : 0U, r.writeSlot,
           (unsigned long long)r.writeStart, (unsigned long long)r.writeBlocks);
    device->registerService(kIOServiceAsynchronous);
    const char *failure = device->serve(queue, requests, servedReadBytes, servedWriteBytes);
    printf("[GAOKUN-NVME] serve exited: %s\n", failure ? failure : "ok");
    __atomic_store_n(&status, failure ? failure : "stopped", __ATOMIC_RELEASE);
    __atomic_store_n(&gk_storage_verified,0u,__ATOMIC_RELEASE);
    __atomic_store_n(&GkImages::provider,(IOService *)nullptr,__ATOMIC_RELEASE);
    device->terminate();
    device->release();
    return failure;
}

void worker(void *mode, wait_result_t) {
    thread_set_thread_name(current_thread(), "gaokun-nvme");
    Bus bus = {}, dbi = {};
    activeBus = &bus;
    const char *result = GaokunNvme::probe(bus, report, mode ? &dbi : nullptr);
    activeBus = nullptr;
    if (report.admin && !report.identify) GaokunNvme::readRouting(bus, report);
    printf("[GAOKUN-NVME] end=%s pwr=%x clk=%x pins=%x link=%x/%x atu=%x id=%x cls=%x cmd=%x bar=%x pa=%x vs=%x cc=%x csts=%x cid=%u cqe=%x\n",
           result, report.power, report.halted, report.pins, report.link, report.debug,
           report.windows, report.id, report.classCode, report.command, report.bar,
           report.mapped, report.version, report.cc, report.csts, report.cid, report.completion);
    __atomic_store_n(&status, result, __ATOMIC_RELEASE);
}
} // namespace

#if GK3_MAIN
// Only W1 calls this, long after root mount. Re-read physical segments of
// pinned memory. No new SMMU MMIO or DMA and no address leaves this scope.
extern "C" void gaokun_wifi_inventory(char *,size_t);
extern "C" void gaokun_wifi_inventory(char *row,size_t size) {
    namespace W = GaokunWifi::Smmu;
    unsigned count=0;
    bool owner=false, matched=false, vacant=false;
    if (__atomic_load_n(&gk_storage_verified,__ATOMIC_ACQUIRE) &&
        pinned && tableMemory && dmaTrace.configured &&
        tableMemory->getLength()==sizeof(Pcie::Tables)) {
        const auto *t=static_cast<const Pcie::Tables *>(tableMemory->getBytesNoCopy());
        const unsigned n=GaokunNvme::pageCount(report);
        uint64_t pa[Pcie::kTablePages]{}, buffers[Pcie::kMaxBuffers]{};
        auto list=[](IOBufferMemoryDescriptor *mem,unsigned num,unsigned step,uint64_t *out) {
            if(mem->getLength()!=size_t(num)*step)return false;
            for(unsigned i=0;i<num;++i) {
                IOByteCount length=0;
                out[i]=mem->getPhysicalSegment(i*step,&length,kIOMemoryMapperNone);
                if(length<step)return false;
            }
            return true;
        };
        if(t && n<=Pcie::kMaxBuffers && list(tableMemory,Pcie::kTablePages,Pcie::kPage,pa) &&
           list(pinned,n,4096,buffers) && Pcie::validPages(pa,buffers,n)) {
            count=n;
            owner=t->directory[W::kNvmeL1]==(pa[1]|9ULL) &&
                  t->streams[Pcie::kSid&255][0]==(pa[2]|11ULL) &&
                  (t->context[0]>>48)==1 && t->context[1]==pa[2]+0x3000ULL &&
                  t->l1[Pcie::kIova>>30]==(pa[3]|3ULL) &&
                  t->l2[(Pcie::kIova>>21)&511]==((pa[3]+4096ULL)|3ULL);
            matched=W::matchesNvme(*t,buffers,n);
            vacant=__atomic_load_n(&t->directory[W::kWifiL1],__ATOMIC_ACQUIRE)==0;
        }
    }
    snprintf(row,size,"W1RAM pages=%u layout=%u leaves=%u vacant=%u",count,
             unsigned(owner),unsigned(matched),unsigned(vacant));
}
#endif

const GaokunNvme::Report &GaokunNvmeBlock::reportSnapshot() const {
    return report;
}

extern "C" void gaokun_nvme_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("gaokun-nvme", &mode, sizeof(mode)) || mode != 9) return;
    const char *expected = nullptr;
    if (!__atomic_compare_exchange_n(&status, &expected, pending, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;

    unsigned rw = 0;
    PE_parse_boot_argn("gaokun-nvme-rw", &rw, sizeof(rw));
    report.identify = mode >= 3;
    report.enableIo = mode >= 4;
    report.fast = mode >= 7;
    report.rwRequested = (rw == 1U);
    unsigned log = 0, smmu = 0;
    PE_parse_boot_argn("gaokun-log", &log, sizeof(log));
    PE_parse_boot_argn("gaokun-nvme-smmu", &smmu, sizeof(smmu));
    report.logRequested = log == 1 && smmu == 1 && mode == 9;
    if (report.enableIo) report.diagnose = diagnose;
    if (mode >= 5) report.serve = publish;

    thread_t thread = THREAD_NULL;
    if (kernel_thread_start(worker, mode >= 2 ? &report : nullptr, &thread) == KERN_SUCCESS)
        thread_deallocate(thread);
    else
        __atomic_store_n(&status, "thread", __ATOMIC_RELEASE);
}

extern "C" bool gaokun_data_provider(IOService *);
extern "C" bool gaokun_data_provider(IOService *s) {
    return s && s==__atomic_load_n(&GkImages::provider,__ATOMIC_ACQUIRE) &&
        report.writeEnable && report.writeSlot==9 && report.systemMask==7;
}
