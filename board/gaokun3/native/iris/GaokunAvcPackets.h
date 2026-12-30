// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "GaokunVideoPackets.h"
#ifdef __cplusplus
extern "C" {
#endif

// A short synthetic NV12 sequence, always using aligned frame dimensions.
// The encoder's output count includes a separate header and an EOS slot.
enum { gkAvcWidth=512, gkAvcHeight=256, gkAvcOutputs=8, gkAvcPictures=4, gkAvcStampUs=41000, gkAvcPeriodUs=33333,
       gkAvcSid=4, gkAvcArp=0x01000000, gkAvcLimit=24<<20 };
struct gk_avc_plan {
    uint32_t first, used, work[3], sizes[3], raw[gkAvcPictures], rawBytes, output[gkAvcOutputs], capacity;
};
enum gk_avc_op { gkAvcConfigure, gkAvcBuffers, gkAvcFrames };
int gk_avc_layout(struct gk_avc_plan *plan,uint32_t first);
int gk_avc_submit(const struct gk_gen1_channel *sink,const struct gk_avc_plan *plan,
                  enum gk_avc_op op);
#ifdef __cplusplus
}
#endif
