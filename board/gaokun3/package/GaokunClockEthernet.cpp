// SPDX-License-Identifier: BSD-2-Clause-Patent
// Keep the early TimeSync identity. Mode 5 attaches the Tab S8 stack
// instead of the historical w6=4 queue. See PipaEthernet.cpp b0748c2c8df,
// ShengEthernet.cpp and WifiNet.cpp b33607ab68f (26C5035r).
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

#include <sys/errno.h>
#include <sys/socket.h>
#include <sys/kpi_mbuf.h>
#include <net/kpi_interface.h>
#include <netinet/in.h>
static bool gAth;
using WifiOutput=int (*)(mbuf_t);
using WifiRequest=int (*)(unsigned long,void *);
using WifiKernelRequest=int (*)(unsigned long,void *,void *,uint32_t);
static WifiOutput gWifiOutput;
static WifiRequest gWifiRequest;
static WifiKernelRequest gWifiKernelRequest;
static unsigned athTx;
#include "GaokunWifiMenu.inc"

// Nonblocking producers, one radio-thread consumer. Never expose an mbuf
// to firmware or wait for PCIe from the network stack.
namespace {
struct Frame {unsigned len;uint8_t data[1514];};
static Frame queue[32];
static unsigned producer, consumer, busy, live, enabled;
static bool online() {
    return __atomic_load_n(&live,__ATOMIC_ACQUIRE) && __atomic_load_n(&enabled,__ATOMIC_ACQUIRE);
}
static unsigned enqueue(mbuf_t m) {
    if(!online())return ENETDOWN;
    const size_t n=mbuf_pkthdr_len(m);
    if(n<14 || n>sizeof(queue[0].data))return EMSGSIZE;
    if(__atomic_exchange_n(&busy,1U,__ATOMIC_ACQUIRE))return ENOBUFS;
    const unsigned i=__atomic_load_n(&producer,__ATOMIC_RELAXED), next=(i+1)&31;
    auto &q=queue[i];
    unsigned rc=ENOBUFS;
    if(next!=__atomic_load_n(&consumer,__ATOMIC_ACQUIRE) &&
       !mbuf_copydata(m,0,n,q.data) && online()) {
        q.len=unsigned(n);
        __atomic_store_n(&producer,next,__ATOMIC_RELEASE);
        rc=0;
    }
    __atomic_store_n(&busy,0U,__ATOMIC_RELEASE);
    return rc;
}
}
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
    // Default address until an authenticated station takes over.
    uint8_t radio[6]{};
    unsigned bound=0;
    bool wireless=false,menu=false;
    const uint8_t address[6]={0x02,0x47,0x4b,0x33,0x00,0x01};
