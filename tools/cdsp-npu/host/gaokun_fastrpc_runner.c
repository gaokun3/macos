/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Transport-agnostic FastRPC Host Runner implementation. */
#include "gaokun_fastrpc_runner.h"

#include <string.h>

int32_t gk_frpc_local_invoke(void *transport_ctx, uint32_t sc, gk_remote_arg_t *pra) {
    (void)transport_ctx;
    return gaokun_htp_v68_skel_invoke(sc, pra);
}

int32_t gk_frpc_run_echo(const gk_frpc_client_t *c,
                         const uint8_t *in_data, uint32_t len,
                         uint8_t *out_data, uint32_t out_cap) {
    if (!c || !c->invoke || !in_data || !out_data || len == 0u) return GK_AEE_EBADPARM;
    if (out_cap < len) return GK_AEE_EBUFFERTOOSMALL;
    gk_remote_arg_t pra[2];
    memset(pra, 0, sizeof(pra));
    pra[0].buf.pv = (void *)(uintptr_t)in_data;
    pra[0].buf.nLen = len;
    pra[1].buf.pv = out_data;
    pra[1].buf.nLen = out_cap;
    return c->invoke(c->transport_ctx, GK_REMOTE_SCALARS(GK_FRPC_METHOD_ECHO, 1u, 1u), pra);
}

int32_t gk_frpc_run_echo_xor(const gk_frpc_client_t *c,
                             const uint8_t *in_data, uint32_t len,
                             uint8_t xor_mask,
                             uint8_t *out_data, uint32_t out_cap,
                             gk_frpc_echo_stat_t *stat_out) {
    if (!c || !c->invoke || !in_data || !out_data || !stat_out || len == 0u)
        return GK_AEE_EBADPARM;
    if (out_cap < len) return GK_AEE_EBUFFERTOOSMALL;
    uint32_t mask32 = (uint32_t)xor_mask;
    memset(stat_out, 0, sizeof(*stat_out));
    gk_remote_arg_t pra[4];
    memset(pra, 0, sizeof(pra));
    pra[0].buf.pv = (void *)(uintptr_t)in_data;
    pra[0].buf.nLen = len;
    pra[1].buf.pv = &mask32;
    pra[1].buf.nLen = sizeof(mask32);
    pra[2].buf.pv = out_data;
    pra[2].buf.nLen = out_cap;
    pra[3].buf.pv = stat_out;
    pra[3].buf.nLen = sizeof(*stat_out);
    return c->invoke(c->transport_ctx, GK_REMOTE_SCALARS(GK_FRPC_METHOD_ECHO, 2u, 2u), pra);
}

int32_t gk_frpc_run_get_caps(const gk_frpc_client_t *c, gk_frpc_caps_t *caps_out) {
    if (!c || !c->invoke || !caps_out) return GK_AEE_EBADPARM;
    memset(caps_out, 0, sizeof(*caps_out));
    gk_remote_arg_t pra[1];
    memset(pra, 0, sizeof(pra));
    pra[0].buf.pv = caps_out;
    pra[0].buf.nLen = sizeof(*caps_out);
    int32_t rc = c->invoke(c->transport_ctx, GK_REMOTE_SCALARS(GK_FRPC_METHOD_GET_CAPS, 0u, 1u), pra);
    if (rc != GK_AEE_SUCCESS) return rc;
    if (caps_out->magic != GK_FRPC_CAPS_MAGIC || caps_out->abi_version != GAOKUN_NPU_GRAPH_VERSION)
        return GK_AEE_EFAILED;
    return GK_AEE_SUCCESS;
}

