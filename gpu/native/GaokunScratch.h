// SPDX-License-Identifier: MIT
// One private CB0 page. Same PM4 stream for DRM/MSM and the XNU ring.
// No user command stream, addresses, register writes, or display buffers.
#pragma once
#include "AdrenoPM4.h"

#define GK_SCRATCH_VA UINT64_C(0x10400c000)
#define GK_GUARD UINT32_C(0xa55a5aa5)
enum {
    GkPageWords = 4096 / 4,
    GkSide = 8,
    GkPixels = GkSide * GkSide,
    GkSrc = 64,
    GkDst = 256,
    GkWords = 3 + GkPixels + 1 + 6 * GkPixels + 1
};

typedef struct {
    uint32_t words[GkWords];
} GkBatch;

typedef struct {
    uint32_t src_errors, dst_errors, guard_errors;
} GkCheck;

static inline uint32_t gk_pixel(unsigned index) {
    return UINT32_C(0xff304080) + index * UINT32_C(0x00010101);
}

static inline void gk_seed(volatile uint32_t *page) {
    for (unsigned i = 0; i < GkPageWords; ++i)
        page[i] = GK_GUARD;
}

// Mesa Turnip tu_cmd_buffer.cc uses CP_MEM_WRITE, CP_WAIT_MEM_WRITES,
// and CP_MEM_TO_MEM(control=0, dst64, src64) for single dword moves.
static inline int gk_encode(GkBatch *batch) {
    if (!batch) return -1;
    uint32_t write, copy, wait;
    if (AdrenoPM4Type7(0x3d, 2 + GkPixels, &write) ||
        AdrenoPM4Type7(0x73, 5, &copy) || AdrenoPM4Type7(0x12, 0, &wait))
        return -1;
    uint32_t *p = batch->words;
    const uint64_t src = GK_SCRATCH_VA + GkSrc * 4;
    const uint64_t dst = GK_SCRATCH_VA + GkDst * 4;
    *p++ = write;
    *p++ = (uint32_t)src;
    *p++ = (uint32_t)(src >> 32);
    for (unsigned i = 0; i < GkPixels; ++i)
        *p++ = gk_pixel(i);
    *p++ = wait;
    // Clockwise 90 degrees. No graphics state needed for CP integer copies.
    for (unsigned y = 0; y < GkSide; ++y) {
        for (unsigned x = 0; x < GkSide; ++x) {
            uint64_t from = src + (y * GkSide + x) * 4;
            uint64_t to = dst + (x * GkSide + GkSide - 1 - y) * 4;
            *p++ = copy;
            *p++ = 0;
            *p++ = (uint32_t)to;
            *p++ = (uint32_t)(to >> 32);
            *p++ = (uint32_t)from;
            *p++ = (uint32_t)(from >> 32);
        }
    }
    *p++ = wait;
    return p == batch->words + GkWords ? 0 : -1;
}

// Reverse the transformation at the destination, independently of packet order.
static inline int gk_verify(const volatile uint32_t *page, GkCheck *c) {
    *c = (GkCheck){0, 0, 0};
    for (unsigned i = 0; i < GkPageWords; ++i) {
        uint32_t word = page[i];
        if (i >= GkSrc && i < GkSrc + GkPixels) {
            c->src_errors += word != gk_pixel(i - GkSrc);
        } else if (i >= GkDst && i < GkDst + GkPixels) {
            unsigned pos = i - GkDst;
            unsigned input = (GkSide - 1 - pos % GkSide) * GkSide + pos / GkSide;
            c->dst_errors += word != gk_pixel(input);
        } else {
            c->guard_errors += word != GK_GUARD;
        }
    }
    return c->src_errors || c->dst_errors || c->guard_errors;
}
