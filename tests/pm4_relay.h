// SPDX-License-Identifier: MIT
// Single diagnostic program. The only variation across boots is 24 bits of
// RGB data in the first packet. Addresses and every other word are fixed.
#pragma once
#include "GaokunScratch.h"

static inline int relay_encode(GkBatch *b, uint32_t rgb) {
    if (!rgb || rgb > 0xffffff || gk_encode(b)) return -1;
    for (unsigned i=0; i<GkPixels; ++i) b->words[3+i] ^= rgb;
    return 0;
}

static inline int relay_matches(const GkBatch *b, uint32_t rgb) {
    GkBatch canonical;
    if (!b || relay_encode(&canonical, rgb)) return 0;
    for (unsigned i=0; i<GkWords; ++i)
        if (b->words[i]!=canonical.words[i]) return 0;
    return 1;
}

static inline int relay_verify(const volatile uint32_t *page, uint32_t rgb, GkCheck *c) {
    if (!page || !rgb || rgb > 0xffffff || !c) return -1;
    *c=(GkCheck){0,0,0};
    for (unsigned i=0;i<GkPageWords;++i) {
        const uint32_t v=page[i];
        if (i>=GkSrc && i<GkSrc+GkPixels)
            c->src_errors += v != (gk_pixel(i-GkSrc)^rgb);
        else if (i>=GkDst && i<GkDst+GkPixels) {
            const unsigned x=(i-GkDst)%GkSide, y=(i-GkDst)/GkSide;
            c->dst_errors += v != (gk_pixel((GkSide-1-x)*GkSide+y)^rgb);
        } else c->guard_errors += v != GK_GUARD;
    }
    return c->src_errors || c->dst_errors || c->guard_errors;
}