int32_t gk_frpc_run_exec_graph(const gk_frpc_client_t *c,
                               const uint8_t *plan, uint32_t plan_bytes,
                               const gaokun_npu_buf_view_t *in_ext_bufs, uint32_t n_ext_in,
                               const gaokun_npu_buf_view_t *out_ext_bufs, uint32_t n_ext_out,
                               uint8_t *caller_vtcm, uint32_t caller_vtcm_bytes,
                               uint32_t extra_flags,
                               gk_frpc_exec_resp_t *resp_out) {
    if (!c || !c->invoke || !plan || plan_bytes == 0u || !resp_out) return GK_AEE_EBADPARM;
    if ((n_ext_in > 0u && !in_ext_bufs) || (n_ext_out > 0u && !out_ext_bufs))
        return GK_AEE_EBADPARM;
    if ((uint64_t)n_ext_in + (uint64_t)n_ext_out > GK_FRPC_MAX_EXT_BUFS)
        return GK_AEE_EBADPARM;
    if (caller_vtcm && caller_vtcm_bytes == 0u) return GK_AEE_EBADPARM;
    if (!caller_vtcm && caller_vtcm_bytes != 0u) return GK_AEE_EBADPARM;

    const uint32_t use_vtcm = caller_vtcm ? 1u : 0u;
    if (extra_flags & ~GK_FRPC_EXEC_FLAG_ALLOW_INBUF0_PROF) return GK_AEE_EBADPARM;
    uint32_t flags = extra_flags | (use_vtcm ? GK_FRPC_EXEC_FLAG_CALLER_VTCM : 0u);

    gk_frpc_exec_req_t req;
    memset(&req, 0, sizeof(req));
    req.magic = GK_FRPC_REQ_MAGIC;
    req.abi_version = GAOKUN_NPU_GRAPH_VERSION;
    req.flags = flags;
    req.n_ext_in = n_ext_in;
    req.n_ext_out = n_ext_out;

    memset(resp_out, 0, sizeof(*resp_out));

    /* Max args = 2 (req, plan) + 32 (ext) + 1 (resp) + 1 (caller_vtcm) = 36 */
    gk_remote_arg_t pra[GK_FRPC_MAX_EXT_BUFS + 4u];
    memset(pra, 0, sizeof(pra));

    uint32_t idx = 0u;
    pra[idx].buf.pv = &req;
    pra[idx].buf.nLen = sizeof(req);
    ++idx;
    pra[idx].buf.pv = (void *)(uintptr_t)plan;
    pra[idx].buf.nLen = plan_bytes;
    ++idx;
    for (uint32_t i = 0u; i < n_ext_in; ++i) {
        if (!in_ext_bufs[i].data || in_ext_bufs[i].size == 0u) return GK_AEE_EBADPARM;
        pra[idx].buf.pv = in_ext_bufs[i].data;
        pra[idx].buf.nLen = in_ext_bufs[i].size;
        ++idx;
    }
    const uint32_t inbufs = idx;

    pra[idx].buf.pv = resp_out;
    pra[idx].buf.nLen = sizeof(*resp_out);
    ++idx;
    for (uint32_t i = 0u; i < n_ext_out; ++i) {
        if (!out_ext_bufs[i].data || out_ext_bufs[i].size == 0u) return GK_AEE_EBADPARM;
        pra[idx].buf.pv = out_ext_bufs[i].data;
        pra[idx].buf.nLen = out_ext_bufs[i].size;
        ++idx;
    }
    if (use_vtcm) {
        pra[idx].buf.pv = caller_vtcm;
        pra[idx].buf.nLen = caller_vtcm_bytes;
        ++idx;
    }
    const uint32_t outbufs = idx - inbufs;
    const uint32_t sc = GK_REMOTE_SCALARS(GK_FRPC_METHOD_EXEC_GRAPH, inbufs, outbufs);
    int32_t rc = c->invoke(c->transport_ctx, sc, pra);
    if (rc != GK_AEE_SUCCESS) return rc;
    if (resp_out->magic != GK_FRPC_RESP_MAGIC || resp_out->abi_version != GAOKUN_NPU_GRAPH_VERSION)
        return GK_AEE_EFAILED;
    return GK_AEE_SUCCESS;
}
