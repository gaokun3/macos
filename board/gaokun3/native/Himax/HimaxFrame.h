// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
struct GkContact {
    int x,y,id;
    bool palm;
};
#ifdef __cplusplus
extern "C" {
#endif
size_t gk_hx_state_size(void);
void gk_hx_begin(void *state);
bool gk_hx_starting(const void *state);
bool gk_hx_frame_quiet(const void *state);
// Consecutive accepted contact frames only. A zero interval selects
// the upstream nominal frequency, including the first sample of a tap.
unsigned gk_hx_set_interval(void *state, uint64_t nanoseconds);
// Verify marker + 16-bit checksum and compute a 64-bit FNV-1a fingerprint
// over the checked 5060-byte payload. Returns 0 valid, -1 header, -2 sum.
int gk_hx_frame_hash(const uint16_t *frame, size_t length, uint64_t *hashOut);
int gk_hx_decode(void *state,const uint16_t *frame,size_t length,struct GkContact contacts[10]);
#ifdef __cplusplus
}
#endif
