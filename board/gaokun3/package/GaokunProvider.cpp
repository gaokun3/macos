// SPDX-License-Identifier: BSD-2-Clause-Patent
// Kernel only. The IOKit open serializes XNU clients. The board authority
// covers the separate firmware, interconnect and SMMU ownership decisions.
#include <IOKit/IOLib.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOService.h>
#include <libkern/c++/OSArray.h>
#include "GaokunResources.h"

namespace gaokun {
namespace {
constexpr unsigned count = sizeof(windows)/sizeof(windows[0]) + 2;
static_assert(count == 10);
const WindowInfo &spec(unsigned i) {
    return i == count-1 ? zapRegion : i == count-2 ? commandDb : windows[i];
}

// One reference for each resource while open, even if the provider replaces
// its property. Do not retain a borrowed OSArray element across a close.
struct Session {
    BoardGrant grant{};
    IOMemoryDescriptor *memory[count]{};
    bool attached = false, opened = false, pinned = false;

    ~Session() {
        if (pinned) return;
        for (auto &m : memory) OSSafeReleaseNULL(m);
        if (opened) grant.provider->close(grant.client);
        if (attached) grant.client->detach(grant.provider);
        OSSafeReleaseNULL(grant.client);
    }
    bool open(IOService &service) {
        grant.provider = &service;
        grant.client = new IOService;
        if (!grant.client || service.isInactive() || !grant.client->init()) return false;
        grant.client->setName("GaokunA690");
        attached = grant.client->attach(&service);
        if (!attached || service.isOpen()) return false;
        opened = service.open(grant.client); // never request kIOServiceSeize
        return opened && service.isOpen(grant.client) && !service.isInactive();
    }
    bool collect() {
        auto *p = grant.provider;
        if (!opened || !p->isOpen(grant.client) || p->getDeviceMemoryCount() != count) return false;
        for (unsigned i=0; i<count; ++i) {
            // IODeviceMemory::withRange returns a physical IOMemoryDescriptor.
            // XNU has no distinct IODeviceMemory metaclass for these entries.
            auto *m = OSDynamicCast(IOMemoryDescriptor,p->getDeviceMemoryWithIndex(i));
            if (!m) return false;
            IOByteCount length=0;
            const auto pa=m->getPhysicalSegment(0,&length,kIOMemoryMapperNone);
            unsigned j=0;
            for (;j<count;++j) if (spec(j).pa==pa) break;
            if (j==count || memory[j] || m->getLength()!=spec(j).size || length<spec(j).size)
                return false;
            m->retain();
            memory[j]=m;
        }
        for (unsigned i=0;i<count-2;++i) grant.regions[i]=memory[i];
        grant.db=memory[count-2];
        grant.zap=memory[count-1];
        return !p->isInactive() && p->isOpen(grant.client);
    }
    Failure start(const BoardAuthority &a) {
        static_cast<BoardAuthority &>(grant)=a;
        return attachBoard(grant,pinned);
    }
};
} // namespace

Failure startProvider(IOService &provider, const BoardAuthority &authority) {
    Session s;
    if (!s.open(provider)) return Failure::Ownership;
    if (!s.collect()) return Failure::Board;
    return s.start(authority);
}

#if GK3_PROVIDER_VM
// A real IOKit provider and real physical descriptors, with no map, read,
// or write. QEMU does not emulate the tablet's power manager or GPU.
namespace {
bool inventory(IOService &service, unsigned variant) {
    OSArray *list=OSArray::withCapacity(count);
    if (!list) return false;
    bool built=true;
    for (unsigned i=0;i<count && built;++i) {
        unsigned index=count-1-i;
        if (variant==1 && !index) index=1;
        auto w=spec(index);
        if (variant==2 && index==2) w.size=w.visible;
        if (variant==3 && index==count-1) w.pa+=0x1000;
        auto *mem=IODeviceMemory::withRange(w.pa,w.size);
        built=mem && list->setObject(mem);
        OSSafeReleaseNULL(mem);
    }
    if (built) service.setDeviceMemory(list);
    list->release();
    return built;
}
}
void exerciseProvider() {
    IOService *parent=IOService::getPlatform();
    auto *service=new IOService;
    if (!parent || !service || !service->init() || !service->attach(parent)) {
        OSSafeReleaseNULL(service);
        IOLog("GaokunA690: provider init failed\n");
        return;
    }
    service->setName("GaokunA690-HVF");
    unsigned valid=0,exclusive=0,rejected=0,denied=0,released=0;
    if (inventory(*service,0)) {
        Session first;
        if (first.open(*service) && first.collect()) {
            valid=count;
            exclusive=startProvider(*service,{})==Failure::Ownership &&
                      service->isOpen(first.grant.client);
        }
    }
    if (!service->isOpen()) ++released;
    for (unsigned i=1;i<=3;++i) {
        if (inventory(*service,i) && startProvider(*service,{})==Failure::Board) ++rejected;
        if (!service->isOpen()) ++released;
    }
    if (inventory(*service,0))
        denied=startProvider(*service,{})==Failure::NoOwner;
    if (!service->isOpen()) ++released;
    IOLog("GaokunA690: provider resources=%u exclusive=%u bad=%u nolease=%u released=%u\n",
          valid,exclusive,rejected,denied,released);
    service->detach(parent);
    service->release();
}
#endif
} // namespace gaokun
