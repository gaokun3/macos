// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "GaokunBootArgs.h"
#include "GaokunThreadPrio.h"
#if GK3_NATIVE_TOUCH
#include "GaokunTouchStats.h"
#endif
// Keep logging independent of both WindowServer and the on-screen HUD.
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <sys/proc.h>
#include <sys/systm.h>
#include <pexpert/pexpert.h>
#if GK3_MAIN
#include <IOKit/pwr_mgt/RootDomain.h>
#include <libkern/c++/OSNumber.h>
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "GaokunWifiBoot.h"
#include "../display/GaokunDpuProbe.h"
#include "../display/GaokunDpuPulse.h"
#include "../display/GaokunDpuIdle.h"
#include "../display/GaokunDpuRefresh.h"
#include "../display/GaokunDsiProbe.h"
#include "../display/GaokunDpuUbwcRot.h"
#include "../display/GaokunPanelRate.h"
#include <IOKit/IOLocks.h>
#include "../display/GaokunDpuRoute.h"
#include "../display/GaokunScanout.h"
#include "../display/GaokunSwapDispatch.h"
extern "C" uint64_t gk_swap_stats[gkswap::Count];
#include "GaokunGeniSpi.h"
#include "GaokunReadBus.h"
#include "GaokunPeriphBridge.h"
// kern/queue.h defines enqueue/dequeue as function-like macros.
#pragma push_macro("enqueue")
#pragma push_macro("dequeue")
#undef enqueue
#undef dequeue
#include "GaokunXhci.h"
#pragma pop_macro("dequeue")
#pragma pop_macro("enqueue")
#include "GaokunUsb.h"
#include "GaokunAudioSurvey.h"
GaokunScanout gkScanout{};
GaokunPanelHandoff gPanelHandoff{};
GaokunRuntimeRate gRuntimeRate{};
extern "C" void gaokun_display_rate_changed(void);
extern "C" __attribute__((weak)) int gaokun_rsc_notify_panel_hz(unsigned hz) { (void)hz; return 0; }
extern "C" bool gaokun_scan_gate(bool,bool);
extern "C" unsigned gaokun_runtime_hz(void);
extern "C" unsigned gaokun_runtime_hz(void) {return gRuntimeRate.hz();}
#if GK3_SPI
extern "C" void gaokun_touch_wake_waiter(void);
#endif
extern "C" int gaokun_request_hz(unsigned);
extern "C" int gaokun_request_hz(unsigned target) {
    const int ok = GaokunTouchStats::get(gTouch.ready) && GaokunTouchStats::get(gTouch.bus)==3 &&
                   gRuntimeRate.request(target);
#if GK3_SPI
    if (ok) gaokun_touch_wake_waiter();
#endif
    return ok;
}
static GaokunDpuRefresh::TimingReceipt gPanelTiming{};
// Session writer. Rows 0..4 are immutable after the first desktop.
static char gRateSurvey[10][96];
static unsigned gSurveyDone;
static bool gAdoptPanel;
static IOSimpleLock *gShortenLock;
static uint32_t gE2Status,gE2Attempts,gE2Done,gE2Line,gE2Writes;
static char gPanelRestore[96];
static unsigned gPanelRestored;
#endif
extern "C" {
#if GK3_MAIN
boolean_t pmap_valid_page(ppnum_t);
void gaokun_gpu_trial_sample(char *,bool,bool);
void gaokun_gpu_import_sample(char *,unsigned);
#endif
void gaokun_log_tick(char (*)[96],unsigned);
void gaokun_session_start(void);
#if GK3_USB
void gaokun_usb_start(void);
void gaokun_usb_sample(char *,size_t);
#endif
void gaokun_gpu_pack_sample(char *);
void gaokun_gpu_sample(char (*)[96]);
#if GK3_MAIN
extern volatile int gaokun_osk_result;
extern volatile unsigned gaokun_osk_mode,gaokun_osk_changed;
void gaokun_backlight_probe(void);
bool gaokun_panel_lease(bool);
bool gaokun_panel_adopt(GaokunPanelRate::Report *);
void gaokun_ec_battery_probe(void);
void gaokun_smc_start(void);
void gaokun_pm_policy_start(void);
void gaokun_dpu_pcc_start(void);
void gaokun_thermal_start(void);
void gaokun_thermal_tick(void);
void gaokun_display_report_start(void);
void gaokun_hid_sensors_start(void);
void gaokun_buttons_probe(void);
bool gaokun_input_init(void);
void gaokun_bl_stats(char *,size_t);
void gaokun_ec_stats(char *,size_t);
void gaokun_btn_stats(char *,size_t);
void gaokun_rtc_stats(char *,size_t);
void gaokun_hid_stats(char *,size_t);
void gaokun_cover_drain_stats(char *,size_t);
void gaokun_cover_wake_sample(char *,size_t);
void gaokun_cover_input_stats(char *,size_t);
void gaokun_trackpad_stats(char *,size_t);
unsigned gaokun_cover_sample(char (*)[96]);
unsigned gaokun_cover_mode(void);
uint32_t gk_display_submit;
void gaokun_wallpaper_denied(const char *);
void gaokun_wallpaper_exit(const char *,int);
extern volatile uint32_t native_legacy_formats[10],native_legacy_swapstat[16];
extern volatile uint32_t native_legacy_rej_reason;
extern volatile uint32_t native_legacy_rej_options[3],native_legacy_rej_size[2],native_legacy_rej_rects[2][4];
extern volatile uint32_t native_legacy_direct[14];
void gaokun_parallel_start(void);
void gaokun_parallel_sample(char *,size_t);
unsigned gaokun_gpu_cost_sample(char (*)[96]);
unsigned gaokun_idle_frames_sample(char (*)[96],bool,bool);
unsigned gaokun_gpu_telemetry(char (*)[96],bool);
bool gaokun_rotation_active(void);
void gaokun_wifi_w1_probe(void);
void gaokun_video_probe(void);
void gaokun_speaker_start(void);
void gaokun_slpi_start(void);
void gaokun_cdsp_start(void);
void gaokun_llcc_start(void);
void gaokun_slpi_als_poll_start(void);
bool gaokun_desktop_live(void);
#if GK3_IRIS_VT
void gaokun_vt_boot_start(void);
#endif
unsigned gaokun_wifi_w1_rows(char (*)[96]);
void gaokun_frame_trace_enable(void);
unsigned gaokun_frame_trace_sample(char (*)[96]);
void gaokun_pmap_window(unsigned,uint64_t,uint64_t,uint64_t,unsigned,bool);
#endif
#if GK3_DISPLAY_IRQ
unsigned gaokun_display_sample(char (*)[96]);
bool gaokun_display_irq_requested(void);
bool gaokun_display_irq_requested(void) {
    unsigned enabled=0;
#if GK3_MAIN
    constexpr auto key="gk-fb-irq";
#else
    constexpr auto key="gaokun-display-irq";
#endif
    return GK_BOOT_ARG(key,&enabled,sizeof(enabled)) && enabled==1;
}
#endif
void gaokun_touch_start(void);
void gaokun_perf_start(void);
void gaokun_perf_sample(char (*)[96]);
void gaokun_preempt_sample(unsigned,uint64_t,uint64_t,uint64_t,uintptr_t,uintptr_t,uintptr_t,uintptr_t);
void gaokun_preempt_summary(char *,size_t);
void proc_iterate(unsigned, int (*)(proc_t,void *),void *, int (*)(proc_t,void *),void *);
extern uint32_t gk_storage_verified,gk_ws_jit_seen,gk_ws_jit_denied,gk_ws_jit_ok,gk_metal_stage;
extern uint32_t gk_clock_stage;
extern volatile uint32_t native_legacy_swap_accepted_count,native_legacy_swap_rejected_count;
extern volatile uint32_t native_legacy_transfer_calls;
extern volatile int native_legacy_transfer_status;
extern uint64_t gk_scaled_frames;
extern uint32_t gaokun_timer_fired,gaokun_timer_wrong;
extern int native_owner_data_stage,native_owner_data_status;
extern int native_owner_cache_stage,native_owner_cache_status;
extern int native_owner_app_cryptex_stage,native_owner_app_cryptex_status;
extern int native_owner_root_accepted;
}

