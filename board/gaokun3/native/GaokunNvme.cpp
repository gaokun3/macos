// SPDX-License-Identifier: BSD-2-Clause-Patent
// GaokunNvme.cpp: Native PCIe NVMe block driver for Huawei MateBook E Go (SC8280XP).
// Boots macOS 27.3 directly from internal NVMe with read access across the disk
// and bounded writes to mutable APFS blocks and the opt-in journal-protected ESP.
#include "GaokunBootArgs.h"
#include "GaokunPowerPolicy.h"
#include "GaokunNvme.h"
#include "GaokunNvmeSmmu.h"
#include "GaokunUsb.h"
#include "GaokunUsbStoreCore.h"
#if GK3_MAIN
#include "GaokunWifiSmmu.h"
#include "GaokunWifiPaging.h"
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
#include <IOKit/IOKitKeys.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOUserClient.h>
#include <kern/clock.h>
#include <kern/task.h>
#include <kern/thread.h>
#include <libkern/c++/OSKext.h>
#include <mach/kmod.h>
#include <mach/mach_time.h>
#include <mach/vm_param.h>
#include <ptrauth.h>
#include <pexpert/pexpert.h>
#include <sys/systm.h>
#if GK3_SHARED_APFS
#include "GaokunUsbStore.h"
#endif

OSDefineMetaClassAndStructors(GaokunNvmeBlock, IOBlockStorageDevice)
extern "C" kmod_info_t g_kernel_kmod_info;
extern "C" {
uint32_t gk_storage_verified;
__attribute__((weak)) uint32_t gaokun_pm_p0_mask(void) {
    return gaokun::power_p0::kPmAllP0;
}
void gaokun_nvme_notify_pm_policy(void);
}

namespace {
GaokunUsbStoreCore::ExternalPortTable gExtUsbPortTable;
} // namespace

extern "C" bool gaokun_ext_usb_try_claim(uint32_t idx, uint32_t owner) {
    return gExtUsbPortTable.tryClaim(idx, static_cast<GaokunUsbStoreCore::ExternalPortOwner>(owner));
}

extern "C" bool gaokun_ext_usb_release(uint32_t idx, uint32_t expectedOwner) {
    return gExtUsbPortTable.release(idx, static_cast<GaokunUsbStoreCore::ExternalPortOwner>(expectedOwner));
}

extern "C" void gaokun_ext_usb_quarantine(uint32_t idx) {
    gExtUsbPortTable.quarantine(idx);
}

extern "C" uint32_t gaokun_ext_usb_owner(uint32_t idx) {
    return static_cast<uint32_t>(gExtUsbPortTable.owner(idx));
}
#if GK3_SHARED_APFS
bool GaokunNvme::sharedMutable(uint64_t base,uint64_t lba,uint64_t count) {
    if (!GkImages::gk_image_hashes) return false;
    auto hit=GkShared::next(GkImages::volumes,GkImages::gk_image_hashes,base,lba);
    return hit.first>=lba && hit.first-lba>=count;
}
#endif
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
GaokunNvmeSmart::IdentifyPages gNvmeIdentifyPages = {};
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
        GK_BOOT_ARG("gaokun-nvme-smmu", &translate, sizeof(translate));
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
        const char *result = GaokunNvme::identify(*this, r, pages, translate ? prepareSmmu : nullptr,
                                                  &gNvmeIdentifyPages);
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

const char *preparePcieTables(GaokunNvme::Report &r, bool wifiOnly) {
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
    return Pcie::start(smmu, *tables, pa, wifiOnly ? nullptr : r.dma,
                       wifiOnly ? 0U : GaokunNvme::pageCount(r), dmaTrace, wifiOnly);
}

const char *prepareSmmu(GaokunNvme::Report &r) {
    return preparePcieTables(r, false);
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
               q.pages + 14 * 1024, reinterpret_cast<Log::Record *>(q.pages + 15 * 1024), q.r.logFile};
    LogIO io{LogIO::ms() + 500};
    constexpr char title[] = "Gaokun3 " GK3_RELEASE " macOS 27.3 " GK3_OS_BUILD;
    memcpy(journal.out->text, title, sizeof title - 1);
    if (!journal.commit(io, Log::Start, sizeof title - 1)) {
        setLogState("start-error");
        return nullptr;
    }
    if (auto error = q.read(q.r.logFile + 8*(1+(next-1)%Log::records),8)) return error;
    if (memcmp(q.pages+2048,journal.out,4096) || !journal.drain(io,consoleStream)) {
        setLogState("verify-error");
        return nullptr;
    }
    lastTick = LogIO::ms();
    __atomic_store_n(&committed, journal.submitted, __ATOMIC_RELEASE);
#if GK3_SHARED_APFS
    unsigned esp=0;
    if (GK_BOOT_ARG("gaokun-esp-rw",&esp,sizeof(esp)) && esp==1 &&
        q.r.writeEnable && q.r.rwRequested && Log::layout(q.r) &&
        q.r.espBoot[48]==1 && !q.r.espBoot[49] && q.r.espBoot[50]==6 && !q.r.espBoot[51]) {
        q.r.espWritable=true;
        printf("[GAOKUN-NVME] MAC27EFI rw=1 journal=protected\n");
    }
