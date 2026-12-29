// SPDX-License-Identifier: BSD-2-Clause-Patent
// Boot argument lookup with the gk3=1 daily profile (GaokunProfile.def).
// Explicit arguments keep PE_parse_boot_argn semantics. Without gk3=1 the
// result is exactly PE_parse_boot_argn, so rollback menus are unchanged.
#pragma once
#include <stdint.h>
#include <string.h>
#ifdef GK3_BOOTARG_HOST
extern "C" bool PE_parse_boot_argn(const char *,void *,int);
#else
#include <pexpert/pexpert.h>
#endif

namespace gaokun::bootarg {
struct Default {const char *key; uint32_t value;};
inline constexpr Default kProfile[]={
#define GK3_DEFAULT(k,v) {k,v},
#include "GaokunProfile.def"
#undef GK3_DEFAULT
};
inline bool profileValue(const char *key,uint32_t &value) {
    for(const auto &d:kProfile)
        if(!strcmp(d.key,key)){value=d.value;return true;}
    return false;
}
inline bool profileActive() {
    uint32_t v=0;
    return PE_parse_boot_argn("gk3",&v,sizeof(v)) && v==1;
}
// Same contract as PE_parse_boot_argn: true when a value was produced.
inline bool get(const char *key,void *out,int size) {
    if(PE_parse_boot_argn(key,out,size))return true;
    uint32_t v=0;
    if(!out || !profileActive() || !profileValue(key,v))return false;
    switch(size) {
        case 1: *static_cast<uint8_t *>(out)=uint8_t(v);break;
        case 2: *static_cast<uint16_t *>(out)=uint16_t(v);break;
        case 4: *static_cast<uint32_t *>(out)=v;break;
        case 8: *static_cast<uint64_t *>(out)=v;break;
        default: return false;
    }
    return true;
}
// The Apple host and EC must agree on which Type-C connectors they own.
// Keep both controllers on the firmware path while a USB root can be probed.
inline uint32_t externalSsMask() {
    uint32_t store=0,mask=0;
    if(PE_parse_boot_argn("gaokun-usb-store",&store,sizeof(store)) && store)return 0;
    get("gk-ssmask",&mask,sizeof(mask));
    return mask<=3 ? mask : 0;
}
} // namespace gaokun::bootarg
#define GK_BOOT_ARG(key,ptr,size) ::gaokun::bootarg::get((key),(ptr),int(size))
