// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
// SC8280XP iris_buffer.c. Keep one immutable CB15 table while any
// encoder owns a slot. The 48 KiB tail of each IOVA slot stays unmapped.
enum { gk_enc_slots=8, gk_enc_stride=256*1024, gk_enc_backing=13*16384,
       gk_enc_base=0x01000000u };
#ifdef __cplusplus
namespace gaokun::video {
struct EncoderSlots {
    uint32_t owners[gk_enc_slots]{};
    unsigned used=0;
    bool take(uint32_t sid,uint32_t &address) {
        if (!sid || used>=gk_enc_slots) return false;
        for (const auto owner:owners) if (owner==sid) return false;
        for (unsigned j=0;j<gk_enc_slots;++j) if (!owners[j]) {
            owners[j]=sid;
            address=gk_enc_base+j*gk_enc_stride;
            ++used;
            return true;
        }
        return false;
    }
    bool drop(uint32_t sid) {
        if (!sid || !used) return false;
        for (auto &owner:owners) if (owner==sid) {
            owner=0;
            --used;
            return true;
        }
        return false;
    }
};
}
#endif
