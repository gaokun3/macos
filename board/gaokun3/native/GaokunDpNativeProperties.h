// SPDX-License-Identifier: BSD-2-Clause-Patent
// Include from the display target only. Stages an entire external property
// dictionary; does not mutate the internal display or publish a DT node.
#pragma once
#include "GaokunDpProvider.h"
#ifndef GK_DP_PROPERTY_TEST
#include <libkern/c++/OSArray.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSet.h>
#include <libkern/c++/OSString.h>
#endif

extern "C" OSObject *native_legacy_ioav_timing(const void *,uint32_t,uint32_t);
extern "C" void native_legacy_ioav_timing_colors(OSObject *,OSArray *);
extern "C" OSObject *native_legacy_ioav_color(uint32_t,uint32_t,uint32_t,uint32_t,
    uint32_t,uint32_t,bool,const OSDictionary *,const OSDictionary *,const OSDictionary *,const OSSet *);

namespace GaokunDp {
// Original IOAVVideoTimingElement/IOAVVideoColorElement id and score fields
// (verified against the pinned GopFramebuffer layouts).
inline constexpr size_t kDpIoavElementIdOffset = 16u;
inline constexpr size_t kDpIoavElementScoreOffset = 24u;

// Supply the element setter from the target's verified IOAV ABI bindings.
// No assumed offsets into opaque kernel objects.
using DpSetElement = bool (*)(OSObject *,uint64_t,uint32_t);
inline OSDictionary *dpNativeProperties(const DpModeList &list,
        const DpTimingElement *elements, uint8_t count, const char *uuid,
        const DpEdidReadResult &edid, DpSetElement setElement) {
    if (!uuid || !*uuid || !elements || !setElement || !count ||
        count!=list.count || count>kDpDisplayMaxModes || !edid.info.valid ||
        !edidReadOk(edid) || !edid.blocksRead || edid.blocksRead>kEdidMaxBlocks)
        return nullptr;
    // Live HKC declares 2 extensions (base+2 = 3 blocks). Read all declared
    // blocks up to kEdidMaxBlocks; larger EDIDs are truncated to the buffer.
    const uint32_t declared=uint32_t(edid.raw[126])+1u;
    const uint32_t expected=declared>kEdidMaxBlocks?kEdidMaxBlocks:declared;
    if (edid.raw[0] || edid.raw[7] || expected!=edid.blocksRead)
        return nullptr;
    for (unsigned i=1;i<=6;++i) if (edid.raw[i]!=0xffu) return nullptr;
    for (unsigned i=0;i<edid.blocksRead;++i)
        if (!edidChecksumOk(edid.raw+i*kEdidBlockBytes)) return nullptr;
    OSDictionary *root=OSDictionary::withCapacity(10);
    if (!root) return nullptr;
    auto put=[](OSDictionary *d,const char *key,OSObject *v) {
        if (!v) return false;
        const bool ok=d && d->setObject(key,v);
        v->release();
        return ok;
    };
    auto number=[&](OSDictionary *d,const char *k,uint32_t n) {
        return put(d,k,OSNumber::withNumber(n,32));
    };
    auto text=[&](OSDictionary *d,const char *k,const char *v) {
        return put(d,k,OSString::withCString(v));
    };
    auto child=[&](OSDictionary *parent,const char *key)->OSDictionary* {
        auto *d=OSDictionary::withCapacity(8);
        return put(parent,key,d)?d:nullptr;
    };
    auto *attrs=child(root,"DisplayAttributes");
    auto *product=child(attrs,"ProductAttributes");
    auto *transport=child(root,"Transport");
    auto *source=child(root,"IOMFBMaxSrcPixels");
    auto *scale=child(root,"IOMFBScalingLimits");
    auto *layers=child(root,"IOMFBNumLayers");
    auto *colors=OSArray::withCapacity(1);
    auto *timings=OSArray::withCapacity(count);
    const auto &id=edid.info;
    bool ok=attrs && product && transport && source && scale && layers && colors && timings &&
        number(layers,"MaxNumLayers",1) &&
        text(root,"IOMFBUUID",uuid) &&
        put(root,"NativeDisplayEDID",OSData::withBytes(edid.raw,edid.blocksRead*kEdidBlockBytes)) &&
        text(product,"ManufacturerID",id.manufacturer) &&
        text(product,"ProductName",id.monitorName[0]?id.monitorName:"External DP") &&
        number(product,"ProductID",id.productCode) && number(product,"SerialNumber",id.serialNumber) &&
        text(transport,"Upstream","DisplayPort") && text(transport,"Downstream","DisplayPort") &&
        number(scale,"RGBLayer_MinScaleFraction",1) && number(scale,"RGBLayer_MaxScale",1);
    if (ok) {
        auto *color=native_legacy_ioav_color(2,8,0,0,0,1,false,nullptr,nullptr,nullptr,nullptr);
        ok=color && setElement(color,kExtColorId,kExtColorId) && colors->setObject(color);
        if (color) color->release();
    }
    unsigned active=0,maxW=0,maxH=0;
    for (unsigned i=0;ok && i<count;++i) {
        const auto &e=elements[i]; const auto &m=list.modes[i];
        if (e.score==kExtActiveScore) { ++active;
            ok=number(attrs,"NativeFormatHorizontalPixels",m.width) &&
               number(attrs,"NativeFormatVerticalPixels",m.height);
        }
        if (m.width>maxW) maxW=m.width;
        if (m.height>maxH) maxH=m.height;
        if (!ok || e.colorId!=kExtColorId || e.timingId!=kExtTimingBase+i ||
            !m.width || !m.height) {ok=false;break;}
        auto *t=native_legacy_ioav_timing(e.payload.bytes,2,4);
        ok=t && setElement(t,e.timingId,e.score);
        if (ok) {native_legacy_ioav_timing_colors(t,colors);ok=timings->setObject(t);}
        if (t) t->release();
    }
    ok=ok && active==1 && number(source,"MaxSrcBufferWidth",maxW) &&
       number(source,"MaxSrcBufferHeight",maxH) && number(source,"MaxSrcRectWidth",maxW) &&
       number(source,"MaxSrcRectTotal",0) && number(source,"IOMFBMaxCompressedSizeInBytes",0) &&
       number(attrs,"ContinuousFrequencySupport",3) &&
       number(attrs,"PreciseAspectRatio",
              maxH ? (uint32_t)(((uint64_t)maxW << 16) / maxH) : 0u) &&
       (!id.widthCm || number(attrs,"MaxHorizontalImageSize",id.widthCm)) &&
       (!id.heightCm || number(attrs,"MaxVerticalImageSize",id.heightCm)) &&
       root->setObject("TimingElements",timings) && root->setObject("ColorElements",colors);
    if (timings) timings->release();
    if (colors) colors->release();
    if (!ok) {root->release();return nullptr;}
    return root; // retained; attach only to a prepared, non-main service
}
} // namespace GaokunDp
