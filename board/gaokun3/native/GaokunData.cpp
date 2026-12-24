// SPDX-License-Identifier: BSD-2-Clause-Patent
// Preserve the upstream Data mount ABI, bind only the installed D30 volume.
#include <IOKit/IOBSD.h>
#include <IOKit/IOService.h>
#include <IOKit/IOLib.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSIterator.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/crypto/sha2.h>
#include <sys/param.h>
#include <sys/systm.h>

#if GK3_MAIN
namespace {
#include "GaokunOskPayload.h"
#include "GaokunWifiServices.h"
}
extern "C" size_t lz4raw_decode_buffer(uint8_t *,size_t,const uint8_t *,size_t,void *);
extern "C" size_t gaokun_wifi_unpack(uint8_t *,size_t);
extern "C" size_t gaokun_wifi_unpack(uint8_t *out,size_t cap) {
    if(!out)return wifiBytes;
    // Leave a byte of room to distinguish truncation from an exact decode.
    if(cap!=wifiBytes+1 || lz4raw_decode_buffer(out,cap,wifiPayload1,sizeof(wifiPayload1),nullptr)!=wifiBytes)
        return 0;
    SHA256_CTX ctx;
    uint8_t digest[32];
    SHA256_Init(&ctx);
    SHA256_Update(&ctx,out,wifiBytes);
    SHA256_Final(digest,&ctx);
    return memcmp(wifiDigest,digest,32)==0 ? wifiBytes : 0;
}
extern "C" const uint8_t *gaokun_wifi_item(unsigned,size_t *);
extern "C" const uint8_t *gaokun_wifi_item(unsigned i,size_t *size) {
    if(!size)return nullptr;
    switch(i) {
    case 0:*size=sizeof(wifiPayload0);return wifiPayload0;
    case 2:*size=sizeof(wifiPayload2);return wifiPayload2;
    case 3:*size=sizeof(wifiPayload3);return wifiPayload3;
    default:return nullptr;
    }
}
extern "C" const uint8_t *gaokun_osk_item(unsigned index,size_t *size);
extern "C" const uint8_t *gaokun_osk_item(unsigned index,size_t *size) {
    if(!size || index>1)return nullptr;
    *size=index?sizeof(osk1):sizeof(osk0);
    return index?osk1:osk0;
}
#endif

extern "C" int gaokun_wait_boot_media(const char *,unsigned);
extern "C" bool gaokun_data_provider(IOService *);
extern "C" int native_ram_block_volume_seed(const char *,dev_t *,char *,size_t,uint64_t *,uint64_t *,uint8_t *);
extern "C" int native_ram_block_volume_seed(const char *uuid,dev_t *device,char *path,size_t capacity,
                                             uint64_t *base,uint64_t *length,uint8_t *digest) {
    if (!uuid || strcmp(uuid,"E7B1C4A2-8280-4A01-9D3E-6A0C00160001") ||
        !device || !path || capacity<7 || !base || !length || !digest) return 0;
    *device=NODEV;
    *base=*length=0;
    path[0]=0;
    bzero(digest,32);
    if (gaokun_wait_boot_media(uuid,9)) return 0;
    auto *matching=IOService::serviceMatching("IOMedia");
    if (!matching) return 0;
    auto *it=IOService::getMatchingServices(matching);
    matching->release();
    if (!it) return 0;
    unsigned found=0;
    bool bound=false;
    while (OSObject *obj=it->getNextObject()) {
        auto *m=OSDynamicCast(IOService,obj);
        if (!m) continue;
        auto *uid=OSDynamicCast(OSString,m->getProperty("UUID"));
        if (!uid || strcmp(uid->getCStringNoCopy(),uuid)) continue;
        if (++found>1) break;
        auto *name=OSDynamicCast(OSString,m->getProperty(kIOBSDNameKey));
        auto *ma=OSDynamicCast(OSNumber,m->getProperty(kIOBSDMajorKey));
        auto *mi=OSDynamicCast(OSNumber,m->getProperty(kIOBSDMinorKey));
        auto *sz=OSDynamicCast(OSNumber,m->getProperty("Size"));
        if (!name || !name->getLength() || name->getLength()>capacity-6 ||
            !ma || !mi || ma->unsigned64BitValue()>255 || mi->unsigned64BitValue()>0xffffff ||
            !sz || !sz->unsigned64BitValue() || sz->unsigned64BitValue()>(GK3_SHARED_APFS ? 265562112ULL*512 : 32ULL<<30) ||
            (sz->unsigned64BitValue() & 4095)) continue;
        IOService *v=m;
        for (unsigned i=0;v && i<64;++i,v=v->getProvider()) {
            if (!gaokun_data_provider(v)) continue;
            *device=static_cast<dev_t>(makedev(ma->unsigned32BitValue(),mi->unsigned32BitValue()));
            *length=sz->unsigned64BitValue();
            snprintf(path,capacity,"/dev/%s",name->getCStringNoCopy());
            bound=true;
            break;
        }
    }
    it->release();
    if (!bound || found!=1) {
        *device=NODEV; path[0]=0; *length=0;
        IOLog("D31: Data not unique or outside the registered NVMe provider, count=%u\n",found);
        return 0;
    }
    SHA256_CTX sha;
    SHA256_Init(&sha);
    SHA256_Update(&sha,uuid,36);
    SHA256_Final(digest,&sha);
    IOLog("D31: existing Data bound at %s\n",path);
    return 1;
}
