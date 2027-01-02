/* SPDX-License-Identifier: LGPL-2.1-or-later */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif
#include "gaokun3-matcher.h"

enum {
    GK_WIDTH = 36, GK_HEIGHT = 160, GK_PIXELS = GK_WIDTH * GK_HEIGHT,
    GK_STEPS = 12, GK_SLOTS = 5, GK_BYTES = 16 + GK_STEPS * GK_PIXELS
};

typedef struct {
    unsigned count;
    Gaokun3Frame frames[GK_STEPS];
} GkTemplate;

bool gk_decode(const uint16_t *raw, const uint16_t *base, Gaokun3Frame *frame);
bool gk_append(GkTemplate *t, const Gaokun3Frame *frame);
/* Slots are 1-based, zero means no unambiguous match. */
unsigned gk_identify(const GkTemplate *slots, const Gaokun3Frame *frame);
/* Plaintext codec. Authenticate the entire record before decoding. */
bool gk_pack(const GkTemplate *t, uint32_t uid, unsigned slot, uint8_t *out, size_t len);
bool gk_unpack(GkTemplate *t, uint32_t uid, unsigned slot, const uint8_t *in, size_t len);
void gk_erase(void *p, size_t n);
#ifdef __cplusplus
}
#endif
