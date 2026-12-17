// SPDX-License-Identifier: BSD-2-Clause-Patent
// Local time-source identity for the isolated VM. No physical uplink.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-anon-enum-enum-conversion"
#define __PRIVATE_SPI__
#include <IOKit/network/IOEthernetController.h>
#include <IOKit/network/IOEthernetInterface.h>
#include <IOKit/network/IONetworkMedium.h>
#include <IOKit/network/IOOutputQueue.h>
#pragma clang diagnostic pop

static_assert(sizeof(IOEthernetController)==SHENG_ETHERNET_CONTROLLER_SIZE);
extern kmod_info_t g_kernel_kmod_info;
extern "C" {
void clockInit() __asm__("__GLOBAL__sub_I_GaokunClockEthernet.cpp");
volatile uint32_t gk_clock_stage;
volatile uint32_t gk_clock_kext;
}

class GaokunClockEthernet : public IOEthernetController {
    OSDeclareDefaultStructors(GaokunClockEthernet)
    IONetworkInterface *port=nullptr;
    // Locally administered address confined to the offline QEMU guest.
    const uint8_t address[6]={0x02,0x47,0x4b,0x33,0x00,0x01};
public:
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    IOReturn getHardwareAddress(IOEthernetAddress *out) override {
        if (!out) return kIOReturnBadArgument;
        memcpy(out->bytes,address,sizeof(address));
        return kIOReturnSuccess;
    }
    UInt32 outputPacket(mbuf_t packet,void *) override {
        freePacket(packet);
        return kIOReturnOutputDropped;
    }
    IOReturn enable(IONetworkInterface *) override { return kIOReturnSuccess; }
    IOReturn disable(IONetworkInterface *) override { return kIOReturnSuccess; }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *,UInt32) override { return kIOReturnSuccess; }
    IOReturn setPromiscuousMode(bool) override {return kIOReturnSuccess;}
    bool start(IOService *parent) override;
    void stop(IOService *parent) override {
        if(port){detachInterface(port);OSSafeReleaseNULL(port);}
        IOEthernetController::stop(parent);
    }
};
OSDefineMetaClassAndStructors(GaokunClockEthernet,IOEthernetController)
bool GaokunClockEthernet::start(IOService *parent) {
    gk_clock_stage=3;
    if(!IOEthernetController::start(parent))return false;
    auto *media=OSDictionary::withCapacity(1);
    auto *medium=IONetworkMedium::medium(kIOMediumEthernetAuto,1000000000ULL);
    bool ok=media && medium && IONetworkMedium::addMedium(media,medium) &&
            publishMediumDictionary(media) && setSelectedMedium(medium);
    OSSafeReleaseNULL(media);
    OSSafeReleaseNULL(medium);
    gk_clock_stage=4;
    if(!ok || !setProperty("IOBuiltin",true) || !attachInterface(&port,false))return false;
    port->setProperty("IOBuiltin",true);
    setLinkStatus(kIONetworkLinkValid);
    port->registerService(kIOServiceAsynchronous);
    gk_clock_stage=5;
    return true;
}

extern "C" void gaokun_clock_interface_probe(void) {
    unsigned enabled=0;
    if (!PE_parse_boot_argn("ethernet",&enabled,sizeof(enabled)) || enabled!=1) return;
    gk_clock_stage=1;
    const OSReturn rc=OSKextLoadKextWithIdentifier("com.apple.iokit.IONetworkingFamily");
    gk_clock_kext=static_cast<uint32_t>(rc);
    if(rc!=kOSReturnSuccess && rc!=kOSKextReturnStartStopError) return;
    void *load=OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if(!load)return;
    clockInit();
    if(OSMetaClass::postModLoad(load))return;
    gk_clock_stage=2;
    auto *controller=OSTypeAlloc(GaokunClockEthernet);
    auto *parent=IOService::getResourceService();
    if(!controller || !controller->init(nullptr) || !parent || !controller->attach(parent)){
        OSSafeReleaseNULL(controller);
        return;
    }
    if(!controller->start(parent)){
        controller->detach(parent);
        controller->release();
        return;
    }
    controller->registerService(kIOServiceAsynchronous);
    gk_clock_stage=6;
    IOLog("GK3Clock: local Ethernet clock identity published, no uplink\n");
}