#if GK3_MAIN
namespace {
namespace Xhc=gaokun::xhci;
struct ExternalHandoff {
    gkusb::Window regs;
    gaokun::ReadBus &gcc;
    uint32_t address;
    bool writable;
    uint32_t base() const {return address;}
    bool clocked() const {
        return GkPeriphBridge::usbClockMask(address,[&](uint64_t,uint32_t off){
            return gcc.read(off);})==GkPeriphBridge::kUsbClockMaskOn;
    }
    uint32_t read32(unsigned off)const{return regs.read(off);}
    void resetHalted(){
        if(writable && (address==Xhc::kSpecC0.base || address==Xhc::kSpecC1.base)) {
            regs.ptr[Xhc::kRegUsbCmd/4]=Xhc::kCmdHcRst;
            __asm__ volatile("dsb sy" ::: "memory");
        }
    }
    void pauseMs(){IOSleep(1);}
};
static void externalPorts(char (*rows)[96],unsigned reset) {
    namespace PB=GkPeriphBridge;
    gaokun::ReadBus gcc;
    if(!gcc.map(PB::kGccBase,PB::kGccMapLen)) {
        snprintf(rows[0],96,"XPORT end=gcc");return;
    }
    for(unsigned i=0;i<2;++i) {
        const auto &s=i==0?Xhc::kSpecC0:Xhc::kSpecC1;
        ExternalHandoff bus{{},gcc,s.base,reset==i+1U};
        Xhc::PortCheck r{};
        const char *state=!bus.clocked() ? "clocks" :
            !bus.regs.open(s.base,0xcd00,!bus.writable) ? "map" :
            Xhc::handoff(s.id,bus,bus.writable,r);
        snprintf(rows[i],96,"XPORT c=%u end=%s rst=%u cmd=%x sts=%x p1=%x p2=%x",i,
                 state,unsigned(r.issued),r.command,r.status,r.port[0],r.port[1]);
    }
}
// Restricted single-register bus for reversible GCC APPS vote (`gaokun-se6-probe=2` / `gaokun-bt-survey=2`).
struct GccVoteBus {
    IOMemoryMap *window=nullptr;
    ~GccVoteBus() { if(window)window->release(); }
    bool map(uint32_t address,uint32_t length) {
        if(address!=GaokunGeniSpi::kGccVotePage || length!=GaokunGeniSpi::kGccVoteLen)return false;
        if(window){window->release();window=nullptr;}
        IODeviceMemory *mem=IODeviceMemory::withRange(address,length);
        window=mem?mem->map(kIOMapAnywhere | kIOMapInhibitCache):nullptr;
        if(mem)mem->release();
        return window && window->getVirtualAddress() && window->getPhysicalAddress()==address &&
               window->getLength()==length;
    }
    uint32_t read(unsigned offset) const {
        if(!window || offset!=GaokunGeniSpi::kGccAppsVoteOff)return UINT32_MAX;
        const auto v=reinterpret_cast<volatile const uint32_t *>(window->getVirtualAddress())[offset/4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void write(unsigned offset,uint32_t value) {
        if(!window || offset!=GaokunGeniSpi::kGccAppsVoteOff)return;
        reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress())[offset/4U]=value;
        __asm__ volatile("dsb st" ::: "memory");
    }
    void delayUs(unsigned us) { IODelay(us); }
};

// B1/B2 non-invasive surveys: caller passes only explicit boot-arg opted-in
// ranges. btMode=1 is strictly read-only; btMode=2 adds a reversible RMW
// GCC APPS clock vote for QUP0 SE2 (still zero UART/GPIO/BT_EN writes).
void surveyPeripherals(char (*rows)[96], unsigned btMode, bool usbc) {
    namespace PB = GkPeriphBridge;
    PB::BridgePolicy pol{};
    pol.btMode = btMode ? PB::BringupMode::ReadOnlySurvey : PB::BringupMode::Disabled;
    pol.usbcMode = usbc ? PB::BringupMode::ReadOnlySurvey : PB::BringupMode::Disabled;
    pol.allowBtReset = false;
    pol.allowUsbC0 = pol.allowUsbC1 = true;
    // A gated QUPv3/DWC3 aperture raises SError on SC8280XP. Map the GCC
    // CC registers read-only first and skip all peripheral reads when CLK_OFF.
    gaokun::ReadBus gcc;
    const bool gccMapped = gcc.map(PB::kGccBase, PB::kGccMapLen);
    const auto readGcc = [&](uint64_t, uint32_t off) { return gcc.read(off); };
    if (btMode == 2U) {
        GccVoteBus voteBus;
        if (!gccMapped) {
            snprintf(rows[0], 96, "BT0 ok=0 rst=0 gcc-map=0");
        } else if (!voteBus.map(PB::kGccVotePage, PB::kGccVoteLen)) {
            snprintf(rows[0], 96, "BT0 ok=0 rst=0 vote-map=0");
        } else {
            gaokun::ReadBus bus;
            const bool mapped = PB::isAllowedBtBase(PB::kBtUart2Base) &&
                                bus.map(static_cast<uint32_t>(PB::kBtUart2Base), 0x1000U);
            if (!mapped) {
                snprintf(rows[0], 96, "BT0 ok=0 rst=0 map=0");
            } else {
                PB::BtVoteSurvey vs{};
                auto r = PB::surveyBtUart2WithClockVote(
                    readGcc, voteBus,
                    [&](uint64_t, uint32_t off) { return bus.read(off); },
                    pol, vs);
                PB::formatBtVoteRow(rows[0], 96, r, vs);
            }
        }
    } else if (btMode == 1U) {
        if (!gccMapped) {
            snprintf(rows[0], 96, "BT0 ok=0 rst=0 gcc-map=0");
        } else {
            const uint32_t halted = PB::uart2ClockHalted(readGcc);
            if (halted) {
                snprintf(rows[0], 96, "BT0 ok=0 rst=0 clk=0 halt=%x", halted);
            } else {
                gaokun::ReadBus bus;
                if (!PB::isAllowedBtBase(PB::kBtUart2Base) ||
                    !bus.map(static_cast<uint32_t>(PB::kBtUart2Base), 0x1000U)) {
                    snprintf(rows[0], 96, "BT0 ok=0 rst=0 map=0");
                } else {
                    auto r = PB::surveyBtUart2(PB::kBtUart2Base, pol,
                      [&](uint64_t, uint32_t off) { return bus.read(off); });
                    PB::formatBtRow(rows[0], 96, r);
                }
            }
        }
    }
    if (usbc) {
        const uint64_t bases[2] = {PB::kUsbC0XhciBase, PB::kUsbC1XhciBase};
        const char *tags[2] = {"c0", "c1"};
        for (unsigned i = 0; i < 2; ++i) {
            if (!gccMapped) {
                snprintf(rows[1+i], 96, "USBC %s=0 gcc-map=0", tags[i]);
                continue;
            }
            const uint32_t mask = PB::usbClockMask(static_cast<uint32_t>(bases[i]), readGcc);
            if (mask != PB::kUsbClockMaskOn) {
                snprintf(rows[1+i], 96, "USBC %s=0 clk=0 mask=%x", tags[i], mask);
                continue;
            }
            gaokun::ReadBus bus;
            if (!PB::isAllowedUsbBase(bases[i], pol) ||
                !bus.map(static_cast<uint32_t>(bases[i]), 0x1000U)) {
                snprintf(rows[1+i], 96, "USBC %s=0 map=0", tags[i]);
                continue;
            }
            auto r = PB::surveyExternalUsbC(bases[i], pol,
              [&](uint64_t, uint32_t off) { return bus.read(off); });
            PB::formatUsbCRow(rows[1+i], 96, tags[i], r);
        }
    }
}
} // namespace
#endif

namespace {
// The writer is the outermost measured transition on this CPU. Readers never
// wait for a stopped CPU and reject torn snapshots using the sequence count.
struct alignas(128) Window {
    uint64_t seq, start, end, intr, a, b, c, exit;
};
Window samples[8];
#if GK3_MAIN
// One writer per CPU while the pmap lock holds preemption disabled.
// Collect scalar times only, never a process identity, VA or PTE.
struct alignas(128) Removal {
    uint64_t batches, cuts, toLockMax, scanMax, singleMax;
};
Removal removals[8];
#endif
}
#if GK3_MAIN
// Called with software sleep admission reserved. No MMIO in a PM callback.
extern "C" int gaokun_display_scan(char *, size_t);
extern "C" int gaokun_display_scan(char *text, size_t cap) {
    if (!gaokun_desktop_live()) return 0;
    auto *root=IOService::getPMRootDomain();
    auto *obj=root ? root->copyProperty("System Capabilities") : nullptr;
    auto *num=OSDynamicCast(OSNumber,obj);
    const bool awake=num && num->unsigned32BitValue()==15;
    OSSafeReleaseNULL(obj);
    if (!awake) return 0;
    gaokun::ReadBus bus;
    if (!bus.map(GaokunDpuProbe::kDpu0Base,GaokunDpuProbe::kDpu0Len)) return 0;
    uint64_t freq;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(freq));
    auto ticks=[]() {
        uint64_t v;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0\n\tisb" : "=r"(v) :: "memory");
        return v;
    };
    return GaokunDpuProbe::scanSnapshot(bus,ticks,uint32_t(freq),text,cap);
}

extern "C" bool gaokun_dark_panel(bool);
extern "C" unsigned gaokun_dark_inspect(void (*)(void *),void *);
extern "C" int gaokun_display_dark(char *,size_t);
extern "C" int gaokun_display_dark(char *text, size_t cap) {
    if (!gaokun_desktop_live()) return 0;
    gaokun::ReadBus bus;
    if (!bus.map(GaokunDpuProbe::kDpu0Base,GaokunDpuProbe::kDpu0Len)) return 0;
    auto *root=IOService::getPMRootDomain();
    auto *obj=root ? root->copyProperty("System Capabilities") : nullptr;
    auto *num=OSDynamicCast(OSNumber,obj);
    const bool awake=num && num->unsigned32BitValue()==15;
    OSSafeReleaseNULL(obj);
    if (!awake) return 0;
    auto ticks=[]() {
        uint64_t v;
        __asm__ volatile("isb\n\tmrs %0, cntvct_el0\n\tisb" : "=r"(v) :: "memory");
        return v;
    };
    auto owner=[](auto sample) {
        auto invoke=[](void *p) { (*static_cast<decltype(sample) *>(p))(); };
        return gaokun_dark_inspect(invoke,&sample);
    };
    const auto start=ticks();
    const auto r=GaokunDpuIdle::inspect(gaokun_dark_panel,owner,bus);
    const auto end=ticks();
    const auto &s=r.sample;
    const int n=snprintf(text,cap,
        "v=1 owner=%u valid=%u start=%llu end=%llu en=%u active=%u left=%u right=%u flush=%u intf=%u dsc=%u pipes=%u",
        r.owner,unsigned(r.valid),(unsigned long long)start,(unsigned long long)end,
        s.en,s.active,s.left,s.right,s.flush,s.intf,s.dsc,s.pipes);
    return n>0 && size_t(n)<cap ? n+1 : 0;
}