public:
    IONetworkInterface *createInterface() override {
        if(!menu)return IOEthernetController::createInterface();
        auto *made=OSTypeAlloc(GaokunWifiInterface);
        if(made && !made->init(this))OSSafeReleaseNULL(made);
        return made;
    }
    UInt32 getFeatures() const override { return kIONetworkFeatureNoBSDWait; }
    IOReturn getHardwareAddress(IOEthernetAddress *out) override {
        if (!out) return kIOReturnBadArgument;
        memcpy(out->bytes,__atomic_load_n(&bound,__ATOMIC_ACQUIRE)?radio:address,sizeof(address));
        return kIOReturnSuccess;
    }
    ifnet_t bsdPort() const { return port?port->getIfnet():nullptr; }
    bool bindStation(const uint8_t *mac) {
        auto dev=bsdPort();
        uint8_t addr[6]{};
        if(!dev || !mac || (mac[0]&1) || !memcmp(mac,addr,6) || ifnet_unit(dev)!=0 ||
           ifnet_set_lladdr(dev,mac,6) || ifnet_lladdr_copy_bytes(dev,addr,6) ||
           memcmp(mac,addr,6))return false;
        memcpy(radio,mac,6);
        __atomic_store_n(&bound,1U,__ATOMIC_RELEASE);
        setProperty("IOMACAddress",radio,6);
        port->setProperty("IOMACAddress",radio,6);
        return true;
    }
    void stationLink(bool up) {
        __atomic_store_n(&live,unsigned(up),__ATOMIC_RELEASE);
        setLinkStatus(kIONetworkLinkValid|(up?kIONetworkLinkActive:0),up?getSelectedMedium():nullptr);
    }
    UInt32 outputPacket(mbuf_t packet,void *) override {
        if(gAth) {
            auto output=__atomic_load_n(&gWifiOutput,__ATOMIC_ACQUIRE);
            if(output && online()) {
                gkwlan::bump(athTx);
                return UInt32(output(packet)); // the module always consumes the mbuf
            }
            freePacket(packet);
            return ENETDOWN;
        }
        if(wireless) {
            const unsigned rc=enqueue(packet);
            freePacket(packet);
            return rc; // IONetworkInterface::if_output expects BSD errno_t
        }
        freePacket(packet);
        return kIOReturnOutputDropped;
    }
    IOReturn enable(IONetworkInterface *) override {
        if(wireless) {
            __atomic_store_n(&enabled,1U,__ATOMIC_RELEASE);
            if(online())setLinkStatus(kIONetworkLinkValid|kIONetworkLinkActive,getSelectedMedium());
        }
        return kIOReturnSuccess;
    }
    IOReturn disable(IONetworkInterface *) override {
        if(wireless)__atomic_store_n(&enabled,0U,__ATOMIC_RELEASE);
        return kIOReturnSuccess;
    }
    bool receive(const uint8_t *p,unsigned n) {
        if(!online() || n<14 || n>1514 || !port || !port->getIfnet())return false;
        mbuf_t m=nullptr;
        unsigned chunks=1;
        if(mbuf_allocpacket(MBUF_DONTWAIT,n,&chunks,&m) || !m)return false;
        if(mbuf_copyback(m,0,n,p,MBUF_DONTWAIT)) {mbuf_freem(m);return false;}
        mbuf_pkthdr_setlen(m,n);
        // IONetworkInterface consumes the mbuf, including on drop. Its
        // input tap receives the Ethernet header before BSD strips it.
        return port->inputPacket(m,n)==1;
    }
    unsigned network(const uint8_t *mac,uint32_t lease) {
        if(!mac) {
            if(__atomic_exchange_n(&live,0U,__ATOMIC_ACQ_REL))
                setLinkStatus(kIONetworkLinkValid,nullptr);
            return 0;
        }
        ifnet_t dev=port?port->getIfnet():nullptr;
        if(!dev)return 1;
        const unsigned unit=ifnet_unit(dev);
        if(unit>255 || !ifnet_name(dev) || strcmp(ifnet_name(dev),"en"))return 0;
        if(!__atomic_load_n(&bound,__ATOMIC_ACQUIRE)) {
            if(ifnet_set_lladdr(dev,mac,6))return 2;
            memcpy(radio,mac,6);
            __atomic_store_n(&bound,1U,__ATOMIC_RELEASE);
            setProperty("IOMACAddress",radio,6);
            port->setProperty("IOMACAddress",radio,6);
        }
        uint8_t addr[6]{};
        if(memcmp(mac,radio,6) || ifnet_lladdr_copy_bytes(dev,addr,6) || memcmp(radio,addr,6))return 2;
        if(!__atomic_exchange_n(&live,1U,__ATOMIC_ACQ_REL))
            setLinkStatus(kIONetworkLinkValid|kIONetworkLinkActive,getSelectedMedium());
        if(!online())return (unit<<8)|3;
        unsigned ip=0;
        ifaddr_t *list=nullptr;
        if(!ifnet_get_address_list_family(dev,&list,AF_INET) && list) {
            for(unsigned i=0;list[i];++i) {
                sockaddr_in a{};
                if(ifaddr_address(list[i],reinterpret_cast<sockaddr *>(&a),sizeof(a)))continue;
                const auto *v=reinterpret_cast<const uint8_t *>(&a.sin_addr);
                if(!v[0] || v[0]==127 || v[0]>=224 || (v[0]==169 && v[1]==254))continue;
                ip=1;
                if(lease && a.sin_addr.s_addr==lease){ip=2;break;}
            }
            ifnet_free_address_list(list);
        }
        return (unit<<8)|(ip<<4)|4;
    }
    IOReturn setMulticastMode(bool) override { return kIOReturnSuccess; }
    IOReturn setMulticastList(IOEthernetAddress *,UInt32) override { return kIOReturnSuccess; }
    IOReturn setPromiscuousMode(bool) override {return kIOReturnSuccess;}
    bool start(IOService *parent) override;
    void stop(IOService *parent) override {
        if(wireless){__atomic_store_n(&enabled,0U,__ATOMIC_RELEASE);network(nullptr,0);}
        if(port){detachInterface(port);OSSafeReleaseNULL(port);}
        IOEthernetController::stop(parent);
    }
};
OSDefineMetaClassAndStructors(GaokunClockEthernet,IOEthernetController)
bool GaokunClockEthernet::start(IOService *parent) {
    unsigned mode=0;
    wireless=PE_parse_boot_argn("w6",&mode,sizeof(mode)) && mode==4;
    unsigned ui=0,tail=0;
    menu=wireless && PE_parse_boot_argn("gaokun-wifi-tail",&tail,sizeof(tail)) && tail==3 &&
         PE_parse_boot_argn("wifi-ui",&ui,sizeof(ui)) && ui==1;
    unsigned owner=0;
    gAth=PE_parse_boot_argn("gaokun-wifi",&owner,sizeof(owner)) && owner==5 && !wireless;
    if(gAth)menu=wireless=true;
    gk_clock_stage=3;
    if(!IOEthernetController::start(parent))return false;
    auto *media=OSDictionary::withCapacity(1);
    auto *medium=IONetworkMedium::medium(menu?IOMediumType(kIOMediumIEEE80211Auto):
                                            IOMediumType(kIOMediumEthernetAuto),1000000000ULL);
    bool ok=media && medium && IONetworkMedium::addMedium(media,medium) &&
            publishMediumDictionary(media) && setSelectedMedium(medium);
    OSSafeReleaseNULL(media);
    OSSafeReleaseNULL(medium);
    gk_clock_stage=4;
    if(menu && !setProperty("IOClassNameOverride","IO80211Controller"))return false;
    if(!ok || !setProperty("IOBuiltin",true) || !attachInterface(&port,false))return false;
    if(menu)port->setProperty("IO80211InterfaceRole","Infrastructure");
    // The pinned Tab S8 interface also lists sharingd and wifivelocityd.
    // Only airportd needs to open this board's infrastructure-only client.
    if(gAth)port->setProperty("NativeSandboxGrantProcess","airportd");
    port->setProperty("IOBuiltin",true);
    setLinkStatus(kIONetworkLinkValid);
    port->registerService(kIOServiceAsynchronous);
    gk_clock_stage=5;
    return true;
}

