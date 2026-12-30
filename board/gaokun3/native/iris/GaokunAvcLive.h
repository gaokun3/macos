// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include "GaokunEncoderSlots.h"
#include "GaokunVideoPackets.h"
#ifdef __cplusplus
extern "C" {
#endif
struct gk_avc_controls {
    uint32_t fps, bitrate, gop, profile;
    bool full, range_set;
    uint32_t address, max_qp;
};
enum { gk_avc_arp=0x01000000u, gk_avc_arp_bytes=204800u };
uint32_t gk_avc_bytes(const struct qcom_iris_buffer_query *,enum qcom_iris_buffer);
int gk_avc_setup(const struct gk_gen1_channel *,const struct qcom_iris_buffer_query *,
                 const struct gk_avc_controls *);
int gk_avc_buffer(const struct gk_gen1_channel *,const struct gk_gen1_buffer *);
int gk_avc_finish(const struct gk_gen1_channel *);
int gk_avc_adjust(const struct gk_gen1_channel *,const struct gk_avc_controls *);
int gk_avc_acquire(uint32_t sid,uint32_t *address);
bool gk_avc_release(uint32_t sid);
enum { GkAvcOpened, GkAvcClosed, GkAvcSubmitted, GkAvcConsumed, GkAvcHeader,
       GkAvcCoded, GkAvcBytes, GkAvcDrains, GkAvcErrors, GkAvcSlots, GkAvcDebug,
       GkAvcLookup, GkAvcPort, GkAvcCreate, GkAvcPlanes, GkAvcFmt, GkAvcOptions, GkAvcForced, GkAvcSync, GkEncH264, GkEncHevc, GkEncThrottled,
       GkRtCompat, GkRtRequirements, GkRtAttach, GkRtSet, GkRtOutput, GkRtProfileRefused, GkRtMarked, GkRtResync, GkRtQuality, GkAvcCount };
extern uint32_t gk_avc_stats[GkAvcCount];
static inline void gk_avc_add(unsigned key,uint32_t n) {
    if (key<GkAvcCount) __atomic_fetch_add(gk_avc_stats+key,n,__ATOMIC_RELAXED);
}
#ifdef __cplusplus
}
#endif
