// SPDX-License-Identifier: GPL-2.0-only
// Frame integrity and solver order from gaokun3-dev/linux 63f4921e,
// drivers/input/touchscreen/himax-spi-core.c. The stream has a trailing
// scratch area which is not part of the 5060-byte master checksum.
#include <stdbool.h>
#include "HimaxFrame.h"
#include "hx-algo.h"
_Static_assert(HX_PIXELS==2400 && HIMAX_MAX_TOUCH==10,"HX83121A frame changed");
size_t gk_hx_state_size(void) {return sizeof(struct hx_algo);}
void gk_hx_begin(void *state) {
    memset(state,0,sizeof(struct hx_algo));
    hx_algo_init_defaults(state);
}
bool gk_hx_starting(const void *state) {
    const struct hx_algo *a=state;
    if(!a || a->touch_active)return false;
    if(a->touch_start_frames!=0)return true;
    for(unsigned i=0;i<HIMAX_MAX_TOUCH;++i)
        if(a->tracks[i].active && !a->tracks[i].palm)return true;
    return false;
}
bool gk_hx_frame_quiet(const void *state) {
    const struct hx_algo *a=state;
    if(!a || a->fw_finger || a->zone_count!=0 || a->touch_active || a->touch_start_frames!=0)
        return false;
    for(unsigned i=0;i<HIMAX_MAX_TOUCH;++i)
        if(a->tracks[i].active)return false;
    return true;
}
unsigned gk_hx_set_interval(void *state,uint64_t ns) {
    struct hx_algo *a=state;
    if(!ns) {a->filter_rate_hz=0;return 0;}
    // Integer Hz for the existing Linux velocity and both low-pass stages.
    // A ready indication just after a guard read cannot raise the IC rate.
    const uint64_t hz=(1000000000ULL+ns/2)/ns;
    a->filter_rate_hz=hz>120?120:hz?(int)hz:1;
    return (unsigned)a->filter_rate_hz;
}
int gk_hx_frame_hash(const uint16_t *frame, size_t length, uint64_t *hashOut) {
    if (!frame || length != 5132 || frame[0] != 0xa55a) return -1;
    uint32_t sum = 0;
    uint64_t h = 14695981039346656037ULL;
    for (unsigned i = 1; i < 2 + HX_PIXELS + 128; ++i) {
        const uint16_t w = frame[i];
        sum += w;
        h ^= (uint64_t)w;
        h *= 1099511628211ULL;
    }
    if (!sum || (sum & 0xffff)) return -2;
    if (hashOut) *hashOut = h;
    return 0;
}
int gk_hx_decode(void *state,const uint16_t *frame,size_t length,struct GkContact contacts[10]) {
    if(!state || !frame || !contacts || length!=5132 || frame[0]!=0xa55a)return -1;
    uint32_t sum=0;
    for(unsigned i=1;i<2+HX_PIXELS+128;++i)sum+=frame[i];
    if(!sum || (sum & 0xffff))return -2;
    const uint16_t *fw=frame+2+HX_PIXELS;
    if(fw[6])return -3;
    struct hx_algo *a=state;
    a->fw_finger=(fw[54]&255)!=255 || (fw[55]&255)!=255;
    hx_preprocess_frame(a,frame+2);
    hx_detect_macro_zones(a);
    hx_reject_palms(a);
    hx_hand_update(a);
    hx_detect_peaks(a);
    hx_hand_filter(a);
    struct input_mt_pos pos[HIMAX_MAX_TOUCH]={0};
    int n=0;
    hx_expand_and_resolve(a,pos,&n);
    if(n<0 || n>HIMAX_MAX_TOUCH)return -4;
    hx_track_contacts(a,pos,n);
    if(!hx_count_stable_tracks(a)) {
        a->touch_active=false;
        a->touch_start_frames=0;
        return 0;
    }
    if(!a->touch_active) {
        bool aged=false;
        for(unsigned i=0;i<HIMAX_MAX_TOUCH;++i) {
            const struct hx_track *t=&a->tracks[i];
            if(t->active && !t->debounce && !t->palm && t->age>=a->track_start_debounce) {
                aged=true;
                break;
            }
        }
        if(!aged && ++a->touch_start_frames<a->track_start_debounce)return 0;
    }
    a->touch_active=true;
    n=0;
    for(unsigned i=0;i<HIMAX_MAX_TOUCH;++i) {
        const struct hx_track *t=&a->tracks[i];
        if(!t->active || t->debounce)continue;
        s32 x,y;
        hx_track_report_pos(a,t,&x,&y);
        // DT inverts X then swaps to panel coordinates. The board rotates
        // GOP clockwise; invert that mapping to return landscape pixels.
        contacts[n++]=(struct GkContact){2559-clamp_val(x,0,2559),1599-clamp_val(y,0,1599),(int)i+1,t->palm};
    }
    return n;
}
