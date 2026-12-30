// SPDX-License-Identifier: GPL-2.0-only
#include "GaokunAvcLive.h"
#include <errno.h>
static gaokun::video::EncoderSlots active;
extern "C" int gk_avc_acquire(uint32_t sid,uint32_t *address) {
    return address && active.take(sid,*address) ? 0 : -EBUSY;
}
extern "C" bool gk_avc_release(uint32_t sid) {
    return active.drop(sid);
}