#endif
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
    const uint64_t hudInterval = gaokun::power_p0::nvmeHudIntervalMs(
        now, __atomic_load_n(&committed, __ATOMIC_ACQUIRE), gaokun_pm_p0_mask());
    if (ok && io.live() && (lastHud == 0ULL || now - lastHud >= hudInterval)) {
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
    auto has = [](const char *hay, const char *needle) {
        for (; *hay; ++hay) {
            const char *a = hay, *b = needle;
            while (*b && *a == *b) { ++a; ++b; }
            if (!*b) return true;
        }
        return false;
    };
    unsigned verbose=0;
    const bool loud = (PE_parse_boot_argn("gaokun-verbose",&verbose,sizeof(verbose)) && verbose==1) ||
        has(text,"fault") || has(text,"error") || has(text,"fail") ||
        has(text,"mismatch") || has(text,"expired") || has(text,"unavailable") ||
        has(text,"refused") || has(text,"registered") || has(text,"publish=") ||
        has(text,"status=") || has(text,"submitted=");
    if (loud) IOLog("GK3GPU %s\n",text);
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

namespace {
GaokunNvmeSmart::SmartCache gNvmeSmartCache{};
uint32_t nvmeSmartQuiesce = 0u;

uint64_t nvmeNowUs() {
    uint64_t ns = 0ULL;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    const uint64_t us = ns / 1000ULL;
    return us ? us : 1ULL;
}

struct NvmeSmartPoller {
    GaokunNvmeSmart::PollState state{};

    void init(bool enabled) {
        state = {};
        state.enabled = enabled;
        state.nextPollUs = 0ULL;
    }

    static bool quiesced() {
        return __atomic_load_n(&nvmeSmartQuiesce, __ATOMIC_ACQUIRE) != 0u;
    }

    bool active() const {
        return state.active() && !quiesced();
    }

    bool inFlight() const {
        return state.inFlight() && !quiesced();
    }

    bool dueNow() const {
        const uint64_t intervalUs = gaokun::power_p0::nvmeSmartIntervalUs(gaokun_pm_p0_mask());
        return active() && state.due(nvmeNowUs(), intervalUs);
    }

    void sleep(IOLock *l, void *ev) const {
        if (!active()) {
            IOLockSleep(l, ev, THREAD_UNINT);
            return;
        }
        const uint64_t intervalUs = gaokun::power_p0::nvmeSmartIntervalUs(gaokun_pm_p0_mask());
        const uint32_t ms = state.sleepMs(nvmeNowUs(), intervalUs);
        if (!ms) {
            IOLockSleep(l, ev, THREAD_UNINT);
            return;
        }
        AbsoluteTime deadline = 0;
        clock_interval_to_deadline(ms, kMillisecondScale, &deadline);
        (void)IOLockSleepDeadline(l, ev, deadline, THREAD_UNINT);
    }

    void finishTerminal(GaokunNvmeSmart::ReadStatus rc, uint32_t cqe,
                        const uint8_t *raw, uint64_t doneUs) {
        const uint64_t intervalUs = gaokun::power_p0::nvmeSmartIntervalUs(gaokun_pm_p0_mask());
        const bool newlyHalted = state.noteResult(rc, doneUs, intervalUs);
        if (rc == GaokunNvmeSmart::ReadStatus::Ok && raw) {
            GaokunNvmeSmart::SmartSample sample{};
            GaokunNvmeSmart::parseSmartLog(raw, doneUs, sample);
            gNvmeSmartCache.publish(sample, raw);
            if (!state.loggedBoot) {
                state.loggedBoot = true;
                printf("[GAOKUN-NVME] smart comp=%d s1=%d s2=%d mask=0x%x spare=%u%% used=%u%% poh=%llu cycles=%llu cw=0x%x\n",
                       int(sample.compositeDeciC), int(sample.sensor1DeciC), int(sample.sensor2DeciC),
                       unsigned(sample.tempValidMask), unsigned(sample.availSpare),
                       unsigned(sample.percentUsed), (unsigned long long)sample.powerOnHours,
                       (unsigned long long)sample.powerCycles, unsigned(sample.criticalWarning));
            }
        } else if (newlyHalted) {
            gNvmeSmartCache.invalidate();
            const char *why = rc == GaokunNvmeSmart::ReadStatus::Timeout ? "timeout" :
                              rc == GaokunNvmeSmart::ReadStatus::BadCqe ? "bad-cqe" :
                              rc == GaokunNvmeSmart::ReadStatus::CommandError ? "unsupported" : "not-ready";
            printf("[GAOKUN-NVME] smart halted (%s, cqe=0x%x); block I/O unaffected\n", why, cqe);
        }
    }

    __attribute__((noinline)) void submit(GaokunNvme::Queue<Bus> &q) {
        if (!active() || state.inFlight()) return;
        const uint64_t now = nvmeNowUs();
        const uint64_t intervalUs = gaokun::power_p0::nvmeSmartIntervalUs(gaokun_pm_p0_mask());
        if (!state.due(now, intervalUs)) return;
        const auto rc = q.submitSmartLog(state.pending, now);
        if (rc != GaokunNvmeSmart::ReadStatus::Pending) {
            finishTerminal(rc, 0u, nullptr, nvmeNowUs());
        }
    }

    __attribute__((noinline)) void reap(GaokunNvme::Queue<Bus> &q) {
        if (!inFlight()) return;
        uint8_t raw[GaokunNvmeSmart::kSmartBytes]{};
        uint32_t cqe = 0u;
        const uint64_t now = nvmeNowUs();
        const auto rc = q.reapSmartLog(state.pending, now, raw, &cqe);
        if (rc == GaokunNvmeSmart::ReadStatus::Pending) return;
        finishTerminal(rc, cqe, raw, nvmeNowUs());
    }
};
} // namespace

// A marker describes the requested transition. Only firmware can confirm
// a successful reset and it never returns control to this kernel.
extern "C" void gaokun_log_transition(const char *);
#if GK3_MAIN
extern "C" void gaokun_dcvs_retire(char *,size_t);
extern "C" void gaokun_wifi_stop(void);
extern "C" bool gaokun_live_return(bool);
#endif
extern "C" void gaokun_log_transition(const char *phase) {
    char retire[96]={};
    if (!strcmp(phase,"notify-restart") || !strcmp(phase,"notify-halt") ||
        !strcmp(phase,"system-off") || !strcmp(phase,"system-reset")) {
        __atomic_store_n(&nvmeSmartQuiesce, 1u, __ATOMIC_RELEASE);
    }
#if GK3_MAIN
    if (!strcmp(phase,"notify-restart") || !strcmp(phase,"notify-halt")) {
        (void)gaokun_live_return(true);
        gaokun_wifi_stop();
        gaokun_dcvs_retire(retire,sizeof(retire));
    }
#endif
    if (!beginLog()) return;
    LogIO io{LogIO::ms()+150};
    auto *line=journal.out->text;
    snprintf(line,sizeof(journal.out->text),"GK3Power: %s\n%s",phase,retire);
    endLog(journal.commit(io,Log::Hud,static_cast<unsigned>(strlen(line))));
}

namespace {

GaokunNvme::Report report = {};
unsigned publishedEspSlot = 0;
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

bool internalPublished = false;
bool externalPublished = false;
bool storageDecided = false;
IOLock *gNvmeWakeLock = nullptr;
GaokunNvmeBlock *gNvmeWakeBlock = nullptr;

// Let storage finish choosing a port before the native host claims either.
// Release as soon as a root is committed, not after its blocking serve loop.
void storageReady() {
    __atomic_store_n(&storageDecided, true, __ATOMIC_RELEASE);
}

template <typename QueueT, typename SmartPoller = GaokunNvmeBlock::NoopSmartPoller>
const char *publishVerifiedBlockDevice(QueueT &queue, GaokunNvme::Report &r,
                                       const char *deviceName, bool isInternalNvme,
                                       SmartPoller *smart = nullptr,
                                       bool smartEnabled = false) {
    if (!GkImages::setup()) return "auth-memory";
    (void)OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return "meta-load";
    gaokun_nvme_init_class();
    if (OSMetaClass::postModLoad(handle)) return "meta-init";
    auto *device = OSTypeAlloc(GaokunNvmeBlock);
    IOService *provider = IOService::getPlatform();
    if (!device || !provider || !device->init(nullptr) ||
        !device->configure(r, isInternalNvme, smartEnabled) || !device->attach(provider)) {
        if (device) device->release();
        return "attach";
    }
    if (!device->start(provider)) {
        device->detach(provider);
        device->release();
        return "start";
    }
    device->setName(deviceName);
    if (isInternalNvme) __atomic_store_n(&internalPublished, true, __ATOMIC_RELEASE);
    else __atomic_store_n(&externalPublished, true, __ATOMIC_RELEASE);
    __atomic_store_n(&GkImages::provider, static_cast<IOService *>(device), __ATOMIC_RELEASE);
    if (r.espSlot != 0U) __atomic_store_n(&publishedEspSlot, r.espSlot, __ATOMIC_RELEASE);
    __atomic_store_n(&gk_storage_verified, 1u, __ATOMIC_RELEASE);
    __atomic_store_n(&status, registered, __ATOMIC_RELEASE);
    const char *logTag = isInternalNvme ? "GAOKUN-NVME" : "GAOKUN-USB-STORE";
    printf("[%s] registered model=\"%s\" pa=0x%x blocks=%llu(%uB) parts=%u rw=%u(p%u:%llu+%llu)\n",
           logTag, r.model, r.mapped, (unsigned long long)r.blocks, r.sector, r.partitions,
           r.writeEnable ? 1U : 0U, r.writeSlot,
           (unsigned long long)r.writeStart, (unsigned long long)r.writeBlocks);
    storageReady();
    device->registerService(kIOServiceAsynchronous);
    if (isInternalNvme) {
        IOLock *lk = __atomic_load_n(&gNvmeWakeLock, __ATOMIC_ACQUIRE);
        if (!lk) {
            lk = IOLockAlloc();
            if (lk) __atomic_store_n(&gNvmeWakeLock, lk, __ATOMIC_RELEASE);
        }
        if (lk) {
            IOLockLock(lk);
            gNvmeWakeBlock = device;
            IOLockUnlock(lk);
        }
    }
    const char *failure = device->serve(queue, requests, servedReadBytes, servedWriteBytes, smart);
    if (isInternalNvme) {
        if (IOLock *lk = __atomic_load_n(&gNvmeWakeLock, __ATOMIC_ACQUIRE)) {
            IOLockLock(lk);
            gNvmeWakeBlock = nullptr;
            IOLockUnlock(lk);
        }
    }
    printf("[%s] serve exited: %s\n", logTag, failure ? failure : "ok");
    __atomic_store_n(&status, failure ? failure : "stopped", __ATOMIC_RELEASE);
    __atomic_store_n(&publishedEspSlot, 0U, __ATOMIC_RELEASE);
    __atomic_store_n(&gk_storage_verified, 0u, __ATOMIC_RELEASE);
    __atomic_store_n(&GkImages::provider, (IOService *)nullptr, __ATOMIC_RELEASE);
    device->terminate();
    device->release();
    return failure;
}

const char *publish(GaokunNvme::Report &r, uint32_t *pages) {
    GaokunNvme::Queue<Bus> queue{*activeBus, r, pages};
    if (auto error=startLog(queue)) return error;
    unsigned smartArg = 1u;
    (void)PE_parse_boot_argn("gaokun-nvme-smart", &smartArg, sizeof(smartArg));
    __atomic_store_n(&nvmeSmartQuiesce, 0u, __ATOMIC_RELEASE);
    NvmeSmartPoller smart{};
    smart.init(smartArg != 0u);
    struct Lifetime {
        ~Lifetime() {
            __atomic_store_n(&nvmeSmartQuiesce, 1u, __ATOMIC_RELEASE);
            __atomic_store_n(&gNvmeIdentifyPages.ready, 0u, __ATOMIC_RELEASE);
            gNvmeSmartCache.invalidate();
            __atomic_store_n(&publishedEspSlot, 0U, __ATOMIC_RELEASE);
            __atomic_store_n(&logging, 0, __ATOMIC_RELEASE);
            while (__atomic_test_and_set(&recording, __ATOMIC_ACQUIRE)) IOSleep(1);
            __atomic_clear(&recording, __ATOMIC_RELEASE);
        }
    } lifetime;
    return publishVerifiedBlockDevice(queue, r, "GaokunNVMe", true, &smart, smartArg != 0u);
}

} // namespace

// Read-only NVMeSMARTLib.plugin UserClient (type=0xc). Strictly serves cached
// O(1) seqlock SMART data (35 s staleness -> kIOReturnOffline) and immutable
// boot-captured Identify Controller/Namespace pages; zero MMIO, zero Admin SQ
// commands, zero mutating/vendor selectors.
class GaokunNvmeSmartUserClient : public IOUserClient {
    OSDeclareDefaultStructors(GaokunNvmeSmartUserClient)
    task_t fTask = TASK_NULL;
    uint32_t fAttached = 0u;

    __attribute__((noinline)) IOReturn writeUserBuffer(uint64_t userVA,
                                                       const void *src,
                                                       uint32_t len) {
        return GaokunNvmeSmart::writeUserDescriptor(
            userVA, src, len,
            fTask, current_task(), kernel_task,
            static_cast<uint32_t>(kIODirectionIn),
            kIOReturnSuccess, kIOReturnNotPermitted, kIOReturnBadArgument,
            kIOReturnNoMemory, kIOReturnVMError,
            [](uint64_t va, uint32_t n, uint32_t dir, task_t task) {
                return IOMemoryDescriptor::withAddressRange(
                    static_cast<mach_vm_address_t>(va),
                    static_cast<mach_vm_size_t>(n),
                    static_cast<IOOptionBits>(dir), task);
            });
    }

    __attribute__((noinline)) IOReturn copySmartRawToUser(uint64_t userVA, uint32_t len) {
        uint8_t raw[GaokunNvmeSmart::kSmartBytes]{};
        const uint64_t staleUs = gaokun::power_p0::nvmeSmartStaleUs(gaokun_pm_p0_mask());
        if (!gNvmeSmartCache.readFreshRaw(nvmeNowUs(), raw, nullptr, staleUs))
            return kIOReturnOffline;
        return writeUserBuffer(userVA, raw, len);
    }

public:
    bool initWithTask(task_t owningTask, void *securityID, UInt32 type,
                      OSDictionary *properties) override {
        if (!owningTask || owningTask == kernel_task ||
            type != GaokunNvmeSmart::kSmartUserClientType) {
            return false;
        }
        if (!IOUserClient::initWithTask(owningTask, securityID, type, properties))
            return false;
        fTask = owningTask;
        __atomic_store_n(&fAttached, 0u, __ATOMIC_RELEASE);
        return true;
    }

    bool start(IOService *provider) override {
        auto *blk = OSDynamicCast(GaokunNvmeBlock, provider);
        if (!blk || !blk->isSmartExposed()) return false;
        if (!IOUserClient::start(provider)) return false;
        setProperty(kIOUserClientDefaultLockingKey, kOSBooleanTrue);
        __atomic_store_n(&fAttached, 1u, __ATOMIC_RELEASE);
        return true;
    }

    IOReturn clientClose() override {
        __atomic_store_n(&fAttached, 0u, __ATOMIC_RELEASE);
        if (!isInactive()) terminate();
        return kIOReturnSuccess;
    }

    bool willTerminate(IOService *provider, IOOptionBits options) override {
        __atomic_store_n(&fAttached, 0u, __ATOMIC_RELEASE);
        return IOUserClient::willTerminate(provider, options);
    }

    void stop(IOService *provider) override {
        __atomic_store_n(&fAttached, 0u, __ATOMIC_RELEASE);
        IOUserClient::stop(provider);
    }

    IOReturn externalMethod(uint32_t selector, IOExternalMethodArguments *args,
                            IOExternalMethodDispatch *, OSObject *, void *) override {
        using namespace GaokunNvmeSmart;
        if (!args) return kIOReturnBadArgument;
        if (isInactive() || !__atomic_load_n(&fAttached, __ATOMIC_ACQUIRE))
            return kIOReturnNotAttached;
        if (!fTask || fTask == kernel_task || current_task() != fTask)
            return kIOReturnNotPermitted;
        if (!__atomic_load_n(&internalPublished, __ATOMIC_ACQUIRE) ||
            NvmeSmartPoller::quiesced()) {
            return kIOReturnOffline;
        }
        const bool idReady = __atomic_load_n(&gNvmeIdentifyPages.ready, __ATOMIC_ACQUIRE) != 0u;
        const bool hasOol = (args->structureInputDescriptor != nullptr) ||
                            (args->structureOutputDescriptor != nullptr);
        if (selector == kSelGetIdentifyData && !idReady) {
            // Still validate basic struct shape before reporting offline.
            if (hasOol || args->structureOutputSize != 0u || args->scalarInputCount != 0u ||
                args->scalarOutputCount != 0u || !args->structureInput ||
                args->structureInputSize != 12u) {
                return kIOReturnBadArgument;
            }
            uint64_t userVA = 0ULL;
            memcpy(&userVA, args->structureInput, 8u);
            if (!validUserRange(userVA, kIdentifyBytes)) return kIOReturnBadArgument;
            return kIOReturnOffline;
        }
        const UcPlan plan = planSmartUserClientCall(
            selector,
            args->scalarInput, args->scalarInputCount,
            args->structureInput, args->structureInputSize,
            args->scalarOutputCount, args->structureOutputSize,
            hasOol,
            idReady ? gNvmeIdentifyPages.nsid : 0u);
        switch (plan.action) {
            case UcAction::RejectUnsupported:
                return kIOReturnUnsupported;
            case UcAction::RejectBadArg:
                return kIOReturnBadArgument;
            case UcAction::CopySmartRaw:
                return copySmartRawToUser(plan.userVA, plan.copyBytes);
            case UcAction::CopyIdentifyCtrl:
                if (!idReady) return kIOReturnOffline;
                return writeUserBuffer(plan.userVA, gNvmeIdentifyPages.controller, kIdentifyBytes);
            case UcAction::CopyIdentifyNs:
                if (!idReady) return kIOReturnOffline;
                return writeUserBuffer(plan.userVA, gNvmeIdentifyPages.ns, kIdentifyBytes);
            case UcAction::ReturnCriticalWarning: {
                if (!args->scalarOutput) return kIOReturnBadArgument;
                SmartSample s{};
                const uint64_t staleUs = gaokun::power_p0::nvmeSmartStaleUs(gaokun_pm_p0_mask());
                if (!gNvmeSmartCache.readFresh(nvmeNowUs(), s, staleUs))
                    return kIOReturnOffline;
                args->scalarOutput[0] = (s.criticalWarning != 0u) ? 1ULL : 0ULL;
                args->scalarOutputCount = 1u;
                return kIOReturnSuccess;
            }
        }
        return kIOReturnUnsupported;
    }
};

OSDefineMetaClassAndStructors(GaokunNvmeSmartUserClient, IOUserClient)

IOReturn GaokunNvmeBlock::openSmartUserClient(GaokunNvmeBlock *provider,
                                              task_t owningTask, void *securityID,
                                              UInt32 type, OSDictionary *properties,
                                              IOUserClient **handler) {
    if (!handler) return kIOReturnBadArgument;
    *handler = nullptr;
    if (!provider || !provider->isSmartExposed() ||
        type != GaokunNvmeSmart::kSmartUserClientType) {
        return kIOReturnUnsupported;
    }
    if (!owningTask || owningTask == kernel_task)
        return kIOReturnNotPermitted;
    auto *uc = OSTypeAlloc(GaokunNvmeSmartUserClient);
    if (!uc) return kIOReturnNoMemory;
    if (!uc->initWithTask(owningTask, securityID, type, properties)) {
        uc->release();
        return kIOReturnBadArgument;
    }
    if (!uc->attach(provider)) {
        uc->release();
        return kIOReturnError;
    }
    if (!uc->start(provider)) {
        uc->detach(provider);
        uc->release();
        return kIOReturnError;
    }
    *handler = uc;
    return kIOReturnSuccess;
}

namespace {

#if GK3_SHARED_APFS
const char *serveUsbSharedStore() {
    report.logRequested = false;
    namespace U = GaokunUsbStore;
    namespace C = GaokunUsbStoreCore;
    constexpr size_t kQueuePagesBytes = size_t(U::kUsbQueuePages) * 4096U;
    auto *engine = static_cast<U::Engine *>(IOMalloc(sizeof(U::Engine)));
    auto *cfgHeap = static_cast<uint8_t *>(IOMalloc(4096U));
    auto *pages = static_cast<uint32_t *>(IOMalloc(kQueuePagesBytes));
    auto *probeReport = static_cast<GaokunNvme::Report *>(IOMalloc(sizeof(GaokunNvme::Report)));
    struct HeapGuard {
        U::Engine *eng;
        uint8_t *cfg;
        uint32_t *pgs;
        GaokunNvme::Report *rep;
        ~HeapGuard() {
            if (rep) IOFree(rep, sizeof(GaokunNvme::Report));
            if (pgs) IOFree(pgs, kQueuePagesBytes);
            if (cfg) IOFree(cfg, 4096U);
            if (eng) IOFree(eng, sizeof(U::Engine));
        }
    } heapGuard{engine, cfgHeap, pages, probeReport};
    if (!engine || !cfgHeap || !pages || !probeReport) return "usb-oom";
    const char *lastFail = "usb-no-store";

    for (uint32_t idx = 0; idx < C::kNumExternalPorts; ++idx) {
        const auto &spec = U::kExternalPorts[idx];
        if (!gaokun_ext_usb_try_claim(idx, kGaokunExtUsbStore)) {
            printf("[GAOKUN-USB-STORE] port %s skipped (owner=%u)\n",
                   spec.name, gaokun_ext_usb_owner(idx));
            continue;
        }
        if (!U::ensureGccUsbClocked(spec)) {
            printf("[GAOKUN-USB-STORE] port %s GCC not clocked\n", spec.name);
            (void)gaokun_ext_usb_release(idx, kGaokunExtUsbStore);
            continue;
        }
        IODeviceMemory *mmioMem = IODeviceMemory::withRange(spec.base, U::kDwc3MapBytes);
        IOMemoryMap *mmioMap = mmioMem ? mmioMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mmioMem) mmioMem->release();
        if (!mmioMap || !mmioMap->getVirtualAddress()) {
            if (mmioMap) mmioMap->release();
            (void)gaokun_ext_usb_release(idx, kGaokunExtUsbStore);
            continue;
        }
        const uintptr_t mmioVa = mmioMap->getVirtualAddress();

        // Confirm xHCI is halted and reset before allocating or re-routing SMMU state.
        if (!U::xhciQuiesceBeforeSmmuSwitch(mmioVa)) {
            printf("[GAOKUN-USB-STORE] port %s pre-SMMU quiesce failed; quarantining port\n", spec.name);
            mmioMap->release();
            gaokun_ext_usb_quarantine(idx);
            lastFail = "usb-quiesce-fail";
            continue;
        }

        auto *dmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
            kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
            C::kDmaArenaBytes, 0x00000000FFFFF000ULL);
        if (!dmaMem) {
            dmaMem = IOBufferMemoryDescriptor::inTaskWithPhysicalMask(
                kernel_task, IOOptionBits(kIODirectionInOut) | kIOMemoryPhysicallyContiguous,
                C::kDmaArenaBytes, 0x0000000FFFFFF000ULL);
        }
        if (!dmaMem || dmaMem->prepare() != kIOReturnSuccess) {
            if (dmaMem) dmaMem->release();
            mmioMap->release();
            (void)gaokun_ext_usb_release(idx, kGaokunExtUsbStore);
            lastFail = "usb-dma-alloc";
            continue;
        }
        IOByteCount segLen = 0;
        const uint64_t dmaPhys = dmaMem->getPhysicalSegment(0, &segLen, kIOMemoryMapperNone);
        uint8_t *dmaVirt = static_cast<uint8_t *>(dmaMem->getBytesNoCopy());
        if (!dmaPhys || segLen < C::kDmaArenaBytes || !dmaVirt) {
            dmaMem->complete();
            dmaMem->release();
            mmioMap->release();
            (void)gaokun_ext_usb_release(idx, kGaokunExtUsbStore);
            lastFail = "usb-dma-seg";
            continue;
        }
        // dmaMem is cacheable kernel RAM; always perform explicit cache maintenance.
        U::setUsbArenaCacheable(true);
        bzero(dmaVirt, C::kDmaArenaBytes);
        U::dmaCleanRange(dmaVirt, C::kDmaArenaBytes);

        bool smmuQuarantine = false;
        U::SmmuGrant grant = {};
        if (!U::ensureAppsSmmuUsbUnlocked(
                spec, dmaPhys, C::kDmaArenaBytes, grant, smmuQuarantine)) {
            printf("[GAOKUN-USB-STORE] port %s SMMU bank/table setup failed (quarantine=%u)\n",
                   spec.name, unsigned(smmuQuarantine));
            U::setUsbArenaCacheable(false);
            if (!smmuQuarantine) {
                dmaMem->complete();
                dmaMem->release();
            }
            mmioMap->release();
            if (smmuQuarantine) {
                gaokun_ext_usb_quarantine(idx);
            } else {
                (void)gaokun_ext_usb_release(idx, kGaokunExtUsbStore);
            }
            lastFail = "usb-smmu-fail";
            continue;
        }

        bool mscActive = false;
        auto releasePort = [&]() {
            if (mscActive) U::xhciStop(&engine->xhci);
            const bool quiesced = U::xhciQuiesceBeforeSmmuSwitch(mmioVa);
            bool smmuReleased = false;
            if (C::shouldReleaseSmmu(quiesced, grant.active)) {
                smmuReleased = U::releaseAppsSmmuUsb(grant);
            }
            const auto action = C::evaluateTeardown(quiesced, grant.active, smmuReleased);
            U::setUsbArenaCacheable(false);
            if (action.freeDma) {
                dmaMem->complete();
                dmaMem->release();
            }
            if (action.freePageTables && grant.ptMem) {
                grant.ptMem->complete();
                grant.ptMem->release();
                grant.ptMem = nullptr;
            }
            if (!action.freeDma || !action.freePageTables) {
                // Keep DMA arena and SMMU page tables pinned so an unhalted
                // controller cannot DMA into pages reclaimed by XNU.
                printf("[GAOKUN-USB-STORE] port %s unsafe teardown (quiesced=%u smmu=%u); quarantining port & pinning DMA\n",
                       spec.name, unsigned(quiesced), unsigned(smmuReleased));
            }
            mmioMap->release();
            if (action.quarantinePort) {
                gaokun_ext_usb_quarantine(idx);
            } else if (action.releasePort) {
                (void)gaokun_ext_usb_release(idx, kGaokunExtUsbStore);
            }
        };

        const bool started = U::mscStart(engine, mmioVa, dmaVirt, dmaPhys, C::kDmaArenaBytes, cfgHeap);
        U::reportProbe(*engine, grant, spec);
        if (!started) {
            releasePort();
            if (engine->xhci.rootPort || !strcmp(lastFail, "usb-no-store"))
                lastFail = engine->xhci.stage ? engine->xhci.stage : "usb-no-msc";
            continue;
        }
        mscActive = true;
        if (!U::tryAttachExfatSharedFile(engine, *probeReport, pages)) {
            printf("[GAOKUN-USB-STORE] port %s USB disk has no matching /Shared.raw\n", spec.name);
            releasePort();
            lastFail = "usb-no-shared-raw";
            continue;
        }

        bzero(probeReport, sizeof(*probeReport));
        probeReport->mapped = spec.base;
        probeReport->sector = 512U;
        probeReport->blocks = engine->vgptTotalBlocks;
        probeReport->enableIo = report.enableIo;
        probeReport->fast = report.fast;
        probeReport->rwRequested = report.rwRequested;
        snprintf(probeReport->model, sizeof(probeReport->model), "Gaokun3 USB ExFAT (%s)", spec.name);

        bzero(pages, kQueuePagesBytes);
        U::Queue probeQ{*engine, *probeReport, pages};
        const char *gptRes = GaokunNvme::probeGptQueue(probeQ, *probeReport, pages, false);
        if (!gptRes || strcmp(gptRes, "gpt-ok") != 0 ||
            !probeReport->protective || !probeReport->writeEnable || probeReport->writeSlot != 1U ||
            probeReport->systemMask != 7U || probeReport->writeStart != U::kVgptDataLba ||
            probeReport->writeBlocks != GaokunNvme::kSharedImageSectors) {
            printf("[GAOKUN-USB-STORE] port %s /Shared.raw rejected by GPT/NXSB check: %s\n",
                   spec.name, gptRes ? gptRes : "null");
            releasePort();
            lastFail = gptRes && strcmp(gptRes, "gpt-ok") ? gptRes : "usb-layout";
            continue;
        }
        if (!U::mscSync(engine)) {
            printf("[GAOKUN-USB-STORE] port %s cache sync failed before publication\n",spec.name);
            releasePort();
            lastFail = "usb-flush-fail";
            continue;
        }

        // Promote verified virtual-disk report into global report so
        // GaokunNvmeBlock::reportSnapshot() and gaokun_data_provider() enforce
        // the exact verified write bounds and UUID authentication.
        report = *probeReport;
        report.espSlot = engine->vgptHasEsp ? 2U : 0U;
        report.espWritable = false;

        printf("[GAOKUN-USB-STORE] verified /Shared.raw on %s (extents=%u vdisk=%llu raw=%llu esp=%u)\n",
               spec.name, engine->fileExtentCount,
               (unsigned long long)engine->vgptTotalBlocks,
               (unsigned long long)GaokunNvme::kSharedImageSectors,
               report.espSlot);
        U::Queue liveQ{*engine, report, pages};
        const char *serveFail = publishVerifiedBlockDevice(liveQ, report, "GaokunUsbSharedStore", false);
        releasePort();
        return serveFail;
    }

    return lastFail;
}
#endif

