// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "TouchNative.h"
#include "GaokunTouchStats.h"

namespace gaokun {
// NativeLegacyDisplay publishes the UUID consumed by QuartzCore. The same
// value must be present on the digitizer service at first publication.
inline bool bindPanel(IOService *touch) {
    auto *q=IOService::serviceMatching("NativeLegacyDisplay");
    if(!q)return false;
    auto *it=IOService::getMatchingServices(q);
    q->release();
    if(!it)return false;
    bool found=false;
    while(auto *obj=it->getNextObject()) {
        auto *svc=OSDynamicCast(IOService,obj);
        if(!svc)continue;
        auto *prop=svc->copyProperty("IOMFBUUID");
        auto *uuid=OSDynamicCast(OSString,prop);
        if(uuid && pianotouch::screenUuidValid(uuid->getCStringNoCopy()))
            found=touch->setProperty("displayUUID",uuid);
        OSSafeReleaseNULL(prop);
        if(found) break;
    }
    it->release();
    return found;
}
struct Digitizer {
    pianotouch::NativeRouter router{};
    pianotouch::NativeDelivery delivery{};
    pianotouch::NativeOut output{};
    template<typename Send> void update(const pianotouch::NativeContact *c,unsigned n,bool cancel,const Send &send) {
        using namespace pianotouch;
        for(unsigned i=0;i<n && !cancel;++i) {
            if(!c[i].id)cancel=true;
            for(unsigned j=0;j<i;++j)if(c[i].id==c[j].id)cancel=true;
        }
        if(cancel)nativeCancel(router,output);
        else nativeUpdate(router,c,n,2560,1600,2560,1600,output);
        delivery.submit(output,[&](const uint8_t *b){return send(b,kScreenReportBytes);});
        if(n>=2)GaokunTouchStats::bump(gTouch.two);
        GaokunTouchStats::set(gTouch.peak,router.maxFingers);
        GaokunTouchStats::set(gTouch.down,router.downs);
        GaokunTouchStats::set(gTouch.up,router.ups);
        GaokunTouchStats::set(gTouch.cancel,router.cancels);
        GaokunTouchStats::set(gTouch.palms,router.palms);
    }
};
}
