/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Transport-agnostic FastRPC Host Runner for libgaokun_htp_v68_skel.so.
 * Marshals ECHO, GET_CAPS, and EXEC_GRAPH through any gk_frpc_invoke_fn
 * (direct host reference skel for offline ASan+UBSan OR libgaokun_cdsprpc
 * on real SC8280XP Hexagon v68 silicon). */
#ifndef GAOKUN_FASTRPC_RUNNER_H
#define GAOKUN_FASTRPC_RUNNER_H

#include <stddef.h>
#include <stdint.h>
#include "gaokun_fastrpc_skel.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef int32_t (*gk_frpc_invoke_fn)(void *transport_ctx, uint32_t sc, gk_remote_arg_t *pra);

typedef struct {
    gk_frpc_invoke_fn invoke;
    void             *transport_ctx;
} gk_frpc_client_t;

/* Built-in local in-process transport adapter (invokes gaokun_htp_v68_skel_invoke directly). */
int32_t gk_frpc_local_invoke(void *transport_ctx, uint32_t sc, gk_remote_arg_t *pra);

/* Method 0 (1-in/1-out): byte-for-byte echo */
int32_t gk_frpc_run_echo(const gk_frpc_client_t *c,
                         const uint8_t *in_data, uint32_t len,
                         uint8_t *out_data, uint32_t out_cap);

/* Method 0 (2-in/2-out): DSP XOR transform + CRC32 + UPCYCLE proof */
int32_t gk_frpc_run_echo_xor(const gk_frpc_client_t *c,
                             const uint8_t *in_data, uint32_t len,
                             uint8_t xor_mask,
                             uint8_t *out_data, uint32_t out_cap,
                             gk_frpc_echo_stat_t *stat_out);

/* Method 1 (0-in/1-out): query v68/HVX/HMX/VTCM capabilities & live UPCYCLE */
int32_t gk_frpc_run_get_caps(const gk_frpc_client_t *c, gk_frpc_caps_t *caps_out);

/* Method 2: execute a compiled GKGR plan with separate read-only in_ext_bufs
 * (EXT_BUF[0..n_ext_in-1]) and writable out_ext_bufs (EXT_BUF[n_ext_in..]).
 * If caller_vtcm != NULL, passes it as an explicit VTCM scratchpad outbuf;
 * otherwise uses the skel's built-in 256 KiB static VTCM arena. */
int32_t gk_frpc_run_exec_graph(const gk_frpc_client_t *c,
                               const uint8_t *plan, uint32_t plan_bytes,
                               const gaokun_npu_buf_view_t *in_ext_bufs, uint32_t n_ext_in,
                               const gaokun_npu_buf_view_t *out_ext_bufs, uint32_t n_ext_out,
                               uint8_t *caller_vtcm, uint32_t caller_vtcm_bytes,
                               uint32_t extra_flags,
                               gk_frpc_exec_resp_t *resp_out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GAOKUN_FASTRPC_RUNNER_H */
