// SPDX-License-Identifier: BSD-2-Clause-Patent
// Follow UniXNU-sheng/package/BootReset.c's platform callback registration.
// Use the pinned BootPower dispatch table, without sheng's PMIC windows.
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSData.h>
#include "BootPower.h"

extern "C" void gaokun_power_install(void);
extern "C" void gaokun_log_transition(const char *);

namespace {
bool canOff,canRestart;
int32_t firmware(uint32_t function,uint32_t argument) {
    register uint64_t x0 __asm__("x0")=function;
    register uint64_t x1 __asm__("x1")=argument;
    register uint64_t x2 __asm__("x2")=0, x3 __asm__("x3")=0;
    __asm__ volatile("dsb sy\n\tsmc #0" : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3)
        :: "cc","memory","x4","x5","x6","x7","x8","x9","x10","x11","x12",
           "x13","x14","x15","x16","x17");
    return static_cast<int32_t>(x0);
}
int transition(uint32_t function) {
    if(function!=BootPowerOff && function!=BootPowerReset)return -1;
    gaokun_log_transition(function==BootPowerOff?"system-off":"system-reset");
    // Successful firmware transitions do not return. Leave XNU's existing
    // shutdown watchdog in place for a rejected or stalled transition.
    const int rc=firmware(function,0);
    IOLog("GK3Power: firmware returned function=%x rc=%d\n",function,rc);
    gaokun_log_transition("firmware-returned");
    return -1;
}
int haltRestart(unsigned type) {
    // Respect the original panic policy. Only serve an explicit, normal
    // halt or restart after XNU completes the platform notifications.
    if(type!=kPEHaltCPU && type!=kPEUPSDelayHaltCPU && type!=kPERestartCPU)return 0;
    return boot_power_dispatch(type,canOff,canRestart,transition);
}
}
extern "C" void gaokun_power_install(void) {
    auto *node=IORegistryEntry::fromPath("/psci",gIODTPlane);
    auto *method=node?OSDynamicCast(OSData,node->getProperty("method")):nullptr;
    bool smc=method && method->getLength()==4 && !memcmp(method->getBytesNoCopy(),"smc",4);
    OSSafeReleaseNULL(node);
    if(!smc) {IOLog("GK3Power: no PSCI SMC conduit\n");return;}
    constexpr uint32_t features=0x8400000au;
    canOff=firmware(features,BootPowerOff)>=0;
    canRestart=firmware(features,BootPowerReset)>=0;
    int (*empty)(unsigned)=nullptr;
    bool installed=(canOff || canRestart) &&
        __atomic_compare_exchange_n(&PE_halt_restart,&empty,&haltRestart,false,__ATOMIC_ACQ_REL,__ATOMIC_ACQUIRE);
    IOLog("GK3Power: installed=%u off=%u restart=%u\n",unsigned(installed),unsigned(canOff),unsigned(canRestart));
}
