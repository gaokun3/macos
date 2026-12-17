// SPDX-License-Identifier: GPL-2.0-only
#pragma once
#include <stdint.h>
#include <stddef.h>
struct GkContact {
    int x,y,id;
    bool palm;
};
#ifdef __cplusplus
extern "C" {
#endif
size_t gk_hx_state_size(void);
void gk_hx_begin(void *state);
int gk_hx_decode(void *state,const uint16_t *frame,size_t length,struct GkContact contacts[10]);
#ifdef __cplusplus
}
#endif