extern "C" void gaokun_pmap_window(unsigned cpu,uint64_t start,uint64_t acquired,
                                   uint64_t end,unsigned leaves,bool cut) {
    if(cpu>=8 || acquired<start || end<acquired)return;
    auto &r=removals[cpu];
    const auto peak=[](uint64_t &v,uint64_t n) {
        if(n>__atomic_load_n(&v,__ATOMIC_RELAXED))__atomic_store_n(&v,n,__ATOMIC_RELAXED);
    };
    __atomic_fetch_add(&r.batches,1ULL,__ATOMIC_RELAXED);
    if(cut)__atomic_fetch_add(&r.cuts,1ULL,__ATOMIC_RELAXED);
    peak(r.toLockMax,acquired-start);
    peak(r.scanMax,end-acquired);
    if(leaves==1)peak(r.singleMax,end-acquired);
}
#endif
extern "C" void gaokun_preempt_sample(unsigned cpu,uint64_t start,uint64_t end,uint64_t intr,
                                      uintptr_t a,uintptr_t b,uintptr_t c,uintptr_t exit) {
    if (cpu>=8 || end<start || intr>end-start) return;
    Window &w=samples[cpu];
    __atomic_add_fetch(&w.seq,1ULL,__ATOMIC_ACQ_REL);
    __atomic_store_n(&w.start,start,__ATOMIC_RELAXED);
    __atomic_store_n(&w.end,end,__ATOMIC_RELAXED);
    __atomic_store_n(&w.intr,intr,__ATOMIC_RELAXED);
    __atomic_store_n(&w.a,a,__ATOMIC_RELAXED);
    __atomic_store_n(&w.b,b,__ATOMIC_RELAXED);
    __atomic_store_n(&w.c,c,__ATOMIC_RELAXED);
    __atomic_store_n(&w.exit,exit,__ATOMIC_RELAXED);
    __atomic_add_fetch(&w.seq,1ULL,__ATOMIC_RELEASE);
}
extern "C" void gaokun_preempt_summary(char *buf,size_t size) {
    if (!buf || !size) return;
    *buf=0;
    size_t used=0;
#if GK3_MAIN
    // Called for both normal journal snapshots and the first panic.
    uint64_t batches=0,cuts=0,toLock=0,scan=0,single=0;
    const auto sample=[](const uint64_t &v){return __atomic_load_n(&v,__ATOMIC_RELAXED);};
    for(auto &r:removals) {
        batches+=sample(r.batches);
        cuts+=sample(r.cuts);
        const auto a=sample(r.toLockMax), b=sample(r.scanMax), c=sample(r.singleMax);
        if(a>toLock)toLock=a;
        if(b>scan)scan=b;
        if(c>single)single=c;
    }
    if(batches) {
        int count=snprintf(buf,size,"PMAP batches=%llu cuts=%llu toLockTicks=%llu scanTicks=%llu singleTicks=%llu\n",
                           batches,cuts,toLock,scan,single);
        if(count<=0 || size_t(count)>=size)return;
        used=size_t(count);
    }
#endif
    for(unsigned i=0;i<8;++i) {
        auto &w=samples[i];
        auto seq=__atomic_load_n(&w.seq,__ATOMIC_ACQUIRE);
        if (!seq || (seq & 1)) continue;
        auto start=__atomic_load_n(&w.start,__ATOMIC_RELAXED);
        auto end=__atomic_load_n(&w.end,__ATOMIC_RELAXED);
        auto intr=__atomic_load_n(&w.intr,__ATOMIC_RELAXED);
        auto a=__atomic_load_n(&w.a,__ATOMIC_RELAXED);
        auto b=__atomic_load_n(&w.b,__ATOMIC_RELAXED);
        auto c=__atomic_load_n(&w.c,__ATOMIC_RELAXED);
        auto ret=__atomic_load_n(&w.exit,__ATOMIC_RELAXED);
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (__atomic_load_n(&w.seq,__ATOMIC_RELAXED)!=seq) continue;
        int n=snprintf(buf+used,size-used,
            "cpu%u #%llu start=%llu end=%llu irq=%llu net=%llu enter=%llx/%llx/%llx exit=%llx\n",
            i,seq/2,start,end,intr,end-start-intr,a,b,c,ret);
        if (n<=0 || size_t(n)>=size-used) break;
        used+=size_t(n);
    }
}
namespace {
constexpr const char *names[]={"WindowServer","loginwindow","Finder","Dock","SecurityAgent",
                               "Setup Assistant","opendirectoryd","audiomxd","authd","coreauthd"};
struct Sample { int pid[10]; unsigned wallpaper,osk,assistive; int assistPid; };
#if GK3_MAIN
// Run exactly once after the first desktop. Mode 1 is strictly read-only;
// mode 2 performs a reversible GCC APPS clock vote and read-only SE6 probe.
static void surveySpi(char (*rows)[96],unsigned mode) {
    gaokun::ReadBus gcc,wrapper,se;
    GaokunGeniSpi::Info info{};
    if(mode==2) {
        GccVoteBus voteBus;
        GaokunGeniSpi::VoteSurvey vs{};
        const char *result=GaokunGeniSpi::surveyWithClockVote(gcc,voteBus,wrapper,se,info,vs);
        snprintf(rows[0],96,"SPI6 end=%s halt=%x->%x hw=%x fw=%x proto=%u",result,
                 vs.haltBefore,vs.haltAfter,info.qupHwVer,info.fwRev,info.protocol);
        snprintf(rows[1],96,"SPI6 if=%x state=%x dma=%x depth=%u bits=%u vote=%x/%x/%u hwcg=%x",
                 info.ifDisable,info.geniStatus,info.dmaModeEn,info.txFifoDepth,
                 info.fifoWidthBits,vs.voteOrig,vs.voteApplied,unsigned(vs.restored),vs.hwcgMask);
        return;
    }
    uint32_t halted=0;
    const char *result=GaokunGeniSpi::survey(gcc,wrapper,se,info,halted);
    snprintf(rows[0],96,"SPI6 end=%s halt=%x hw=%x fw=%x proto=%u",result,halted,
             info.qupHwVer,info.fwRev,info.protocol);
    snprintf(rows[1],96,"SPI6 if=%x state=%x dma=%x depth=%u bits=%u",info.ifDisable,
             info.geniStatus,info.dmaModeEn,info.txFifoDepth,info.fifoWidthBits);
}

// Whitelisted MMIO bus for guarded 60Hz -> 120Hz DSC VFP switch (`gaokun-dpu-hz=120`).
// Only maps DPU0/DSI0/DSI1 and only writes INTF1/2 VSYNC_PERIOD_F0 + PROG_FETCH_START, CTL0 FLUSH, and DSI TOTAL.
struct DpuRwBus {
    IOMemoryMap *window=nullptr;
    uint32_t mappedBase=0, mappedLen=0;
    volatile uint32_t *regs=nullptr;
    ~DpuRwBus() { if(window)window->release(); }
    bool map(uint32_t address,uint32_t length) {
        const bool ok=(address==GaokunDpuProbe::kDpu0Base && length==GaokunDpuProbe::kDpu0Len) ||
                      ((address==GaokunDpuRefresh::kDsi0Base || address==GaokunDpuRefresh::kDsi1Base) &&
                       length==GaokunDpuRefresh::kDsiLen);
        if(!ok)return false;
        if(window){window->release();window=nullptr;mappedBase=0;mappedLen=0;}
        IODeviceMemory *mem=IODeviceMemory::withRange(address,length);
        window=mem?mem->map(kIOMapAnywhere | kIOMapInhibitCache):nullptr;
        if(mem)mem->release();
        if(!window || !window->getVirtualAddress() || window->getPhysicalAddress()!=address ||
           window->getLength()!=length)return false;
        regs=reinterpret_cast<volatile uint32_t *>(window->getVirtualAddress());
        mappedBase=address;
        mappedLen=length;
        return true;
    }
    uint32_t read(uint32_t offset) const {
        if(!window || (offset&3U) || offset+4U>mappedLen)return UINT32_MAX;
        const auto v=regs[offset/4U];
        __asm__ volatile("dsb ld" ::: "memory");
        return v;
    }
    void write(uint32_t offset,uint32_t value) {
        if(!window || (offset&3U) || offset+4U>mappedLen)return;
        bool allowed=false;
        if(mappedBase==GaokunDpuProbe::kDpu0Base) {
            allowed=(offset==GaokunDpuProbe::kIntf1Base+GaokunDpuProbe::kIntfVsyncPerF0Off) ||
                    (offset==GaokunDpuProbe::kIntf2Base+GaokunDpuProbe::kIntfVsyncPerF0Off) ||
                    (offset==GaokunDpuProbe::kIntf1Base+GaokunDpuRefresh::kIntfProgFetchOff) ||
                    (offset==GaokunDpuProbe::kIntf2Base+GaokunDpuRefresh::kIntfProgFetchOff) ||
                    (offset==GaokunDpuProbe::kCtlBase+GaokunDpuRefresh::kCtlIntfFlushOff) ||
                    (offset==GaokunDpuProbe::kCtlBase+GaokunDpuRefresh::kCtlFlushOff);
        } else if(mappedBase==GaokunDpuRefresh::kDsi0Base || mappedBase==GaokunDpuRefresh::kDsi1Base) {
            allowed=(offset==GaokunDpuRefresh::kDsiTotalOff);
        }
        if(!allowed)return;
        regs[offset/4U]=value;
        __asm__ volatile("dsb st" ::: "memory");
    }
    void delayUs(unsigned us) { IODelay(us); }
};

// Read-only, including after the SPI worker completes the one-shot switch.
static bool surveyDpu(char (*rows)[96],bool switched,bool route=false) {
    gaokun::ReadBus mdss;
    GaokunDpuProbe::Survey s{};
    gaokun::ReadBus dpu;
    const char *result=GaokunDpuProbe::survey(mdss,dpu,s);
    GaokunDpuProbe::formatRows(result,s,rows);
    GaokunDpuProbe::formatSplitRow(s,rows[4],96);
    if(switched) {
        memcpy(rows[3],gPanelHandoff.result,96);
    } else {
        gaokun::ReadBus dsi0,dsi1;
        GaokunDpuRefresh::SwitchReport rep{};
        const char *dsiRes=GaokunDpuRefresh::probeDsi(dsi0,dsi1,s,rep);
        GaokunDpuRefresh::formatRow(dsiRes,rep,rows[3],96);
    }
    const bool ok=s.mdssHwVer==0x80000000U && s.activeCtl==0 &&
                  (!switched || gPanelHandoff.verified);
    if (route && ok) {
        // Only after Finder/Dock and an intact #36924 split. Read-only GR0/GR1
        // and (when exclusive & stable) MDSS's single context bank + nested S2.
        static gaokun::mdss::Snapshot snapshot{};
        gaokun::mdss::Report report{};
        gaokun::ReadBus gr, cb1, cb2;
        const bool vtOk=(s.intf1.vtotal==5472 || s.intf1.vtotal==2736) &&
                        s.intf2.vtotal==s.intf1.vtotal;
        const bool match=!strcmp(result,"ready") &&
            s.mdssHwVer==0x80000000U && s.activeCtl==0 && s.splitValid &&
            s.ctlIntfActive==6 && s.ctlDscActive==3 && s.ctlFetchPipe==0x30000 &&
            s.intf1.status!=UINT32_MAX && s.intf2.status!=UINT32_MAX &&
            (s.intf1.status&s.intf2.status&1) && vtOk;
        const auto reason=match ? snapshot.capture(gr,report) : "panel";
        report.format(reason,rows[5],96);
        if (match && !strcmp(reason,"stable")) {
            gaokun::mdss::BankReport bank{};
            const auto bReason=snapshot.inspectBank(gr,cb1,cb2,report,bank);
            bank.format(bReason,rows[6],96);
        }
    }
    return ok;
}

// p_comm can be truncated. Keep only service-family counters, never
// identifiers or image contents. The exit() hook does not see fatal signals.
uint32_t wallExits,wallErrors,wallDenied;
bool wallpaper(const char *name) {
    return name && (!strncasecmp(name,"Wallpaper",9) || !strncasecmp(name,"IdleScreen",10) ||
                    !strncasecmp(name,"ScreenSaver",11) || !strncasecmp(name,"Aerial",6));
}
void displayStats(char (*rows)[96],unsigned live) {
    const auto get=[](const uint32_t &v){return __atomic_load_n(&v,__ATOMIC_RELAXED);};
    // Pinned GopFramebuffer: stat(8) follows a successful solid fill.
    // Keep accepted compressed &BGA separate from unsupported formats.
    const auto *f=native_legacy_formats;
    snprintf(rows[0],96,"SCAN blank=%u bgra=%u bga=%u half=%u",native_legacy_swapstat[8],f[0],f[1],f[2]);
    snprintf(rows[1],96,"SCAN rejected=%u reason=%u badFmt=%u fourcc=%08x gated=%u",
             native_legacy_swap_rejected_count,native_legacy_rej_reason,f[3],f[4],get(gkScanout.gated));
    snprintf(rows[2],96,"SCAN ahead=%u afterGate=%u duringCopy=%u reuse=%u",
             get(gkScanout.ahead),get(gkScanout.afterGate),
             get(gkScanout.duringCopy),get(gkScanout.revalidated));
    snprintf(rows[3],96,"WALL live=%u exits=%u nonzero=%u denied=%u",
             live,get(wallExits),get(wallErrors),get(wallDenied));
}
#endif
int visit(proc_t p,void *opaque) {
    char comm[32]={};
    int pid=proc_pid(p);
    proc_name(pid,comm,sizeof(comm));
#if GK3_MAIN
    if(wallpaper(comm))++static_cast<Sample *>(opaque)->wallpaper;
    if(!strcmp(comm,"gaokun-osk"))++static_cast<Sample *>(opaque)->osk;
    if(!strncmp(comm,"Assistive Contr",15)) {
        auto *sample=static_cast<Sample *>(opaque);
        ++sample->assistive;
        sample->assistPid=pid;
    }
#endif
    for (unsigned i=0;i<10;++i)
        if (!strcmp(names[i],comm)) static_cast<Sample *>(opaque)->pid[i]=pid;
    return 0;
}
void run(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-session");
    Sample previous{};
    bool inputs=false;
#if GK3_MAIN
    bool launched=false, keyboardStarted=false, dpuDone=false;
    auto enabled=[](const char *key) {
        unsigned v=0;
        return GK_BOOT_ARG(key,&v,sizeof(v)) && v==1;
    };
    const bool oskLock=enabled("gaokun-osk-lock");
    const bool gpuStats=enabled("gaokun-gpu-stats");
    const bool gpuDcvs=gpuStats && enabled("gaokun-gpu-dcvs");
    unsigned wifiMode=0;
    const bool wifiProbe=PE_parse_boot_argn("gaokun-wifi",&wifiMode,sizeof(wifiMode)) &&
        (wifiMode>=1 && wifiMode<=5);
    const bool wifiEarly=wifiProbe && wifiMode==5 && enabled("gw");
    gaokun_wifi_boot::Start wifiStart{};
    const bool w4Rows=wifiProbe && wifiMode==4 && enabled("gaokun-wifi-qmi");
    const bool wifiExtra=w4Rows && (enabled("wifi-ui") || enabled("w6-burst"));
    unsigned se6Mode=0;
    if(!PE_parse_boot_argn("gaokun-se6-probe",&se6Mode,sizeof(se6Mode)) ||
       enabled("gaokun-touch-spi")) se6Mode=0;
    const bool se6=(se6Mode==1 || se6Mode==2);
    unsigned dpuHz=0;
    const bool dpu120=PE_parse_boot_argn("gaokun-dpu-hz",&dpuHz,sizeof(dpuHz)) && dpuHz==120U;
    unsigned nm=0;
    const bool mode6=GK_BOOT_ARG("gaokun-nm",&nm,sizeof(nm)) && nm==6;
    unsigned cover=0, pairMode=0, rateEpoch=0;
    PE_parse_boot_argn("gaokun-cover",&cover,sizeof(cover));
    GK_BOOT_ARG("gk-pair",&pairMode,sizeof(pairMode));
    const bool withCover=GaokunPanelMode::liveWithCover(cover,enabled("gk-live-cover"),
        pairMode,wifiMode,enabled("gk-ubwc-scan"),dpu120 || enabled("gk-mdss") ||
        enabled("gaokun-usb-audit") || enabled("gaokun-usb-proof") || enabled("gaokun-usb-pool"));
    const bool displayTrial=mode6 && (!cover || withCover) &&
        !enabled("gaokun-dpu-probe") && !gpuStats && !enabled("gaokun-gpu-dcvs");
    const bool mdssRoute=displayTrial && !withCover && enabled("gk-mdss");
    const bool liveDcvs=displayTrial && enabled("gk-dcvs");
    const bool rateTrial=liveDcvs && !dpu120 && !mdssRoute &&
        GaokunPanelMode::runtime(pairMode);
    const bool panelTrial=rateTrial && pairMode==6;
    const bool packTrial=rateTrial && GaokunPanelMode::pack(pairMode);
    const bool adopt=rateTrial && GaokunPanelMode::needsLease(pairMode);
    unsigned boMode=0,surveyTurn=0;
    const bool flexSurvey=GK_BOOT_ARG("gk-bo",&boMode,sizeof(boMode)) &&
        GaokunPanelMode::liveFlex(adopt,cover,withCover,boMode);
    const bool queueTrial=flexSurvey && enabled("gkq") && enabled("gk-fb-irq");
    bool sawRotation=false;
    const bool dpuProbe=enabled("gaokun-dpu-probe") || mdssRoute || dpu120;
    static char surveyRows[2][96];
    static char periphRows[3][96],portRows[2][96];
    unsigned portReset=0;
    PE_parse_boot_argn("gaokun-usbc-reset",&portReset,sizeof(portReset));
    const bool externalOnly=(wifiMode==5 && !cover) || enabled("gaokun-usbc-ports") || enabled("gaokun-wifi-ipcr");
    const bool portCheck=enabled("gaokun-usbc-ports") && !cover && portReset<=2 &&
        (!portReset || wifiMode<2);
    unsigned btSurveyMode = 0U;
    PE_parse_boot_argn("gaokun-bt-survey",&btSurveyMode,sizeof(btSurveyMode));
    if (btSurveyMode > 2U) btSurveyMode = 0U;
    const bool btSurvey = (btSurveyMode != 0U);
    const bool usbcSurvey = enabled("gaokun-usbc-survey");
    // B3: explicit, memory-only audio admission decision.  No clock, MMIO,
    // DMA, IRQ or firmware operation exists on this path (see header).
    unsigned audioSurvey=0;
    const bool audioArg=PE_parse_boot_argn("gaokun-audio-survey",&audioSurvey,sizeof(audioSurvey));
    uint32_t audioConflicts=0;
    if(audioArg && audioSurvey==1U) {
        namespace AS=gaokun::audio_survey;
        if(usbcSurvey || portCheck) audioConflicts|=AS::kConflictUsbc;
        if(btSurvey) audioConflicts|=AS::kConflictSurvey;
        static const char *const usbKeys[]={"gaokun-usb","gaokun-usb-check","gaokun-usb-cb",
            "gaokun-usb-s2","gaokun-usb-audit","gaokun-usb-pool","gaokun-usb-proof",
            "gaokun-usb-survey","gaokun-usb-gfsr","gaokun-mp-events"};
        for(const char *k:usbKeys) {
            unsigned v=0;
            if(PE_parse_boot_argn(k,&v,sizeof(v))) audioConflicts|=AS::kConflictUsb;
        }
        unsigned coverMode=0;
        if(PE_parse_boot_argn("gaokun-cover",&coverMode,sizeof(coverMode)) && coverMode!=0U)
            audioConflicts|=AS::kConflictUsb;
        unsigned wv=0;
        if(PE_parse_boot_argn("gaokun-wifi",&wv,sizeof(wv)) && wv>=2U && wv<=5U)
            audioConflicts|=AS::kConflictWifi;
        static const char *const audioKeys[]={"gaokun-audio","gaokun-audio-hw","gaokun-adsp",
            "gaokun-audioreach","gaokun-audio-play","gaokun-soundwire","gaokun-codec"};
        for(const char *k:audioKeys) {
            unsigned v=0;
            if(PE_parse_boot_argn(k,&v,sizeof(v)) && v!=0U) audioConflicts|=AS::kConflictAudio;
        }
    }
    const auto audioPlan=gaokun::audio_survey::plan(audioArg,audioSurvey,audioConflicts);
    static char audioRows[1][96];
    if(audioPlan.emit()) gaokun::audio_survey::formatRow(audioRows[0],96,audioPlan);
    // gaokun-frame-trace=1: default off; no clock read, ring record or row.
    const bool frameTrace=enabled("gaokun-frame-trace");
    if(frameTrace) gaokun_frame_trace_enable();
    static char traceRows[4][96];
    static char dpuRows[7][96];
    bool measureDpu=false;
    GaokunDpuRefresh::Cadence cadence{};
    unsigned assistChanges=0;
    int desktopAssist=0;
#endif
    gaokun_perf_start();
#if GK3_MAIN
    gaokun_pm_policy_start();
    gaokun_dpu_pcc_start();
    gaokun_smc_start();
    gaokun_thermal_start();
    gaokun_display_report_start();
#endif
    for (;;) {
#if GK3_MAIN
        gaokun_thermal_tick();
#endif
        Sample now{};
        proc_iterate(1,visit,&now,nullptr,nullptr);
        // This worker owns the snapshot until the synchronous journal write.
        // Keep its growable telemetry off the kernel thread stack.
        // Worst case with every optional row: base 19, parallel 1, GPU cost 11,
        // BL/EC/btn 3, OSK 1, cover 7, HID/cover-input 2, display 4, REJ 1,
        // FENCE 1, digitizer 1, USB 1, A1/DCVS 4, Wi-Fi rows 23, SE6 2, DPU 6,
        // periph 5, A0 1, FrameTrace FT0..FT3 4 = 97, +2 IRQ and +2 live rotation.
        // DPU5 adds one route summary. NMT adds two duration rows.
        // Mixed mode adds COHR/COHA/COHP/COHS/COHT alongside two COH rows.
        // NMP, RGB565 latch/CPU handoff, DFQ, DRATE, DTS and DPU4.
        // DSIP, DFET and DTR on a user-requested rate transition.
        static char rows[143][96]; // DSW, DE2, optional A2F/A2R/A2W, WCA, WSQ, A2O, MT and RTC
        bzero(rows,sizeof(rows));
        auto *p=now.pid;
        snprintf(rows[0],96,GK3_RELEASE " root=%d storage=%u cache=%d/%d Data=%d/%d App=%d/%d",
            native_owner_root_accepted,gk_storage_verified,native_owner_cache_stage,native_owner_cache_status,
            native_owner_data_stage,native_owner_data_status,native_owner_app_cryptex_stage,native_owner_app_cryptex_status);
        snprintf(rows[1],96,"WS %d login %d Finder %d Dock %d SecurityAgent %d Setup %d",p[0],p[1],p[2],p[3],p[4],p[5]);
        snprintf(rows[2],96,"directory %d audiomxd %d authd %d coreauthd %d",p[6],p[7],p[8],p[9]);
        snprintf(rows[3],96,"clock=%u renderer=%u JIT=%u/%u deny=%u",
                 gk_clock_stage,gk_metal_stage,gk_ws_jit_ok,gk_ws_jit_seen,gk_ws_jit_denied);
        snprintf(rows[4],96,"SMP timer=%x wrong=%x",gaokun_timer_fired,gaokun_timer_wrong);
        snprintf(rows[5],96,"GOP accepted=%u rejected=%u transfer=%u result=%x copies=%llu",
                 native_legacy_swap_accepted_count,native_legacy_swap_rejected_count,
                 native_legacy_transfer_calls,native_legacy_transfer_status,
                 __atomic_load_n(&gk_scaled_frames,__ATOMIC_RELAXED));
        unsigned verboseSession=0;
        const bool logSession=PE_parse_boot_argn("gaokun-verbose",&verboseSession,sizeof(verboseSession)) && verboseSession==1;
        for (unsigned i=0;i<10;++i)
            if (logSession && p[i]!=previous.pid[i]) IOLog("GK3Session: %s pid %d -> %d\n",names[i],previous.pid[i],p[i]);
        previous=now;
        unsigned count=6;
#if GK3_MAIN
        if(wifiExtra)count+=gaokun_wifi_w1_rows(rows+count);
#endif
        gaokun_perf_sample(rows+count);
        gaokun_gpu_sample(rows+count+6);
        count+=13;
#if GK3_MAIN
        // Log::Record::text holds 4044 bytes. Keep the entire W4 block
        // (8 probe + 15 IPCR/W5 + 2 W6 rows) ahead of variable optional telemetry.
        static_assert((6 + 25) * sizeof(rows[0]) < 4044 && (19 + 23) * sizeof(rows[0]) < 4044);
        if(w4Rows && !wifiExtra)count+=gaokun_wifi_w1_rows(rows+count);
        gaokun_parallel_sample(rows[count++],96);
        count+=gaokun_gpu_cost_sample(rows+count);
        gaokun_bl_stats(rows[count++],96);
        gaokun_ec_stats(rows[count++],96);
        gaokun_btn_stats(rows[count++],96);
        gaokun_rtc_stats(rows[count++],96);
        if(gaokun_osk_mode) {
            char *row=rows[count++];
            int n=snprintf(row,96,"OSK mode=%u rc=%d changed=%u agent=%u assist=%u",
                gaokun_osk_mode,gaokun_osk_result,gaokun_osk_changed,now.osk,now.assistive);
            if(oskLock && n>0 && n<96) {
                // Count observed helper changes within one desktop only.
                // A process sighting does not establish keyboard visibility.
                if(!p[2] || !p[3])desktopAssist=0;
                else if(now.assistive==1) {
                    if(desktopAssist && desktopAssist!=now.assistPid)++assistChanges;
                    desktopAssist=now.assistPid;
                }
                snprintf(row+n,96-n," turns=%u",assistChanges);
            }
        }
        count+=gaokun_cover_sample(rows+count);
        gaokun_hid_stats(rows[count++],96);
        gaokun_cover_input_stats(rows[count++],96);
        if(cover)gaokun_trackpad_stats(rows[count++],96);
        if(cover)gaokun_cover_drain_stats(rows[count++],96);
        if(cover)gaokun_cover_wake_sample(rows[count++],96);
        displayStats(rows+count,now.wallpaper);
        count+=4;
        if(native_legacy_swap_rejected_count) {
            snprintf(rows[count++],96,"REJ s=%u,%u,%u,%u d=%u,%u,%u,%u o=%x/%x/%x sz=%ux%u",
                     native_legacy_rej_rects[0][0],native_legacy_rej_rects[0][1],
                     native_legacy_rej_rects[0][2],native_legacy_rej_rects[0][3],
                     native_legacy_rej_rects[1][0],native_legacy_rej_rects[1][1],
                     native_legacy_rej_rects[1][2],native_legacy_rej_rects[1][3],
                     native_legacy_rej_options[0],native_legacy_rej_options[1],native_legacy_rej_options[2],
                     native_legacy_rej_size[0],native_legacy_rej_size[1]);
        }
        // GopFramebuffer 2bb3503, gpuWrote: 32-bit cumulative wait, not GPU execution time.
        snprintf(rows[count++],96,"FENCE waits=%u sumUs=%u maxUs=%u over8=%u",
                  native_legacy_direct[9],native_legacy_direct[10],
                  native_legacy_direct[11],native_legacy_direct[13]);
#endif
#if GK3_NATIVE_TOUCH
        const auto get=GaokunTouchStats::get;
        snprintf(rows[count++],96,"DIGIT bus=%u bound=%u peak=%u palm=%u raw=%u bad=%u us=%u fw=%u",
            get(gTouch.bus),get(gTouch.bound),get(gTouch.peak),get(gTouch.palms),get(gTouch.rawOk),
            get(gTouch.checksum),get(gTouch.rawUs),get(gTouch.fwReset));
#endif
#if GK3_DISPLAY_IRQ
        count+=gaokun_display_sample(rows+count);
#endif
#if GK3_USB
        const bool displaying=p[0] && native_owner_data_stage==5 &&
            __atomic_load_n(&gk_scaled_frames,__ATOMIC_ACQUIRE);
        const bool desktop=displaying && p[2] && p[3];
#if GK3_MAIN
        // Never require Finder or Dock to unlock a LoginWindow session.
        // Keep the survey-only profile behind the existing desktop gate.
        const bool loginCover=displaying && p[1] && gaokun_cover_mode()!=0;
#endif
#if !GK3_USB_REPORT
        if(desktop)gaokun_usb_start();
#endif
        gaokun_usb_sample(rows[count++],96);
#endif
#if GK3_MAIN
        if(gpuStats)count+=gaokun_gpu_telemetry(rows+count,gpuDcvs);
        // The governor validates three consecutive samples and actual GMU
        // progress before starting. Never start it during boot or an NM fault.
        // The panel handshake is independent of the cover. Wait for the
        // one-shot DRV2 transaction to retire before allowing GMU votes.
        const bool coverReady=GaokunPanelMode::liveReady(cover,withCover,
            withCover && gkusb::coverHostReady());
        if(liveDcvs && desktop) {
            sawRotation=sawRotation || gaokun_rotation_active();
            if(coverReady)
                count+=gaokun_gpu_telemetry(rows+count,sawRotation);
        }
        if(flexSurvey && boMode>=4)
            count+=gaokun_idle_frames_sample(rows+count,desktop && sawRotation && coverReady,
                                            boMode==5 && queueTrial);
        if(queueTrial) {
            // Do not change LoginWindow or bootstrap. A kick already queued
            // when Finder exits drains once under the original family gate.
            using namespace gkswap;
            const bool allow=desktop && sawRotation && gaokun_rotation_active() && coverReady;
            __atomic_store_n(&gk_swap_stats[Enabled],uint64_t(allow),__ATOMIC_RELEASE);
            auto v=[](Counter c){return __atomic_load_n(&gk_swap_stats[c],__ATOMIC_RELAXED);};
            snprintf(rows[count++],96,"WSQ on=%u post=%u kick=%u merge=%u fall=%u",unsigned(allow),
                     unsigned(v(Posted)),unsigned(v(Kicked)),unsigned(v(Merged)),unsigned(v(Fallback)));
            snprintf(rows[count++],96,"WSQ delayUs=%llu runUs=%llu",
                     (unsigned long long)v(DelayUs),(unsigned long long)v(RunUs));
        }
        if(wifiProbe && !w4Rows)count+=gaokun_wifi_w1_rows(rows+count);
        if(se6 && surveyRows[0][0]) {
            memcpy(rows+count,surveyRows,sizeof(surveyRows));
            count+=2;
        }
        if(rateTrial && desktop && sawRotation) {
            if(!__atomic_load_n(&gSurveyDone,__ATOMIC_ACQUIRE)) {
                gaokun::ReadBus pins,left,right,fetch,mdssUb,dpuUb;
                GaokunDsiProbe::PanelSurvey panel{};
                GaokunDsiProbe::surveyDsiAndPanel(pins,left,right,panel);
                gAdoptPanel=adopt;
                if(gAdoptPanel && panel.idsValid &&
                   panel.vendor==GaokunDsiProbe::PanelVendor::Csot &&
                   panel.dsi0.mapped && panel.dsi1.mapped && enabled("gaokun-bl"))
                    gShortenLock=IOSimpleLockAlloc();
                GaokunDsiProbe::formatSurveyRow(panel,gRateSurvey[0],96);
                GaokunDsiProbe::fetchRow(fetch,gRateSurvey[1],96);
                GaokunDsiProbe::UbwcSurvey ubwc{};
                const bool mapped=GaokunDsiProbe::surveyUbwc(mdssUb,dpuUb,ubwc);
                if(packTrial) {
                    // ReadBus maps only existing read-only windows. CB0 output
                    // belongs to the GPU test, never substitute it for a DPU VA.
                    gaokun::dpu_ubwc_rot::Scanout<gaokun::ReadBus,gaokun::ReadBus> probe(mdssUb,dpuUb);
                    const bool ok=mapped && probe.preflight<false>(15,false);
                    constexpr auto span=gaokun::ubwc4::kGaokunLandscapeLayout.totalBytes16K;
                    constexpr auto gop=2*gaokun::packed::bytes;
                    static_assert(span>gop,"reassess DPU ownership before any switch");
                    snprintf(gRateSurvey[5],96,"DUBR pre=%u rc=%u hbb=%u need=%u gop=%u active=%u",
                             unsigned(ok),mapped ? unsigned(probe.lastError()) : 255u,
                             unsigned(probe.mdssHbb()),span/1024,gop/1024,unsigned(probe.active()));
                    gaokun_gpu_pack_sample(gRateSurvey[6]);
                    if(panelTrial)gaokun_gpu_trial_sample(gRateSurvey[7],true,ok && queueTrial && boMode==5);
                }
                GaokunDsiProbe::formatUbwcRow(ubwc,gRateSurvey[2],96);
                GaokunDsiProbe::formatVigRow(ubwc,gRateSurvey[4],96);
                GaokunDsiProbe::CarveoutSurvey carve{};
                GaokunDsiProbe::surveyCarveout(panel,
                    [](uint32_t pa) { return pmap_valid_page(static_cast<ppnum_t>(pa >> 14)) != 0; },
                    carve);
                GaokunDsiProbe::formatCarveoutRow(carve,gRateSurvey[3],96);
                __atomic_store_n(&gSurveyDone,1U,__ATOMIC_RELEASE);
            }
            // Publish the panel identity and IRQ guard before accepting any request.
            if(!gRuntimeRate.load() && get(gTouch.ready) && get(gTouch.bound) &&
               get(gTouch.bus)==3 && get(gTouch.rawOk)>=2 && (!gAdoptPanel || gShortenLock)) {
                gRuntimeRate.enable();
                gaokun_display_rate_changed();
            }
            if(gAdoptPanel)
                snprintf(rows[count++],96,"DE2 gate=%u state=%u tries=%u done=%u line=%u mask=%u",
                    unsigned(gShortenLock!=nullptr),get(gE2Status),get(gE2Attempts),get(gE2Done),
                    get(gE2Line),get(gE2Writes));
            (void)gaokun_scan_gate(false,false); // retire an idle final post
            const auto epoch=gRuntimeRate.changes();
            if(epoch!=rateEpoch) {cadence={}; rateEpoch=epoch;}
            snprintf(rows[count++],96,"DRATE hz=%u state=%u epoch=%u rc=%u",
                gRuntimeRate.hz(),gRuntimeRate.load(),epoch,get(gRuntimeRate.last));
            if(__atomic_load_n(&gSurveyDone,__ATOMIC_ACQUIRE)) {
                // Stay within the journal record budget. Rotate immutable
                // boot snapshots only, always retain live DPU/touch rows.
                if(panelTrial)gaokun_gpu_trial_sample(gRateSurvey[7],false,false);
                const bool imports=flexSurvey && GaokunPanelMode::imports(pairMode);
                const unsigned n=imports ? (GaokunPanelMode::postFence(pairMode)?10u:
                                             GaokunPanelMode::descriptor(pairMode)?9u:8u) :
                                   (packTrial && flexSurvey ? (panelTrial ? 8u : 7u) : 5u);
                const unsigned snapshot=flexSurvey ? surveyTurn++%n : 0;
                if(imports && snapshot>=5)gaokun_gpu_import_sample(gRateSurvey[snapshot],snapshot);
                for(unsigned i=0;i<n;i++)
                    if((!flexSurvey || i==snapshot) && gRateSurvey[i][0])
                        memcpy(rows[count++],gRateSurvey[i],sizeof(gRateSurvey[i]));
                snprintf(rows[count++],96,"DTR stage=%u low=%u tries=%u probe=%u arm=%u blank=%u",
                         get(gTouch.rateRecovery),get(gTouch.ratePending),get(gTouch.rateAttempts),
                         get(gTouch.rateProbe),get(gTouch.rateArm),get(gTouch.rateBlank));
            }
            // The runtime path intentionally sends no scan-rate mailbox command.
            if(get(gTouch.rateCmd) || get(gTouch.rateRecovery))
                snprintf(rows[count++],96,"DTS cmd=%u ok=%u zero=%u hdr=%u torn=%u err=%u",
                    get(gTouch.rateCmd),get(gTouch.rateOk),get(gTouch.rateZero),
                    get(gTouch.rateHeader),get(gTouch.rateTorn),get(gTouch.rateError));
            if(const auto us=get(gTouch.rateWindowUs))
                snprintf(rows[count++],96,"DSW us=%u a=%u b=%u fetch=%u",
                         us,get(gTouch.rateLeft),get(gTouch.rateRight),get(gTouch.rateFetch));
            if(gRuntimeRate.hz() && cadence.samples<cadence.maxSamples) {
                gaokun::ReadBus counters;
                if(cadence.sample(counters,[] {
                    uint64_t ns=0;
                    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
                    return ns/1000ULL;
                },rows[count],96) && epoch==gRuntimeRate.changes())++count;
            }
        }
        if(dpuProbe && dpuRows[0][0]) {
            const unsigned n=dpuRows[6][0]?7U:(dpuRows[5][0]?6U:5U);
            memcpy(rows+count,dpuRows,n*sizeof(dpuRows[0]));
            count+=n;
            // Never mix post-restore counters into the original 120 Hz interval.
            if(__atomic_load_n(&gPanelRestored,__ATOMIC_ACQUIRE)) {
                memcpy(rows[count++],gPanelRestore,sizeof(gPanelRestore));
            } else if(measureDpu && desktop && cadence.samples<cadence.maxSamples) {
                gaokun::ReadBus counters;
                if(cadence.sample(counters,[] {
                    uint64_t ns=0;
                    absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
                    return ns/1000ULL;
                },rows[count],96))++count;
            } else if(!desktop)cadence.havePrevious=false;
        }
        if(btSurvey || usbcSurvey) {
            for(unsigned i=0;i<3;++i) {
                if(!periphRows[i][0])continue;
                memcpy(rows[count],periphRows[i],sizeof(periphRows[i]));
                ++count;
            }
        }
        if(portCheck) for(auto &port:portRows) {
            if(port[0])memcpy(rows[count++],port,96);
        }
        if(audioPlan.emit() && audioRows[0][0]) {
            memcpy(rows[count],audioRows[0],sizeof(audioRows[0]));
            ++count;
        }
        if(frameTrace) {
            const unsigned tn=gaokun_frame_trace_sample(traceRows);
            for(unsigned i=0;i<tn && i<4U;++i) {
                if(!traceRows[i][0])continue;
                memcpy(rows[count],traceRows[i],sizeof(traceRows[i]));
                ++count;
            }
        }
#endif
        if(count>sizeof(rows)/sizeof(rows[0]))count=sizeof(rows)/sizeof(rows[0]);
        gaokun_log_tick(rows,count);
#if GK3_MAIN
        if(!keyboardStarted && (loginCover || desktop)) {
            keyboardStarted=true;
            if(enabled("gaokun-buttons") || enabled("gaokun-cover")) {
                if(gaokun_input_init())gaokun_buttons_probe();
                else IOLog("GK3Cover: HID class initialization failed\n");
            }
        }
        if(dpuProbe && !dpuDone) {
            // #48940: switching before HX83121A initialization left login
            // without a usable first frame. Keep firmware timing until the
            // desktop and a bound, working hardware SPI device both exist.
            if(dpu120) {
                const bool req = desktop && get(gTouch.ready) && get(gTouch.bound) &&
                                 get(gTouch.bus)==3 && get(gTouch.rawOk)>=2;
                const bool changed = gPanelHandoff.request(req);
#if GK3_SPI
                if(changed && req) gaokun_touch_wake_waiter();
#else
                (void)changed;
#endif
            }
            const bool switched=dpu120 && gPanelHandoff.done();
            if(desktop && (!dpu120 || switched)) {
                dpuDone=true;
                measureDpu=surveyDpu(dpuRows,switched,mdssRoute && !cover);
            }
        }
        if(wifiProbe && wifiStart.take(wifiMode,wifiEarly,displaying,p[1]!=0,desktop)) {
            if(wifiEarly)IOLog("GK3WIFI early desktop=%u\n",unsigned(desktop));
            gaokun_wifi_w1_probe();
        }
#if GK3_IRIS_VT
        // Data mounted, WindowServer scanning out and AGX registered.
        // Existing processes may cache VT availability on first use.
        if (displaying && gaokun_desktop_live()) gaokun_vt_boot_start();
#endif
        if(desktop && !launched) {
            launched=true;
            if(se6)surveySpi(surveyRows,se6Mode);
            if(portCheck)externalPorts(portRows,portReset);
            if(btSurvey || usbcSurvey) surveyPeripherals(periphRows,btSurveyMode,usbcSurvey);
            gaokun_parallel_start();
            gaokun_backlight_probe();
            gaokun_ec_battery_probe();
            gaokun_hid_sensors_start();
            gaokun_video_probe();
        }
        if (desktop) {
            gaokun_slpi_als_poll_start();
        }
#endif
#if GK3_MAIN
        // The historical three-controller survey includes MP. The opt-in
        // owner and external-only handoff must never launch that worker.
        if(!externalOnly && (desktop || loginCover))gaokun_usb_start();
#elif GK3_USB_REPORT
        if(desktop)gaokun_usb_start();
#endif
        if (!inputs && p[0] && native_owner_data_stage==5) {
            inputs=true;
            gaokun_touch_start();
        }
        IOSleep(2000);
    }
}
}
#if GK3_MAIN
extern "C" unsigned gaokun_pulse_present(unsigned (*)(void *,bool (*)(void)),void *);
extern "C" unsigned gaokun_pulse_display(bool,bool);
extern "C" bool gaokun_park_wait(void);
extern "C" void gaokun_panel_park(bool);
extern "C" unsigned gaokun_pulse_display(bool pulse,bool park) {
    using namespace GaokunDpuPulse;
    if(!gaokun_desktop_live())return Panel;
    auto *root=IOService::getPMRootDomain();
    auto *obj=root ? root->copyProperty("System Capabilities") : nullptr;
    auto *num=OSDynamicCast(OSNumber,obj);
    const bool awake=num && num->unsigned32BitValue()==15;
    OSSafeReleaseNULL(obj);
    if(!awake)return Panel;
    struct PulseBus : DpuRwBus {
        bool execute=false,hold=false;
        uint64_t us() const {
            uint64_t ns=0;
            absolutetime_to_nanoseconds(mach_absolute_time(),&ns);
            return ns/1000;
        }
        void waitMs() const { IOSleep(1); }
        void master(bool on) {
            regs[GaokunDpuPulse::enable/4]=unsigned(on);
            __asm__ volatile("dsb sy" ::: "memory");
        }
        void commitInterfaces() {
            write(kCtlBase+GaokunDpuRefresh::kCtlIntfFlushOff,6);
            write(kCtlBase+GaokunDpuRefresh::kCtlFlushOff,GaokunDpuRefresh::kCtlFlushIntfBit);
            __asm__ volatile("dsb sy" ::: "memory");
        }
    } bus;
    bus.execute=pulse;
    bus.hold=park;
    if(!bus.map(kDpu0Base,kDpu0Len) ||
       (bus.window->getMapOptions() & kIOMapCacheMask)!=kIOMapInhibitCache ||
       (bus.window->getMapOptions() & kIOMapReadOnly))return Map;
    if(!gaokun_dark_panel(true))return Panel;
    if(park)gaokun_panel_park(true);
    const auto result=gaokun_pulse_present([](void *ptr,bool (*held)(void))->unsigned {
        auto &b=*static_cast<PulseBus *>(ptr);
        auto eligible=[&]() { return !gRuntimeRate.pending() && held(); };
        if(!eligible())return Mode;
        return GaokunDpuPulse::run(b,eligible,b.execute,[&]() {
            if(!b.hold)return Restored;
            return eligible() && gaokun_park_wait() ? Resumed : Cancelled;
        });
    },&bus);
    if(park)gaokun_panel_park(false);
    else gaokun_dark_panel(false);
    return result;
}