// Permanent built-in controller. Its initial reference lives through shutdown.
static GaokunClockEthernet *activeController;
extern "C" {
ifnet_t sheng_ethernet_ifnet(void);
bool gaokun_ath_bind(const uint8_t *);
bool sheng_ethernet_wifi_attach(WifiOutput,WifiRequest,WifiKernelRequest);
void sheng_ethernet_wifi_link(bool);
void gaokun_wifi_net_stats(char *);
}
extern "C" ifnet_t sheng_ethernet_ifnet(void) {
    auto *c=__atomic_load_n(&activeController,__ATOMIC_ACQUIRE);
    return c && gAth ? c->bsdPort() : nullptr;
}
extern "C" bool gaokun_ath_bind(const uint8_t *mac) {
    auto *c=__atomic_load_n(&activeController,__ATOMIC_ACQUIRE);
    return c && gAth && c->bindStation(mac);
}
extern "C" bool sheng_ethernet_wifi_attach(WifiOutput out,WifiRequest request,WifiKernelRequest kernel) {
    if(!sheng_ethernet_ifnet() || !out || !request || !kernel)return false;
    __atomic_store_n(&gWifiRequest,request,__ATOMIC_RELEASE);
    __atomic_store_n(&gWifiKernelRequest,kernel,__ATOMIC_RELEASE);
    __atomic_store_n(&gWifiOutput,out,__ATOMIC_RELEASE);
    return true;
}
extern "C" void sheng_ethernet_wifi_link(bool up) {
    auto *c=__atomic_load_n(&activeController,__ATOMIC_ACQUIRE);
    if(c && gAth)c->stationLink(up);
}
extern "C" void gaokun_wifi_net_stats(char *row) {
    using namespace gkwlan;
    snprintf(row,96,"ATH en=%u link=%u open=%u uc=%u io=%u scan=%u out=%u tx=%u",
        load(attached),load(live),load(opens)&65535U,load(uc)&65535U,
        load(ioctlCount)&65535U,load(scans)&65535U,load(results)&65535U,load(athTx));
}
extern "C" unsigned gaokun_wifi_net_link(const uint8_t *mac,uint32_t lease) {
    auto *c=__atomic_load_n(&activeController,__ATOMIC_ACQUIRE);
    return c?c->network(mac,lease):1;
}
extern "C" bool gaokun_wifi_net_input(const uint8_t *p,unsigned len) {
    auto *c=__atomic_load_n(&activeController,__ATOMIC_ACQUIRE);
    return c && c->receive(p,len);
}
extern "C" unsigned gaokun_wifi_net_pull(uint8_t *p,unsigned cap) {
    const unsigned i=__atomic_load_n(&consumer,__ATOMIC_RELAXED);
    if(!online() || i==__atomic_load_n(&producer,__ATOMIC_ACQUIRE))return 0;
    auto &q=queue[i];
    const unsigned bytes=q.len;
    if(bytes>cap)return 0;
    memcpy(p,q.data,bytes);
    __atomic_store_n(&consumer,(i+1)&31,__ATOMIC_RELEASE);
    return bytes;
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
    unsigned mode=0;
    if(gAth || (PE_parse_boot_argn("w6",&mode,sizeof(mode)) && mode==4)) {
        __atomic_store_n(&activeController,controller,__ATOMIC_RELEASE);
        IOLog("GK3Clock: Ethernet awaiting station authorization\n");
        return;
    }
    IOLog("GK3Clock: local Ethernet clock identity published, no uplink\n");
}
