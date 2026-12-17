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
            !sz || !sz->unsigned64BitValue() || sz->unsigned64BitValue()>(32ULL<<30) ||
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

// D31 uses the installed D30 renderer on the Data volume. Do not supply
// a ramdisk addon or stage any new files on the user's Data partition.
extern "C" int native_ram_block_gpu_addon(const uint8_t **,uint64_t *);
extern "C" int native_ram_block_gpu_addon(const uint8_t **data,uint64_t *bytes) {
    if (data) *data=nullptr;
    if (bytes) *bytes=0;
    return 0;
}