// Lease CTL0 via gaokun_scan_gate ONLY across VBlank timing register writes (<20 ms),
// never across the 50 ms frame counter window or Himax postScan reprobe.
static bool applyRuntimeRate(bool loss,bool (*postScan)(void *),void *context) {
    const auto next=gRuntimeRate.claim(loss);
    bool restored=false;
    if(next) {
        // Raise MC0 display scanout floor BEFORE switching DPU/DSI clocks up to 120 Hz
        // (zero locks held; no-op when Step 2 MC0/SH0 unlock is inactive).
        // Abort before any panel lease or DPU/DSI write if the bandwidth raise fails.
        if(next==120) {
            const int rscRc = gaokun_rsc_notify_panel_hz(120u);
            if(rscRc != 0) {
                gRuntimeRate.complete(60u,7u);
                gaokun_display_rate_changed();
                IOLog("GK3Rate: target=120 hz=60 result=rsc-floor-err rc=%d\n",rscRc);
                return false;
            }
        }
        // Serialize R35 backlight packets against both directions of a
        // bonded modeset. This is a sleeping lock, separate from CTL0.
        if(gAdoptPanel && (!gShortenLock || !gaokun_panel_lease(true))) {
            // Separate a missing DSI lease from DPU geometry rejection.
            gRuntimeRate.complete(180-next,6);
            gaokun_display_rate_changed();
            if(next==120)(void)gaokun_rsc_notify_panel_hz(60u);
            return false;
        }
        auto timingGate=[](bool acquire,void *)->bool {
            if(!acquire)return gaokun_scan_gate(true,true);
            for(unsigned tries=80;tries;--tries) {
                if(gaokun_scan_gate(true,false))return true;
                IOSleep(1);
            }
            return false;
        };
        gaokun::ReadBus mdss;
        DpuRwBus dpu,dsi0,dsi1;
        GaokunDpuRefresh::SwitchReport rep{};
        const char *result=nullptr;
        unsigned applied=180-next, code=1; // rejected before programming
        if(next==120 && postScan && !gPanelTiming.armed && !loss) {
            GaokunDpuProbe::Survey s{};
            // Measure both counters *inside* postScan, even if the touch
            // fail-safe restores 60 before the next 2 s journal sample.
            struct Window {DpuRwBus &dpu; bool (*sample)(void *); void *arg;} window{dpu,postScan,context};
            GaokunTouchStats::set(gTouch.rateWindowUs,0);
            auto measure=[](void *arg) {
                using namespace GaokunDpuProbe;
                auto &w=*static_cast<Window *>(arg);
                Scan first{},last{};
                const auto offset=GaokunDpuRefresh::kIntfProgFetchOff;
                const auto a=w.dpu.read(kIntf1Base+offset),b=w.dpu.read(kIntf2Base+offset);
                const bool initial=readScan(w.dpu,first);
                const uint64_t start=mach_absolute_time();
                const bool ok=w.sample(w.arg);
                const uint64_t ticks=mach_absolute_time()-start;
                if(initial && readScan(w.dpu,last) && first.activeMask==3 && last.activeMask==3) {
                    uint64_t ns=0;
                    absolutetime_to_nanoseconds(ticks,&ns);
                    if(ns>=1000 && ns/1000<=UINT32_MAX) {
                        GaokunTouchStats::set(gTouch.rateLeft,last.master-first.master);
                        GaokunTouchStats::set(gTouch.rateRight,last.secondary-first.secondary);
                        GaokunTouchStats::set(gTouch.rateFetch,a==b && a!=UINT32_MAX?a:0);
                        GaokunTouchStats::set(gTouch.rateWindowUs,unsigned(ns/1000));
                    }
                }
                return ok;
            };
            IOInterruptState saved{};
            GaokunDpuRefresh::Retiming ops{&saved,
                [](void *) {
                    GaokunPanelRate::Report panel{GaokunPanelRate::NotEligible};
                    const bool success=gaokun_panel_adopt(&panel);
                    GaokunTouchStats::set(gE2Attempts,panel.attempts);
                    GaokunTouchStats::set(gE2Done,panel.done);
                    GaokunTouchStats::set(gE2Status,panel.status);
                    return success;
                },
                [](void *ptr,bool enter) {
                    auto &old=*static_cast<IOInterruptState *>(ptr);
                    if(enter)old=IOSimpleLockLockDisableInterrupt(gShortenLock);
                    else IOSimpleLockUnlockEnableInterrupt(gShortenLock,old);
                }};
            result=GaokunDpuRefresh::switchTo120Hz(mdss,dpu,dsi0,dsi1,s,rep,
                                                   measure,&window,&gPanelTiming,
                                                   timingGate,nullptr,gAdoptPanel?&ops:nullptr);
            if(gAdoptPanel) {
                GaokunTouchStats::set(gE2Line,rep.activeLine);
                GaokunTouchStats::set(gE2Writes,rep.writesMask);
            }
            if(rep.rollbackBlocked) {
                // A verified latch retains a receipt for the normal late-loss
                // path. Otherwise report unknown and block additional changes.
                applied=gPanelTiming.armed ? 120u : 0u;
                code=5;
            } else if(gPanelTiming.armed){applied=120;code=0;}
            else if(rep.rolledBack){applied=rep.rollbackVerified?60:0;code=applied?2:3;}
        } else if(next==60 && gPanelTiming.armed) {
            result=GaokunDpuRefresh::restoreOnTouchLoss(mdss,dpu,dsi0,dsi1,gPanelTiming,rep,
                                                        timingGate,nullptr);
            restored=rep.rollbackVerified;
            if(restored){applied=60;code=loss?4:0;}
            else if(rep.rolledBack){applied=0;code=3;}
        }
        if(gAdoptPanel)(void)gaokun_panel_lease(false);
        char fetchLog[96]{};
        {
            gaokun::ReadBus fetchAfter;
            GaokunDsiProbe::fetchRow(fetchAfter,fetchLog,sizeof(fetchLog));
        }
        gRuntimeRate.complete(applied,code);
        gaokun_display_rate_changed();
        // Lower MC0 display scanout floor strictly AFTER DPU/DSI clocks are confirmed at 60 Hz
        // (covers both 120->60 downscale and failed 60->120 rollback; retains 120 floor if unknown).
        if(applied==60)(void)gaokun_rsc_notify_panel_hz(60u);
        IOLog("GK3Rate: target=%u hz=%u result=%s rc=%u w=%x %s\n",
              next,applied,result?result:"no-receipt",code,unsigned(rep.writesMask),fetchLog);
    }
    return restored;
}
// Called only by the SPI owner on a checked idle frame. The session thread
// reads the published report later and never owns the touch bus.
void gaokun_refresh_idle(bool (*postScan)(void *),void *context) {
    if(gRuntimeRate.pending()) {
        (void)applyRuntimeRate(false,postScan,context);
        return;
    }
    const int rscRc = gaokun_rsc_notify_panel_hz(120u);
    if(rscRc != 0) {
        snprintf(gPanelHandoff.result,sizeof(gPanelHandoff.result),
                 "DPU3 end=rsc-floor rc=%d hz=60",rscRc);
        IOLog("GK3Touch: %s\n",gPanelHandoff.result);
        gPanelHandoff.finish(true);
        return;
    }
    gaokun::ReadBus mdss;
    DpuRwBus dpu,dsi0,dsi1;
    GaokunDpuProbe::Survey s{};
    GaokunDpuRefresh::SwitchReport rep{};
    const char *sw=GaokunDpuRefresh::switchTo120Hz(mdss,dpu,dsi0,dsi1,s,rep,postScan,context,&gPanelTiming);
    if(!gPanelTiming.armed && (rep.writesMask==0 || (rep.rolledBack && rep.rollbackVerified)))
        (void)gaokun_rsc_notify_panel_hz(60u);
    GaokunDpuRefresh::formatRow(sw,rep,gPanelHandoff.result,sizeof(gPanelHandoff.result));
    IOLog("GK3Touch: %s\n",gPanelHandoff.result);
    gPanelHandoff.finish(!rep.rolledBack || rep.rollbackVerified);
}
// Same SPI worker, after the Linux frame error threshold, never in an IRQ.
bool gaokun_refresh_lost_touch() {
    if(gRuntimeRate.hz()==120)return applyRuntimeRate(true,nullptr,nullptr);
    if(!gPanelTiming.armed)return false;
    gaokun::ReadBus mdss;
    DpuRwBus dpu,dsi0,dsi1;
    GaokunDpuRefresh::SwitchReport rep{};
    auto state=GaokunDpuRefresh::restoreOnTouchLoss(mdss,dpu,dsi0,dsi1,gPanelTiming,rep);
    IOLog("GK3Touch: late restore %s\n",state);
    if(rep.rolledBack) {
        snprintf(gPanelRestore,sizeof(gPanelRestore),
                 "DPU3R end=%s vt=%u/%u dsi=%u/%u rb=1/%u",state,rep.vtotalAfter,
                 rep.intf2VtotalAfter,rep.dsi0.vtotal,rep.dsi1.vtotal,unsigned(rep.rollbackVerified));
        __atomic_store_n(&gPanelRestored,1u,__ATOMIC_RELEASE);
    }
    return rep.rollbackVerified;
}
extern "C" void gaokun_wallpaper_exit(const char *name,int status) {
    if(!wallpaper(name))return;
    __atomic_fetch_add(&wallExits,1u,__ATOMIC_RELAXED);
    if(status)__atomic_fetch_add(&wallErrors,1u,__ATOMIC_RELAXED);
}
extern "C" void gaokun_wallpaper_denied(const char *name) {
    if(wallpaper(name))__atomic_fetch_add(&wallDenied,1u,__ATOMIC_RELAXED);
}
#endif
extern "C" void gaokun_session_start(void) {
#if GK3_MAIN
    gaokun_speaker_start();
    gaokun_slpi_start();
    gaokun_cdsp_start();
    gaokun_llcc_start();
#endif
    unsigned enabled=0;
    if (!GK_BOOT_ARG("gaokun-log",&enabled,sizeof(enabled)) || enabled!=1) return;
    // Periodic telemetry/journal housekeeping: BASEPRI_UTILITY (20 -> TH_BUCKET_SHARE_UT -> E-core).
    thread_t t=nullptr;
    if (kernel_thread_start_priority(run,nullptr,kGaokunPriUtility,&t)==KERN_SUCCESS) thread_deallocate(t);
}
