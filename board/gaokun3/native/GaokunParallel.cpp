// SPDX-License-Identifier: BSD-2-Clause-Patent
// D37 #5331/#5799: sleepable callers, large linear surfaces, a single
// display. Reuse the board NVMe worker's IOLock sleep/wake convention.
#include "GaokunBootArgs.h"
#include "GaokunThreadPrio.h"
#include "../display/GaokunParallel.h"
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <kern/cpu_data.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
extern "C" void gaokun_parallel_start(void);
extern "C" void gaokun_parallel_sample(char *,size_t);
extern "C" bool gaokun_perproc_active(void);
namespace {
struct Job {
    GaokunSlice fn;
    void *ctx;
    unsigned count,next,assisted;
};
struct Pool {
    IOLock *lock;
    Job *job;
    unsigned active,epoch;
    bool busy;
};
Pool pool{};
unsigned flags,workers,calls[GkPhases],helped[GkPhases],overlap;
bool allowPerProcImport=true;
unsigned get(unsigned &x) {return __atomic_load_n(&x,__ATOMIC_RELAXED);}
void bump(unsigned &x) {__atomic_add_fetch(&x,1u,__ATOMIC_RELAXED);}
// No access to the GPU lock, the display work loop or another operation's
// memory. The caller participates, so progress never needs a sleeping helper.
void take(Job &job,bool helper) {
    bool used=false;
    while(true) {
        unsigned i=__atomic_fetch_add(&job.next,1u,__ATOMIC_RELAXED);
        if(i>=job.count)break;
        job.fn(job.ctx,i);
        used=true;
    }
    // Finish all device stores or cache maintenance on the issuing CPU.
    __asm__ volatile("dsb sy" ::: "memory");
    if(used && helper)bump(job.assisted);
}
void worker(void *,wait_result_t) {
    thread_set_thread_name(current_thread(),"gaokun-frame");
    IOLockLock(pool.lock);
    unsigned seen=0;
    for(;;) {
        while(!pool.job || seen==pool.epoch)
            IOLockSleep(pool.lock,&pool.job,THREAD_UNINT);
        seen=pool.epoch;
        Job *job=pool.job;
        ++pool.active;
        IOLockUnlock(pool.lock);
        take(*job,true);
        IOLockLock(pool.lock);
        if(!--pool.active && !pool.job)IOLockWakeup(pool.lock,&pool.active,true);
    }
}
}
extern "C" void gaokun_parallel_start(void) {
    if(pool.lock)return;
    unsigned parPerProc=1u;
    PE_parse_boot_argn("gk-par-perproc",&parPerProc,sizeof(parPerProc));
    __atomic_store_n(&allowPerProcImport,parPerProc!=0u,__ATOMIC_RELEASE);
    unsigned display=0,imports=0;
    PE_parse_boot_argn("gaokun-parallel-present",&display,sizeof(display));
    PE_parse_boot_argn("gaokun-parallel-cache",&imports,sizeof(imports));
    // A stale D38 menu may still ask for parallel presentation. Only
    // disjoint cache ranges may be processed by worker threads.
    // #33982: live rotation owns the workers at boot. Only BO5 can lend
    // them to imports after the desktop and rotation gates open.
    unsigned native=0;
    GK_BOOT_ARG("gaokun-nm",&native,sizeof(native));
    const unsigned mask=(native==5 || native==6) ? gkLiveMask :
        (display==1?(1u<<GkFlush):0u)|(imports==1?(1u<<GkImport):0u);
    if(!mask)return;
    pool.lock=IOLockAlloc();
    if(!pool.lock)return;
    // Keep helper threads at BASEPRI_USER_INITIATED (37 -> TH_BUCKET_SHARE_IN),
    // below BASEPRI_FOREGROUND (47) and WindowServer (63), so UI threads can
    // always preempt helpers; the caller participates lock-free in take().
    for(unsigned i=0;i<3;i++) {
        thread_t t=nullptr;
        if(kernel_thread_start_priority(worker,nullptr,kGaokunPriFrameWorker,&t)!=KERN_SUCCESS)break;
        thread_deallocate(t);
        ++workers;
    }
    if(workers)__atomic_store_n(&flags,mask,__ATOMIC_RELEASE);
}
extern "C" bool gaokun_parallel_frame_imports(bool ready) {
    // Only the session sampler changes this bit. Never enable an unstarted
    // pool. A job already claimed still joins all workers before returning.
    const unsigned old=__atomic_load_n(&flags,__ATOMIC_ACQUIRE);
    if((old&~gkImportMask)!=gkLiveMask)return false;
    __atomic_store_n(&flags,ready ? gkLiveMask|gkImportMask : gkLiveMask,__ATOMIC_RELEASE);
    return ready;
}
extern "C" bool gaokun_parallel_import_range(unsigned long long off,unsigned long long bytes) {
    const unsigned f=__atomic_load_n(&flags,__ATOMIC_ACQUIRE);
    if(!(f&gkImportMask))return false;
    const bool allow=__atomic_load_n(&allowPerProcImport,__ATOMIC_ACQUIRE);
    return gaokunImportRange(f,off,bytes,allow ? false : gaokun_perproc_active(),allow);
}
extern "C" bool gaokun_parallel_run(unsigned phase,unsigned count,GaokunSlice fn,void *ctx) {
    const unsigned f=__atomic_load_n(&flags,__ATOMIC_ACQUIRE);
    if(phase>=GkPhases || !(f&(1u<<phase)) ||
       count<gkParallelMinSlices || count>gkParallelMaxSlices || !fn || !ctx ||
       !preemption_enabled() || !ml_get_interrupts_enabled() || ml_at_interrupt_context())
        return false;
    if(phase==GkImport && !__atomic_load_n(&allowPerProcImport,__ATOMIC_ACQUIRE) &&
       gaokun_perproc_active())
        return false;
    if(!IOLockTryLock(pool.lock)){bump(overlap);return false;}
    if(pool.busy){IOLockUnlock(pool.lock);bump(overlap);return false;}
    Job job{fn,ctx,count,0,0};
    pool.busy=true;
    ++pool.epoch;
    pool.job=&job;
    IOLockWakeup(pool.lock,&pool.job,false);
    IOLockUnlock(pool.lock);
    take(job,false);
    IOLockLock(pool.lock);
    // Close new claims first. Join only helpers that acquired this job.
    pool.job=nullptr;
    while(pool.active)IOLockSleep(pool.lock,&pool.active,THREAD_UNINT);
    pool.busy=false;
    IOLockUnlock(pool.lock);
    bump(calls[phase]);
    if(get(job.assisted))bump(helped[phase]);
    return true;
}
extern "C" void gaokun_acquire_sample(unsigned *,unsigned *);
extern "C" void gaokun_acquire_sample(unsigned *assisted,unsigned *total) {
    *assisted=get(helped[GkAcquire]);
    *total=get(calls[GkAcquire]);
}
extern "C" void gaokun_parallel_sample(char *s,size_t n) {
    snprintf(s,n,"PAR mask=%u n=%u flush=%u/%u rot=%u/%u imp=%u/%u busy=%u pp=%u",
             __atomic_load_n(&flags,__ATOMIC_ACQUIRE),workers,
             get(helped[0]),get(calls[0]),get(helped[1]),get(calls[1]),
             get(helped[2]),get(calls[2]),get(overlap),
             unsigned(__atomic_load_n(&allowPerProcImport,__ATOMIC_ACQUIRE)));
}
