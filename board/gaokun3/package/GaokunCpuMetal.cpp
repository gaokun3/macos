// SPDX-License-Identifier: BSD-2-Clause-Patent
// Registry endpoint for the recovered D30 software plugin. The ABI header
// comes from UniXNU/AdrenoMetal. No hardware queue or user client is exposed.
#include "OriginalAcceleratorABI.h"
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>

extern "C" {
extern kmod_info_t g_kernel_kmod_info;
kern_return_t OSKextLoadKextWithIdentifier(const char *);
void initCpuMetal() __asm__("__GLOBAL__sub_I_GaokunCpuMetal.cpp");
volatile uint32_t gk_metal_stage;
volatile uint32_t gk_metal_kext;
volatile uint64_t gk_metal_registry_id;
}

class GaokunCpuMetal : public IOAccelerator {
    OSDeclareDefaultStructors(GaokunCpuMetal)
public:
    bool start(IOService *provider) override {
        return setProperty("MetalPluginName", "GaokunCpuMetal26") &&
               setProperty("MetalPluginClassName", "XnuCpuMetalDevice") &&
               setProperty("model", "Gaokun3 CPU (lavapipe)") &&
               IOService::start(provider);
    }
};
static_assert(sizeof(GaokunCpuMetal) == 136);
OSDefineMetaClassAndStructors(GaokunCpuMetal, IOAccelerator)

static const char *publishCpuMetal() {
    gk_metal_stage = 1;
    gk_metal_kext = static_cast<uint32_t>(OSKextLoadKextWithIdentifier("com.apple.iokit.IOGraphicsFamily"));
    // A previously started family may return a nonzero status. Require the
    // loaded parent with the exact class layout before late initialization.
    auto *name = OSSymbol::withCString("IOAccelerator");
    const auto *base = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    OSSafeReleaseNULL(name);
    if (!base || base->getClassSize() != sizeof(IOAccelerator)) return "parent";
    gk_metal_stage = 2;
    void *load = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!load) return "pre-load";
    initCpuMetal();
    if (OSMetaClass::postModLoad(load)) return "post-load";
    gk_metal_stage = 3;
    IOService *provider = IOService::getPlatform();
    GaokunCpuMetal *service = OSTypeAlloc(GaokunCpuMetal);
    if (!service || !provider || !service->init() || !service->attach(provider)) {
        OSSafeReleaseNULL(service);
        return "attach";
    }
    gk_metal_stage = 4;
    if (!service->start(provider)) {
        service->detach(provider);
        service->release();
        return "start";
    }
    service->registerService(kIOServiceAsynchronous);
    gk_metal_registry_id = service->getRegistryEntryID();
    if (!gk_metal_registry_id || !service->metaCast(base)) return "registry";
    gk_metal_stage = 5;
    return "registered";
}

extern "C" void gaokun_cpu_metal_probe(void) {
    unsigned enabled=0;
    if (!PE_parse_boot_argn("gaokun-cpu-metal", &enabled,sizeof(enabled)) || enabled != 1)
        return;
    const char *status=publishCpuMetal();
    IOLog("GK3Metal: %s stage=%u graphics=%x id=%llx plugin=GaokunCpuMetal26 class=XnuCpuMetalDevice\n",
          status, gk_metal_stage, gk_metal_kext, (unsigned long long)gk_metal_registry_id);
}
