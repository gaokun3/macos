// SPDX-License-Identifier: BSD-2-Clause-Patent
// The arm64e.kernel final link resolves weak imports too. The bring-up
// build has no direct DPU scanout or GPU queue provider. Never synthesize
// fence completion, a device address, or an authenticated root.
#include "../native/GaokunBootArgs.h"
#include <IOKit/IOLib.h>
#include <sys/types.h>
#include <sys/param.h>
#include <pexpert/pexpert.h>

struct NativeAdrenoSurfaceFenceInfo;

extern "C" {
#if !GK3_MAIN
void (*arm64_platform_sleep_hook)(boolean_t) = nullptr;
#endif
#if !GK3_VERIFIED_VM
volatile int native_owner_root_accepted = 0;
volatile dev_t native_owner_root_mount_device = NODEV;
#endif
volatile uint32_t native_ufs_dpu_state = 0;
uint32_t native_ufs_dpu_map(unsigned,const uint64_t *,unsigned) { return 0; }

#if !GK3_DEVICE
bool native_adreno_fences(uint32_t *,uint32_t *) { return false; }
bool native_adreno_fences_detail(uint32_t *,uint32_t *,uint32_t *) { return false; }
#endif
bool native_adreno_surface_fence(uint64_t,uint64_t,uint64_t,NativeAdrenoSurfaceFenceInfo *) { return false; }
#if !GK3_DISPLAY_IRQ
void native_adreno_register_display_wake(void (*callback)(void *),void *) {
    if (callback) IOLog("Gaokun3: hardware display wake unavailable in offline mode\n");
}
void native_adreno_arm_display_watch(uint32_t,uint32_t,uint32_t,bool) {
    IOLog("Gaokun3: display watch unavailable in offline mode\n");
}
void native_adreno_disarm_display_watch(void) {}
#endif

volatile unsigned long long gaokun_gpu_events[256];
int native_gpu_trace_enabled(void) {
    unsigned enabled=0;
    return PE_parse_boot_argn("gaokun-trace",&enabled,sizeof(enabled)) && enabled==1;
}
void native_gpu_trace_record(uint32_t event,uint32_t,const uint64_t *,uint32_t) {
    if(event<256)__atomic_fetch_add(gaokun_gpu_events+event,1ULL,__ATOMIC_RELAXED);
}
#if GK3_MAIN
void gaokun_wallpaper_exit(const char *,int);
#endif
void native_exit_trace(int pid,const char *name,int status) {
#if GK3_MAIN
    gaokun_wallpaper_exit(name,status);
#endif
    unsigned enabled=0;
    if (status && PE_parse_boot_argn("exec-log",&enabled,sizeof(enabled)) && enabled==1) {
        IOLog("Gaokun3: exit pid=%d name=%.16s status=%#x\n",pid,name?name:"?",status);
    }
}
}
