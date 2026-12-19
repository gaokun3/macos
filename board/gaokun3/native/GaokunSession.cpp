// SPDX-License-Identifier: BSD-2-Clause-Patent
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
#include "../display/GaokunScanout.h"
#include "GaokunGeniSpi.h"
#include "GaokunReadBus.h"
GaokunScanout gkScanout{};
#endif
extern "C" {
void gaokun_log_tick(char (*)[96],unsigned);
void gaokun_session_start(void);
#if GK3_USB
void gaokun_usb_start(void);
void gaokun_usb_sample(char *,size_t);
#endif
void gaokun_gpu_sample(char (*)[96]);
#if GK3_MAIN
extern volatile int gaokun_osk_result;
extern volatile unsigned gaokun_osk_mode,gaokun_osk_changed;
void gaokun_backlight_probe(void);
void gaokun_ec_battery_probe(void);
void gaokun_buttons_probe(void);
bool gaokun_input_init(void);
void gaokun_bl_stats(char *,size_t);
void gaokun_ec_stats(char *,size_t);
void gaokun_btn_stats(char *,size_t);
void gaokun_hid_stats(char *,size_t);
void gaokun_cover_input_stats(char *,size_t);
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
unsigned gaokun_gpu_telemetry(char (*)[96],bool);
void gaokun_wifi_w1_probe(void);
unsigned gaokun_wifi_w1_rows(char (*)[96]);
void gaokun_pmap_window(unsigned,uint64_t,uint64_t,uint64_t,unsigned,bool);
#endif
#if GK3_DISPLAY_IRQ
void gaokun_display_sample(char *,size_t);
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
// Run exactly once after the first desktop. The read-only bus has no
// write, pinmux or DMA methods, so transfer templates cannot use it.
static void surveySpi(char (*rows)[96]) {
    gaokun::ReadBus gcc,wrapper,se;
    GaokunGeniSpi::Info info{};
    uint32_t halted=0;
    const char *result=GaokunGeniSpi::survey(gcc,wrapper,se,info,halted);
    snprintf(rows[0],96,"SPI6 end=%s halt=%x hw=%x fw=%x proto=%u",result,halted,
             info.qupHwVer,info.fwRev,info.protocol);
    snprintf(rows[1],96,"SPI6 if=%x state=%x dma=%x depth=%u bits=%u",info.ifDisable,
             info.geniStatus,info.dmaModeEn,info.txFifoDepth,info.fifoWidthBits);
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
    bool launched=false, keyboardStarted=false;
    auto enabled=[](const char *key) {
        unsigned v=0;
        return PE_parse_boot_argn(key,&v,sizeof(v)) && v==1;
    };
    const bool oskLock=enabled("gaokun-osk-lock");
    const bool gpuStats=enabled("gaokun-gpu-stats");
    const bool gpuDcvs=gpuStats && enabled("gaokun-gpu-dcvs");
    unsigned wifiMode=0;
    const bool wifiProbe=PE_parse_boot_argn("gaokun-wifi",&wifiMode,sizeof(wifiMode)) &&
        (wifiMode==1 || wifiMode==2);
    const bool se6=enabled("gaokun-se6-probe") && !enabled("gaokun-touch-spi");
    static char surveyRows[2][96];
    unsigned assistChanges=0;
    int desktopAssist=0;
#endif
    gaokun_perf_start();
    for (;;) {
        Sample now{};
        proc_iterate(1,visit,&now,nullptr,nullptr);
        // This worker owns the snapshot until the synchronous journal write.
        // Keep its growable telemetry off the kernel thread stack.
        // Base + mainline, digitizer, panel IRQ, USB, A1, A2b and W1.
        static char rows[19+23+3+4+4+4+1+2+3][96];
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
        for (unsigned i=0;i<10;++i)
            if (p[i]!=previous.pid[i]) IOLog("GK3Session: %s pid %d -> %d\n",names[i],previous.pid[i],p[i]);
        previous=now;
        gaokun_perf_sample(rows+6);
        gaokun_gpu_sample(rows+12);
        unsigned count=19;
#if GK3_MAIN
        gaokun_parallel_sample(rows[count++],96);
        count+=gaokun_gpu_cost_sample(rows+count);
        gaokun_bl_stats(rows[count++],96);
        gaokun_ec_stats(rows[count++],96);
        gaokun_btn_stats(rows[count++],96);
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
        gaokun_display_sample(rows[count++],96);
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
        if(wifiProbe)count+=gaokun_wifi_w1_rows(rows+count);
        if(se6 && surveyRows[0][0]) {
            memcpy(rows+count,surveyRows,sizeof(surveyRows));
            count+=2;
        }
#endif
        gaokun_log_tick(rows,count);
#if GK3_MAIN
        if(!keyboardStarted && (loginCover || desktop)) {
            keyboardStarted=true;
            if(enabled("gaokun-buttons") || enabled("gaokun-cover")) {
                if(gaokun_input_init())gaokun_buttons_probe();
                else IOLog("GK3Cover: HID class initialization failed\n");
            }
        }
        if(desktop && !launched) {
            launched=true;
            if(wifiProbe)gaokun_wifi_w1_probe();
            if(se6)surveySpi(surveyRows);
            gaokun_parallel_start();
            gaokun_backlight_probe();
            gaokun_ec_battery_probe();
        }
#endif
#if GK3_MAIN
        if(desktop || loginCover)gaokun_usb_start();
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
    unsigned enabled=0;
    if (!PE_parse_boot_argn("gaokun-log",&enabled,sizeof(enabled)) || enabled!=1) return;
    thread_t t=nullptr;
    if (kernel_thread_start(run,nullptr,&t)==KERN_SUCCESS) thread_deallocate(t);
}