void worker(void *mode, wait_result_t) {
    thread_set_thread_name(current_thread(), "gaokun-nvme");
    struct End { ~End() { storageReady(); } } end;
    unsigned usbMode = 0;
    (void)PE_parse_boot_argn("gaokun-usb-store", &usbMode, sizeof(usbMode));
    const bool writable = GK3_SHARED_APFS && mode && report.enableIo && report.rwRequested && report.serve;
    namespace C = GaokunUsbStoreCore;
    const auto path = C::rootPath(usbMode, writable);
    if (path == C::RootPath::Reject) {
        __atomic_store_n(&status, "usb-invalid-mode", __ATOMIC_RELEASE);
        return;
    }
#if GK3_SHARED_APFS
    if (path == C::RootPath::UsbOnly) {
        printf("[GAOKUN-USB-STORE] USB-only root, skipping internal NVMe\n");
        const char *res = serveUsbSharedStore();
        printf("[GAOKUN-USB-STORE] USB-only end=%s\n",res ? res : "stopped");
        __atomic_store_n(&status, res ? res : "usb-stopped", __ATOMIC_RELEASE);
        return;
    }
#endif
    Bus bus = {}, dbi = {};
    activeBus = &bus;
    const char *result = GaokunNvme::probe(bus, report, mode ? &dbi : nullptr);
    activeBus = nullptr;
    if (report.admin && !report.identify) GaokunNvme::readRouting(bus, report);
    printf("[GAOKUN-NVME] end=%s pwr=%x clk=%x pins=%x link=%x/%x atu=%x id=%x cls=%x cmd=%x bar=%x pa=%x vs=%x cc=%x csts=%x cid=%u cqe=%x\n",
           result, report.power, report.halted, report.pins, report.link, report.debug,
           report.windows, report.id, report.classCode, report.command, report.bar,
           report.mapped, report.version, report.cc, report.csts, report.cid, report.completion);
#if GK3_SHARED_APFS
    if (C::shouldAttemptUsbFallback(usbMode, writable,
            __atomic_load_n(&internalPublished, __ATOMIC_ACQUIRE), result)) {
        printf("[GAOKUN-NVME] internal stage=%s with gaokun-usb-store=1; trying external USB-C /Shared.raw\n",
               result ? result : "none");
        const char *usbRes = serveUsbSharedStore();
        if (usbRes) result = usbRes;
    }
#endif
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

namespace {
// Dedicated PCIe SMMUv3 (0x14f80000) adapter for live Wi-Fi SID 0x60100 attach/detach.
// Hardware-enforced write guard: can ONLY write CMDQ_PROD (0x98). Never touches
// CR0, CR1, CR2, GBPA, STRTAB_BASE, CMDQ_BASE, EVENTQ_BASE, or apps_smmu.
struct WifiSmmuBus {
    IOMemoryMap *window = nullptr;
    bool quiescent = false;
    ~WifiSmmuBus() { if (window) window->release(); }
    bool map() {
        IODeviceMemory *mem = IODeviceMemory::withRange(Pcie::kBase, Pcie::kMapBytes);
        window = mem ? mem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
        if (mem) mem->release();
        return window && window->getVirtualAddress() &&
               window->getPhysicalAddress() == Pcie::kBase &&
               window->getLength() == Pcie::kMapBytes &&
               (window->getMapOptions() & kIOMapCacheMask) == kIOMapInhibitCache;
    }
    bool exclusiveAndStopped() const { return quiescent; }
    void acquire() const { __asm__ volatile("dmb oshld" ::: "memory"); }
    uint32_t read(unsigned offset) const {
        if (!window || (offset & 3U) || offset + 4U > Pcie::kMapBytes) return UINT32_MAX;
        const auto v = reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset / 4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    uint64_t read64(unsigned offset) const {
        if (!window || (offset & 7U) || offset + 8U > Pcie::kMapBytes) return UINT64_MAX;
        const auto v = reinterpret_cast<volatile const uint64_t *>(window->getVirtualAddress())[offset / 8U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void write(unsigned offset, uint32_t value) {
        if (!window || offset != Pcie::kCmdProd) return;
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset / 4U] = value;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void cleanRange(const void *ptr, size_t bytes) const {
        if (!ptr || !bytes) return;
        uintptr_t start = reinterpret_cast<uintptr_t>(ptr) & ~uintptr_t(63U);
        const uintptr_t end = (reinterpret_cast<uintptr_t>(ptr) + bytes + 63U) & ~uintptr_t(63U);
        for (uintptr_t va = start; va < end; va += 64U)
            __asm__ volatile("dc civac, %0" :: "r"(va) : "memory");
        __asm__ volatile("dsb sy" ::: "memory");
    }
    void spin() const { IODelay(2); }
};

uint8_t wifiSmmuLock = 0;
} // namespace

// W2-Live self-test (gaokun-wifi=3): live-attach Wi-Fi SID 0x60100 (ASID 2,
// IOVA 0xA0000000) to NVMe's running PCIe SMMUv3 with 4 isolated 4 KiB pages,
// verify CMD_CFGI_STE + CMD_TLBI_NH_ASID + CMD_SYNC with zero GERROR/EVENTQ
// faults, then cleanly live-detach. Retains pages permanently if uncertain.
extern "C" void gaokun_wifi_smmu_selftest(bool epQuiescent, char *row, size_t size);
extern "C" void gaokun_wifi_smmu_selftest(bool epQuiescent, char *row, size_t size) {
    namespace W = GaokunWifi::Smmu;
    if (!row || !size) return;
    row[0] = '\0';
    if (!epQuiescent) {
        snprintf(row, size, "W2SMMU end=ep-active");
        return;
    }
    if (__atomic_test_and_set(&wifiSmmuLock, __ATOMIC_ACQ_REL)) {
        snprintf(row, size, "W2SMMU end=locked");
        return;
    }
    struct Guard {
        ~Guard() { __atomic_clear(&wifiSmmuLock, __ATOMIC_RELEASE); }
    } guard;

    if (!__atomic_load_n(&gk_storage_verified, __ATOMIC_ACQUIRE) ||
        !pinned || !tableMemory || !dmaTrace.configured ||
        tableMemory->getLength() != sizeof(Pcie::Tables)) {
        snprintf(row, size, "W2SMMU end=nvme-not-ready");
        return;
    }

    auto *nvmeTables = static_cast<Pcie::Tables *>(tableMemory->getBytesNoCopy());
    const unsigned nvmeCount = GaokunNvme::pageCount(report);
    uint64_t nvmePa[Pcie::kTablePages]{}, nvmeBufs[Pcie::kMaxBuffers]{};
    auto getSegments = [](IOBufferMemoryDescriptor *mem, unsigned num, unsigned step, uint64_t *out) {
        if (!mem || mem->getLength() != size_t(num) * step) return false;
        for (unsigned i = 0; i < num; ++i) {
            IOByteCount len = 0;
            out[i] = mem->getPhysicalSegment(i * step, &len, kIOMemoryMapperNone);
            if (len < step) return false;
        }
        return true;
    };
    if (!nvmeTables || nvmeCount > Pcie::kMaxBuffers ||
        !getSegments(tableMemory, Pcie::kTablePages, Pcie::kPage, nvmePa) ||
        !getSegments(pinned, nvmeCount, 4096U, nvmeBufs)) {
        snprintf(row, size, "W2SMMU end=nvme-segs");
        return;
    }

    constexpr unsigned kTestPages = 4U;
    const IOOptionBits opts = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone;
    auto *wifiTableMem = IOBufferMemoryDescriptor::withOptions(opts, sizeof(W::WifiTables), Pcie::kPage);
    auto *wifiDmaMem = IOBufferMemoryDescriptor::withOptions(opts, kTestPages * 4096U, Pcie::kPage);
    if (!wifiTableMem || !wifiDmaMem ||
        wifiTableMem->prepare() != kIOReturnSuccess ||
        wifiDmaMem->prepare() != kIOReturnSuccess) {
        if (wifiDmaMem) { wifiDmaMem->complete(); wifiDmaMem->release(); }
        if (wifiTableMem) { wifiTableMem->complete(); wifiTableMem->release(); }
        snprintf(row, size, "W2SMMU end=alloc");
        return;
    }

    auto *wifiTables = static_cast<W::WifiTables *>(wifiTableMem->getBytesNoCopy());
    uint64_t wifiPa[W::kTablePages]{}, dmaPa[kTestPages]{};
    if (!wifiTables ||
        !getSegments(wifiTableMem, W::kTablePages, Pcie::kPage, wifiPa) ||
        !getSegments(wifiDmaMem, kTestPages, 4096U, dmaPa)) {
        wifiDmaMem->complete(); wifiDmaMem->release();
        wifiTableMem->complete(); wifiTableMem->release();
        snprintf(row, size, "W2SMMU end=wifi-segs");
        return;
    }
    bzero(wifiDmaMem->getBytesNoCopy(), kTestPages * 4096U);

    W::Buffer bufs[kTestPages]{};
    uint64_t iovas[kTestPages]{};
    for (unsigned i = 0; i < kTestPages; ++i) {
        bufs[i] = { dmaPa[i], (i == 0U) };
    }

    WifiSmmuBus bus;
    if (!bus.map()) {
        wifiDmaMem->complete(); wifiDmaMem->release();
        wifiTableMem->complete(); wifiTableMem->release();
        snprintf(row, size, "W2SMMU end=map");
        return;
    }
    bus.quiescent = true;

    const uint32_t evtBefore = bus.read(Pcie::kEvtProd) & 127U;
    W::State st{};
    const char *attErr = W::attachWifi(bus, *nvmeTables, nvmePa, nvmeBufs, nvmeCount,
                                       *wifiTables, wifiPa, bufs, kTestPages, iovas, st);
    const uint32_t attBefore = st.prodBefore, attAfter = st.prodAfter, attCons = st.consAfter;
    if (attErr) {
        snprintf(row, size, "W2SMMU end=%s stg=att p=%x->%x c=%x err=%x unc=%u",
                 attErr, attBefore, attAfter, attCons, st.errors, unsigned(st.uncertain));
        if (!st.uncertain && !st.attached) {
            wifiDmaMem->complete(); wifiDmaMem->release();
            wifiTableMem->complete(); wifiTableMem->release();
        }
        return;
    }

    const char *detErr = W::detachWifi(bus, *nvmeTables, *wifiTables, st);
    const uint32_t evtAfter = bus.read(Pcie::kEvtProd) & 127U;
    if (detErr) {
        snprintf(row, size, "W2SMMU end=%s stg=det p=%x->%x c=%x err=%x unc=%u",
                 detErr, st.prodBefore, st.prodAfter, st.consAfter, st.errors, unsigned(st.uncertain));
        if (!st.uncertain && !st.attached) {
            wifiDmaMem->complete(); wifiDmaMem->release();
            wifiTableMem->complete(); wifiTableMem->release();
        }
        return;
    }

    // Cleanly detached and verified quiescent -> safe to release test pages.
    wifiDmaMem->complete(); wifiDmaMem->release();
    wifiTableMem->complete(); wifiTableMem->release();
    snprintf(row, size, "W2SMMU end=ok pages=%u att=%x->%x det=%x->%x err=%x evt=%u->%u",
             kTestPages, attBefore, attAfter, st.prodBefore, st.prodAfter,
             st.errors, evtBefore, evtAfter);
}

namespace {
IOBufferMemoryDescriptor *wifiLiveTableMem = nullptr;
} // namespace

// W3 live attach (gaokun-wifi=4): maps `pageCount` 4 KiB physical pages
// at IOVA 0xA0000000 for Wi-Fi SID 0x60100 (ASID 2). Once attached (or uncertain),
// WifiTables stays pinned permanently so live WCN6855 DMA never hits freed page tables.
extern "C" const char *gaokun_wifi_smmu_attach_raw(bool epQuiescent,
                                                   const uint64_t *dmaPa,
                                                   const uint8_t *roFlags,
                                                   unsigned pageCount,
                                                   uint64_t *outIovaBase,
                                                   uint32_t *outEvtBefore,
                                                   bool *outPinned,
                                                   char *errBuf,
                                                   size_t errSize);
extern "C" const char *gaokun_wifi_smmu_attach_raw(bool epQuiescent,
                                                   const uint64_t *dmaPa,
                                                   const uint8_t *roFlags,
                                                   unsigned pageCount,
                                                   uint64_t *outIovaBase,
                                                   uint32_t *outEvtBefore,
                                                   bool *outPinned,
                                                   char *errBuf,
                                                   size_t errSize) {
    namespace W = GaokunWifi::Smmu;
    if (outPinned) *outPinned = false;
    if (outIovaBase) *outIovaBase = 0ULL;
    if (outEvtBefore) *outEvtBefore = 0U;
    if (errBuf && errSize) errBuf[0] = '\0';
    if (!epQuiescent) return "ep-active";
    const bool extended=W::extendedCount(pageCount);
    unsigned wifiMode=0;
    const bool ath=pageCount==W::kAthPages && roFlags &&
        PE_parse_boot_argn("gaokun-wifi",&wifiMode,sizeof(wifiMode)) && wifiMode==5U;
    const unsigned tablePages=ath ? W::kAthTablePages : extended ? W::kQmiTablePages : W::kTablePages;
    if (!dmaPa || pageCount == 0U || (!ath && !extended && pageCount > W::kMaxBuffers)) return "bad-pages";
    if (__atomic_test_and_set(&wifiSmmuLock, __ATOMIC_ACQ_REL)) return "locked";
    struct Guard {
        ~Guard() { __atomic_clear(&wifiSmmuLock, __ATOMIC_RELEASE); }
    } guard;

    if (wifiLiveTableMem) return "already-attached";
    if (!__atomic_load_n(&gk_storage_verified, __ATOMIC_ACQUIRE)) return "root-not-ready";
    // Launch the shared command queues only once, after USB verification
    // and radio quiescence. No NVMe controller registers, STE or buffers.
    const bool wifiOnly = __atomic_load_n(&externalPublished, __ATOMIC_ACQUIRE) && !pinned;
    if (wifiOnly && !tableMemory) {
        if (auto err = preparePcieTables(report, true)) return err;
    }
    if ((!pinned && !wifiOnly) || !tableMemory || !dmaTrace.configured ||
        tableMemory->getLength() != sizeof(Pcie::Tables)) {
        return "nvme-not-ready";
    }

    auto *nvmeTables = static_cast<Pcie::Tables *>(tableMemory->getBytesNoCopy());
    const unsigned nvmeCount = wifiOnly ? 0U : GaokunNvme::pageCount(report);
    uint64_t nvmePa[Pcie::kTablePages]{}, nvmeBufs[Pcie::kMaxBuffers]{};
    auto getSegments = [](IOBufferMemoryDescriptor *mem, unsigned num, unsigned step, uint64_t *out) {
        if (!mem || mem->getLength() != size_t(num) * step) return false;
        for (unsigned i = 0; i < num; ++i) {
            IOByteCount len = 0;
            out[i] = mem->getPhysicalSegment(i * step, &len, kIOMemoryMapperNone);
            if (len < step) return false;
        }
        return true;
    };
    if (!nvmeTables || nvmeCount > Pcie::kMaxBuffers ||
        !getSegments(tableMemory, Pcie::kTablePages, Pcie::kPage, nvmePa) ||
        (!wifiOnly && !getSegments(pinned, nvmeCount, 4096U, nvmeBufs))) {
        return "nvme-segs";
    }

    const IOOptionBits opts = IOOptionBits(kIODirectionInOut) | kIOMemoryMapperNone;
    auto *wifiTableMem = IOBufferMemoryDescriptor::withOptions(opts, tablePages * Pcie::kPage, Pcie::kPage);
    if (!wifiTableMem || wifiTableMem->prepare() != kIOReturnSuccess) {
        if (wifiTableMem) { wifiTableMem->complete(); wifiTableMem->release(); }
        return "tbl-alloc";
    }
    auto *wifiTables = static_cast<W::WifiTables *>(wifiTableMem->getBytesNoCopy());
    uint64_t wifiPa[W::kAthTablePages]{};
    if (!wifiTables || !getSegments(wifiTableMem, tablePages, Pcie::kPage, wifiPa)) {
        wifiTableMem->complete(); wifiTableMem->release();
        return "tbl-segs";
    }

    const size_t bufsBytes = size_t(pageCount) * sizeof(W::Buffer);
    auto *bufs = static_cast<W::Buffer *>(IOMallocData(bufsBytes));
    if (!bufs) {
        wifiTableMem->complete(); wifiTableMem->release();
        return "buf-alloc";
    }
    for (unsigned i = 0; i < pageCount; ++i) {
        const unsigned attr = roFlags ? roFlags[i] : 0U;
        if (attr & ~3U) {
            IOFreeData(bufs, bufsBytes);
            wifiTableMem->complete(); wifiTableMem->release();
            return "dma-attrs";
        }
        bufs[i] = {dmaPa[i], bool(attr & 1U), bool(attr & 2U)};
    }

    WifiSmmuBus bus;
    if (!bus.map()) {
        IOFreeData(bufs, bufsBytes);
        wifiTableMem->complete(); wifiTableMem->release();
        return "smmu-map";
    }
    bus.quiescent = true;

    const uint32_t evtBefore = bus.read(Pcie::kEvtProd);
    if (outEvtBefore) *outEvtBefore = evtBefore;

    auto *extra=extended ?
        &static_cast<W::QmiTables *>(wifiTableMem->getBytesNoCopy())->extra : nullptr;
    W::State st{};
    const char *attErr = W::attachWifi(bus, *nvmeTables, nvmePa, wifiOnly ? nullptr : nvmeBufs, nvmeCount,
                                       *wifiTables, wifiPa, bufs, pageCount, nullptr, st,extra,
                                       ath ? &static_cast<W::AthTables *>(wifiTableMem->getBytesNoCopy())->extra : nullptr,
                                       wifiOnly);
    IOFreeData(bufs, bufsBytes);
    if (attErr) {
        if (errBuf && errSize) {
            snprintf(errBuf, errSize, "p=%x->%x c=%x err=%x unc=%u",
                     st.prodBefore, st.prodAfter, st.consAfter, st.errors, unsigned(st.uncertain));
        }
        if (!st.uncertain && !st.attached) {
            wifiTableMem->complete(); wifiTableMem->release();
        } else {
            wifiLiveTableMem = wifiTableMem;
            if(outPinned)*outPinned=true;
        }
        return attErr;
    }

    wifiLiveTableMem = wifiTableMem;
    if(outPinned)*outPinned=true;
    if (outIovaBase) *outIovaBase = W::kWifiIova;
    return nullptr;
}

extern "C" uint32_t gaokun_wifi_smmu_status(uint32_t *outEvtProd, uint32_t before,
    GaokunNvme::Pcie::EventInfo *event, GaokunWifi::Paging::Stats *paging);
extern "C" uint32_t gaokun_wifi_smmu_status(uint32_t *outEvtProd, uint32_t before,
    GaokunNvme::Pcie::EventInfo *event, GaokunWifi::Paging::Stats *paging) {
    WifiSmmuBus bus;
    *event = {};
    *outEvtProd = UINT32_MAX;
    if (!bus.map()) return UINT32_MAX;
    const uint32_t after = bus.read(Pcie::kEvtProd);
    *outEvtProd = after;
    if (before != after && tableMemory && dmaTrace.configured && wifiLiveTableMem &&
        tableMemory->getLength() == sizeof(Pcie::Tables)) {
        const auto *tables = static_cast<const Pcie::Tables *>(tableMemory->getBytesNoCopy());
        IOByteCount len = 0;
        const uint64_t page = tableMemory->getPhysicalSegment(2U*Pcie::kPage, &len, kIOMemoryMapperNone);
        if (tables && len >= Pcie::kPage) {
            namespace PG = GaokunWifi::Paging;
            constexpr uint64_t image = GaokunWifi::Smmu::kWifiIova + PG::kControlPages * PG::kPageBytes;
            // Stage fresh counts using the exact firmware policy of this owner.
            PG::Stats staged{paging ? paging->plan : PG::Plan{}};
            const bool stable = Pcie::observeNewEvents(bus, *tables, page, before, after,
                GaokunWifi::Smmu::kWifiSid, *event,
                [&](uint64_t address) {
                    if(!paging)return;
                    staged.note(image,address);
                    namespace S=GaokunWifi::Smmu;
                    if(address-S::kWifiIova-S::kCeTx*4096ULL < 32*4096ULL ||
                       S::dp::httTx.contains(address) || S::dp::tx.contains(address) ||
                       S::dp::mgmt.contains(address))++staged.txRo;
                });
            if (stable && paging) *paging = staged;
        }
    }
    const uint32_t gerr = bus.read(0x60U);
    const uint32_t ack = bus.read(0x64U);
    return (gerr == UINT32_MAX || ack == UINT32_MAX) ? UINT32_MAX : (gerr ^ ack);
}
#endif

const GaokunNvme::Report &GaokunNvmeBlock::reportSnapshot() const {
    return report;
}

extern "C" bool gaokun_ext_usb_waiting(void) {
    unsigned mode = 0U;
    return PE_parse_boot_argn("gaokun-usb-store", &mode, sizeof(mode)) && mode != 0U &&
           !__atomic_load_n(&storageDecided, __ATOMIC_ACQUIRE);
}

extern "C" void gaokun_nvme_probe(void) {
    unsigned mode = 0;
    if (!PE_parse_boot_argn("gaokun-nvme", &mode, sizeof(mode)) || mode != 9) return;
    const char *expected = nullptr;
    if (!__atomic_compare_exchange_n(&status, &expected, pending, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) return;

    unsigned rw = 0;
    GK_BOOT_ARG("gaokun-nvme-rw", &rw, sizeof(rw));
    report.identify = mode >= 3;
    report.enableIo = mode >= 4;
    report.fast = mode >= 7;
    report.rwRequested = (rw == 1U);
    unsigned log = 0, smmu = 0;
    GK_BOOT_ARG("gaokun-log", &log, sizeof(log));
    GK_BOOT_ARG("gaokun-nvme-smmu", &smmu, sizeof(smmu));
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
        report.writeEnable && report.writeSlot!=0 && report.systemMask==7;
}

extern "C" unsigned gaokun_nvme_esp_slot(void) {
    return __atomic_load_n(&publishedEspSlot, __ATOMIC_ACQUIRE);
}

extern "C" void gaokun_nvme_notify_pm_policy(void) {
    IOLock *lk = __atomic_load_n(&gNvmeWakeLock, __ATOMIC_ACQUIRE);
    if (!lk) return;
    IOLockLock(lk);
    if (gNvmeWakeBlock) gNvmeWakeBlock->wakeWorker();
    IOLockUnlock(lk);
}

// O(1) lock-free, zero-MMIO reader for AppleSMC ('TH0x') and hw.gaokun.telemetry ('ssd=').
// Strictly returns false on USB external root, gaokun-nvme-smart=0, cold/faulted/halted
// state, or samples older than the active staleness window (35 s legacy / 150 s P0-A5).
extern "C" bool gaokun_nvme_smart_telemetry(
    int *compositeDeciC, int *sensor1DeciC, int *sensor2DeciC,
    uint8_t *tempValidMask, uint8_t *percentUsed, uint8_t *availSpare,
    uint8_t *criticalWarning);
extern "C" bool gaokun_nvme_smart_telemetry(
    int *compositeDeciC, int *sensor1DeciC, int *sensor2DeciC,
    uint8_t *tempValidMask, uint8_t *percentUsed, uint8_t *availSpare,
    uint8_t *criticalWarning) {
    if (compositeDeciC) *compositeDeciC = -32768;
    if (sensor1DeciC) *sensor1DeciC = -32768;
    if (sensor2DeciC) *sensor2DeciC = -32768;
    if (tempValidMask) *tempValidMask = 0u;
    if (percentUsed) *percentUsed = 0u;
    if (availSpare) *availSpare = 0u;
    if (criticalWarning) *criticalWarning = 0u;
    if (!__atomic_load_n(&internalPublished, __ATOMIC_ACQUIRE)) return false;
    GaokunNvmeSmart::SmartSample s{};
    const uint64_t staleUs = gaokun::power_p0::nvmeSmartStaleUs(gaokun_pm_p0_mask());
    if (!gNvmeSmartCache.readFresh(nvmeNowUs(), s, staleUs)) return false;
    if (compositeDeciC) *compositeDeciC = int(s.compositeDeciC);
    if (sensor1DeciC) *sensor1DeciC = int(s.sensor1DeciC);
    if (sensor2DeciC) *sensor2DeciC = int(s.sensor2DeciC);
    if (tempValidMask) *tempValidMask = s.tempValidMask;
    if (percentUsed) *percentUsed = s.percentUsed;
    if (availSpare) *availSpare = s.availSpare;
    if (criticalWarning) *criticalWarning = s.criticalWarning;
    return true;
}
