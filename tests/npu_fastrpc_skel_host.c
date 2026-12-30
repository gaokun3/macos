/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan+UBSan verification for Qualcomm FastRPC Hexagon v68 Skeleton ABI:
 *   1. Method 0 (ECHO raw copy + XOR/CRC32/UPCYCLE transform)
 *   2. Method 1 (GET_CAPS 64B struct, op_mask, QAIC version exports)
 *   3. Method 2 (EXEC_GRAPH) E2E via gaokun_npu_builder -> gaokun_fastrpc_runner
 *      -> skel_handle_invoke / gaokun_htp_v68_skel_invoke (both built-in static
 *      VTCM arena AND caller-provided VTCM buffer) + 3-Pass DualProbe promotion
 *   4. Adversarial FastRPC safety: read-only inbuf write protection, overlapping
 *      buffers, bad scalars/handles/magic/lengths, unsupported methods. */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gaokun_fastrpc_runner.h"
#include "gaokun_fastrpc_skel.h"
#include "gaokun_npu_builder.h"
#include "npu_fwht_w8a8.h"

static uint32_t g_rng = 0xCAFEBABEu;
static float rand_sym(void) {
    uint32_t x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_rng = x;
    return ((float)(int32_t)(x & 0xFFFFu) / 32768.0f) - 1.0f;
}

static int32_t skel_alias_invoke(void *ctx, uint32_t sc, gk_remote_arg_t *pra) {
    (void)ctx;
    return skel_handle_invoke(sc, pra);
}

static void test_echo_and_get_caps(void) {
    assert(gaokun_htp_v68_skel_invoke_qaic_version == GK_FRPC_QAIC_VERSION);
    assert(skel_handle_invoke_qaic_version == GK_FRPC_QAIC_VERSION);

    gk_frpc_client_t cli = {gk_frpc_local_invoke, NULL};
    gk_frpc_client_t alias_cli = {skel_alias_invoke, NULL};

    /* Method 0 (1-in/1-out): raw echo */
    uint8_t src[137], dst[137];
    for (uint32_t i = 0u; i < sizeof(src); ++i) src[i] = (uint8_t)((i * 37u + 13u) & 0xFFu);
    memset(dst, 0, sizeof(dst));
    assert(gk_frpc_run_echo(&cli, src, sizeof(src), dst, sizeof(dst)) == GK_AEE_SUCCESS);
    assert(memcmp(src, dst, sizeof(src)) == 0);

    /* Method 0 (2-in/2-out): XOR + CRC32 + UPCYCLE via skel_handle_invoke alias */
    memset(dst, 0, sizeof(dst));
    gk_frpc_echo_stat_t st;
    assert(gk_frpc_run_echo_xor(&alias_cli, src, sizeof(src), 0x5Au, dst, sizeof(dst), &st) == GK_AEE_SUCCESS);
    assert(st.bytes_echoed == sizeof(src) && st.crc32 != 0u);
    for (uint32_t i = 0u; i < sizeof(src); ++i) assert(dst[i] == (uint8_t)(src[i] ^ 0x5Au));
    /* Standard IEEE-802.3 CRC32 check on "123456789" (mask=0x00) == 0xCBF43926 */
    const uint8_t check_in[9] = {'1','2','3','4','5','6','7','8','9'};
    uint8_t check_out[9] = {0};
    assert(gk_frpc_run_echo_xor(&cli, check_in, 9u, 0x00u, check_out, 9u, &st) == GK_AEE_SUCCESS);
    assert(st.crc32 == 0xCBF43926u);

    /* Method 1 (0-in/1-out): GET_CAPS */
    gk_frpc_caps_t caps;
    assert(gk_frpc_run_get_caps(&cli, &caps) == GK_AEE_SUCCESS);
    assert(caps.magic == GK_FRPC_CAPS_MAGIC);
    assert(caps.abi_version == GAOKUN_NPU_GRAPH_VERSION);
    assert(caps.hmx_supported == 1u);
    assert(caps.vtcm_scratch_bytes == GK_FRPC_STATIC_VTCM_BYTES);
    assert(caps.max_quant_k == 4096u);
    assert((caps.op_mask & (1u << GK_GOP_GEMM_FWHT_W8A8)) != 0u);
    assert((caps.op_mask & (1u << GK_GOP_CONV2D_HMX)) != 0u);
    assert((caps.op_mask & (1u << GK_GOP_BPR64_IO)) != 0u);
}

static void ref_layernorm(const float *x, const float *g, const float *b,
                          float *y, uint32_t rows, uint32_t D, float eps) {
    for (uint32_t r = 0u; r < rows; ++r) {
        float mean = 0.0f;
        for (uint32_t i = 0u; i < D; ++i) mean += x[r * D + i];
        mean /= (float)D;
        float var = 0.0f;
        for (uint32_t i = 0u; i < D; ++i) { float d = x[r * D + i] - mean; var += d * d; }
        float inv = 1.0f / sqrtf(var / (float)D + eps);
        for (uint32_t i = 0u; i < D; ++i) y[r * D + i] = (x[r * D + i] - mean) * inv * g[i] + b[i];
    }
}

static float ref_gelu(float x) {
    float c = 0.7978845608f * (x + 0.044715f * x * x * x);
    return 0.5f * x * (1.0f + tanhf(c));
}

/* End-to-end builder -> FastRPC runner -> skel_handle_invoke -> DualProbe */
static void test_exec_graph_e2e_dual_probe(void) {
    enum { M = 6, D = 64, H = 128 };
    float g1[D], bt1[D], w1[H * D], b1[H], w2[D * H], b2[D];
    for (int i = 0; i < D; ++i) {
        g1[i] = 1.0f + 0.15f * rand_sym(); bt1[i] = 0.05f * rand_sym(); b2[i] = 0.05f * rand_sym();
    }
    for (int i = 0; i < H; ++i) b1[i] = 0.05f * rand_sym();
    for (int i = 0; i < H * D; ++i) w1[i] = rand_sym() * 0.3f;
    for (int i = 0; i < D * H; ++i) w2[i] = rand_sym() * 0.25f;

    uint32_t sz_w1 = gk_npu_fwht_s8_packed_bytes(H, D);
    uint32_t sz_w2 = gk_npu_fwht_s8_packed_bytes(D, H);
    uint8_t *pw1 = (uint8_t *)malloc(sz_w1);
    uint8_t *pw2 = (uint8_t *)malloc(sz_w2);
    assert(pw1 && pw2);
    assert(gk_npu_pack_weights_f32(w1, H, D, 1, pw1, sz_w1) == GK_BUILD_OK);
    assert(gk_npu_pack_weights_f32(w2, D, H, 1, pw2, sz_w2) == GK_BUILD_OK);

    /* EXT_BUF[0..6] = read-only inbufs; EXT_BUF[7] = writable outbuf (y_out) */
    gk_npu_builder_t *b = (gk_npu_builder_t *)malloc(sizeof(*b));
    assert(b && gk_npu_b_init(b, 128u, 16u * 1024u) == GK_BUILD_OK);

    float x_in[M * D], y_out[M * D];
    int32_t tx  = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 0u, 0u, sizeof(x_in), 1u, 1u, M, D);
    int32_t tg1 = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 1u, 0u, sizeof(g1),   1u, 1u, 1u, D);
    int32_t tb1 = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 2u, 0u, sizeof(bt1),  1u, 1u, 1u, D);
    int32_t tw1 = gk_npu_b_add_ext(b, GK_DTYPE_HMX_V68_S8_CROUTON, 3u, 0u, sz_w1, H, D, 1u, 1u);
    int32_t tbi1= gk_npu_b_add_ext(b, GK_DTYPE_FP32, 4u, 0u, sizeof(b1),   1u, 1u, 1u, H);
    int32_t tw2 = gk_npu_b_add_ext(b, GK_DTYPE_HMX_V68_S8_CROUTON, 5u, 0u, sz_w2, D, H, 1u, 1u);
    int32_t tbi2= gk_npu_b_add_ext(b, GK_DTYPE_FP32, 6u, 0u, sizeof(b2),   1u, 1u, 1u, D);
    int32_t ty  = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 7u, 0u, sizeof(y_out), 1u, 1u, M, D);

    int32_t v_ln = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, D);
    int32_t v_h1 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, H);
    int32_t v_g1 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, H);
    int32_t v_p1 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, D);
    assert(tx >= 0 && ty >= 0 && v_p1 >= 0);

    assert(gk_npu_b_norm(b, (uint16_t)tx, (uint16_t)tg1, (uint16_t)tb1, (uint16_t)v_ln, GK_NORM_LAYER, 1e-5f) >= 0);
    assert(gk_npu_b_gemm_fwht(b, (uint16_t)v_ln, (uint16_t)tw1, (uint16_t)tbi1, (uint16_t)v_h1, GK_ACT_NONE) >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)v_h1, (uint16_t)v_g1, GK_ACT_GELU) >= 0);
    assert(gk_npu_b_gemm_fwht(b, (uint16_t)v_g1, (uint16_t)tw2, (uint16_t)tbi2, (uint16_t)v_p1, GK_ACT_NONE) >= 0);
    assert(gk_npu_b_binary(b, (uint16_t)tx, (uint16_t)v_p1, (uint16_t)ty, GK_BIN_ADD, GK_ACT_NONE) >= 0);

    uint8_t plan[4096] __attribute__((aligned(8)));
    gk_npu_build_stats_t bst;
    assert(gk_npu_b_finalize(b, plan, sizeof(plan), &bst) == GK_BUILD_OK);

    gaokun_npu_buf_view_t in_bufs[7] = {
        {(uint8_t *)x_in, sizeof(x_in)}, {(uint8_t *)g1, sizeof(g1)}, {(uint8_t *)bt1, sizeof(bt1)},
        {pw1, sz_w1}, {(uint8_t *)b1, sizeof(b1)}, {pw2, sz_w2}, {(uint8_t *)b2, sizeof(b2)},
    };
    gaokun_npu_buf_view_t out_bufs[1] = {{(uint8_t *)y_out, sizeof(y_out)}};

    gk_frpc_client_t cli = {gk_frpc_local_invoke, NULL};
    gk_dual_probe_t probe;
    gk_dual_probe_init(&probe);

    uint8_t *caller_vtcm = (uint8_t *)malloc(bst.vtcm_arena_bytes);
    assert(caller_vtcm);

    float r_ln[M * D], r_h1[M * H], r_out[M * D];
    for (int step = 0; step < 3; ++step) {
        for (int i = 0; i < M * D; ++i) x_in[i] = rand_sym() * 0.6f;
        for (int m = 0; m < M; ++m) x_in[m * D + 3] = ((m + step) & 1 ? 1.0f : -1.0f) * 24.0f;

        gk_frpc_exec_resp_t resp;
        /* Alternate built-in static 256 KiB VTCM (step 0,2) and caller-provided VTCM (step 1) */
        uint8_t *vptr = (step == 1) ? caller_vtcm : NULL;
        uint32_t vsz  = (step == 1) ? bst.vtcm_arena_bytes : 0u;
        assert(gk_frpc_run_exec_graph(&cli, plan, bst.plan_bytes,
                                      in_bufs, 7u, out_bufs, 1u,
                                      vptr, vsz, 0u, &resp) == GK_AEE_SUCCESS);
        assert(resp.graph_rc == GK_GRAPH_OK && resp.ops_executed == 5u);
        assert(resp.vtcm_used == bst.vtcm_arena_bytes);

        ref_layernorm(x_in, g1, bt1, r_ln, M, D, 1e-5f);
        for (int m = 0; m < M; ++m) {
            for (int n = 0; n < H; ++n) {
                float s = b1[n];
                for (int k = 0; k < D; ++k) s += r_ln[m * D + k] * w1[n * D + k];
                r_h1[m * H + n] = ref_gelu(s);
            }
            for (int n = 0; n < D; ++n) {
                float s = b2[n];
                for (int k = 0; k < H; ++k) s += r_h1[m * H + k] * w2[n * H + k];
                r_out[m * D + n] = x_in[m * D + n] + s;
            }
        }
        (void)gk_dual_probe_observe(&probe, r_out, y_out, M * D, 1);
    }
    assert(probe.state == GK_PROBE_PROMOTED_NPU && probe.active_tier == GK_PROBE_HMX);

    free(caller_vtcm); free(b); free(pw1); free(pw2);
}

static void test_fastrpc_adversarial_negatives(void) {
    gk_remote_arg_t pra[4];
    memset(pra, 0, sizeof(pra));

    /* Unsupported method, non-zero handles, NULL pra */
    assert(gaokun_htp_v68_skel_invoke(GK_REMOTE_SCALARS(9u, 0u, 0u), NULL) == GK_AEE_EUNSUPPORTED);
    assert(gaokun_htp_v68_skel_invoke(GK_REMOTE_SCALARS_MAKEX(0u, 0u, 1u, 1u, 1u, 0u), pra) == GK_AEE_EBADPARM);
    assert(gaokun_htp_v68_skel_invoke(GK_REMOTE_SCALARS(0u, 1u, 1u), NULL) == GK_AEE_EBADPARM);

    /* ECHO overlapping in/out & undersized outbuf */
    uint8_t buf[64] = {0};
    pra[0].buf.pv = buf; pra[0].buf.nLen = 32u;
    pra[1].buf.pv = buf + 16u; pra[1].buf.nLen = 32u;
    assert(gaokun_htp_v68_skel_invoke(GK_REMOTE_SCALARS(0u, 1u, 1u), pra) == GK_AEE_EBADPARM);
    pra[1].buf.pv = buf + 32u; pra[1].buf.nLen = 16u;
    assert(gaokun_htp_v68_skel_invoke(GK_REMOTE_SCALARS(0u, 1u, 1u), pra) == GK_AEE_EBUFFERTOOSMALL);

    /* GET_CAPS undersized buffer */
    pra[0].buf.pv = buf; pra[0].buf.nLen = 32u;
    assert(gaokun_htp_v68_skel_invoke(GK_REMOTE_SCALARS(1u, 0u, 1u), pra) == GK_AEE_EBUFFERTOOSMALL);

    /* EXEC_GRAPH: attempt to write to read-only FastRPC inbuf (ext_idx == 0 < n_ext_in == 2) MUST fail! */
    gk_npu_builder_t *b = (gk_npu_builder_t *)malloc(sizeof(*b));
    assert(b && gk_npu_b_init(b, 128u, 4096u) == GK_BUILD_OK);
    int32_t t0 = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    int32_t t1 = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 1u, 0u, 16u, 1u, 1u, 1u, 4u);
    assert(gk_npu_b_unary(b, (uint16_t)t0, (uint16_t)t1, GK_ACT_RELU) >= 0);
    uint8_t plan[1024] __attribute__((aligned(8)));
    gk_npu_build_stats_t bst;
    assert(gk_npu_b_finalize(b, plan, sizeof(plan), &bst) == GK_BUILD_OK);

    float b0[4] = {-1.0f, 2.0f, -3.0f, 4.0f}, b1[4] = {9.0f, 9.0f, 9.0f, 9.0f};
    gaokun_npu_buf_view_t both_in[2] = {{(uint8_t *)b0, sizeof(b0)}, {(uint8_t *)b1, sizeof(b1)}};
    gk_frpc_client_t cli = {gk_frpc_local_invoke, NULL};
    gk_frpc_exec_resp_t resp;
    assert(gk_frpc_run_exec_graph(&cli, plan, bst.plan_bytes,
                                  both_in, 2u, NULL, 0u,
                                  NULL, 0u, 0u, &resp) == GK_AEE_EBADPARM);
    assert(resp.graph_rc == GK_GRAPH_ERR_BOUNDS);
    /* Verify read-only b1 was NOT modified! */
    assert(b1[0] == 9.0f && b1[3] == 9.0f);

    /* Now pass b1 properly as an outbuf (n_ext_in=1, n_ext_out=1) -> MUST succeed! */
    gaokun_npu_buf_view_t in1[1] = {{(uint8_t *)b0, sizeof(b0)}};
    gaokun_npu_buf_view_t out1[1] = {{(uint8_t *)b1, sizeof(b1)}};
    assert(gk_frpc_run_exec_graph(&cli, plan, bst.plan_bytes,
                                  in1, 1u, out1, 1u,
                                  NULL, 0u, 0u, &resp) == GK_AEE_SUCCESS);
    assert(resp.graph_rc == GK_GRAPH_OK && b1[0] == 0.0f && b1[1] == 2.0f && b1[3] == 4.0f);

    /* EXEC_GRAPH: caller_vtcm overlapping an ext_buf OR out_ext overlapping in_ext MUST fail */
    assert(gk_frpc_run_exec_graph(&cli, plan, bst.plan_bytes,
                                  in1, 1u, out1, 1u,
                                  (uint8_t *)b1, sizeof(b1), 0u, &resp) == GK_AEE_EBADPARM);
    gaokun_npu_buf_view_t aliased_out[1] = {{(uint8_t *)b0, sizeof(b0)}};
    assert(gk_frpc_run_exec_graph(&cli, plan, bst.plan_bytes,
                                  in1, 1u, aliased_out, 1u,
                                  NULL, 0u, 0u, &resp) == GK_AEE_EBADPARM);

    /* EXEC_GRAPH: uint32_t wraparound regression (inbufs=3, outbufs=1, extra_vtcm=1, n_ext_out=0xFFFFFFFF) */
    {
        gk_frpc_exec_req_t wrap_req;
        memset(&wrap_req, 0, sizeof(wrap_req));
        wrap_req.magic = GK_FRPC_REQ_MAGIC;
        wrap_req.abi_version = GAOKUN_NPU_GRAPH_VERSION;
        wrap_req.flags = GK_FRPC_EXEC_FLAG_CALLER_VTCM;
        wrap_req.n_ext_in = 1u;
        wrap_req.n_ext_out = 0xFFFFFFFFu;
        gk_frpc_exec_resp_t wrap_resp;
        memset(&wrap_resp, 0, sizeof(wrap_resp));
        gk_remote_arg_t wpra[4];
        memset(wpra, 0, sizeof(wpra));
        wpra[0].buf.pv = &wrap_req;   wpra[0].buf.nLen = sizeof(wrap_req);
        wpra[1].buf.pv = plan;        wpra[1].buf.nLen = bst.plan_bytes;
        wpra[2].buf.pv = b0;          wpra[2].buf.nLen = sizeof(b0);
        wpra[3].buf.pv = &wrap_resp;  wpra[3].buf.nLen = sizeof(wrap_resp);
        assert(gaokun_htp_v68_skel_invoke(GK_REMOTE_SCALARS(2u, 3u, 1u), wpra) == GK_AEE_EBADPARM);
        /* Also test outbufs=1 with extra_vtcm=1, n_ext_in=0, n_ext_out=0 */
        wrap_req.n_ext_in = 0u;
        wrap_req.n_ext_out = 0u;
        wpra[2].buf.pv = &wrap_resp;  wpra[2].buf.nLen = sizeof(wrap_resp);
        assert(gaokun_htp_v68_skel_invoke(GK_REMOTE_SCALARS(2u, 2u, 1u), wpra) == GK_AEE_EBADPARM);
    }

    free(b);
}

static void test_handle64_modver10_lifecycle(void) {
    assert(gaokun_htp_v68_skel_handle_invoke_qaic_version == GK_FRPC_QAIC_VERSION);
    assert(GK_FRPC_SC_HANDLE64_OPEN == 0x00020001u);
    assert(GK_FRPC_SC_HANDLE64_CLOSE == 0x01000010u);

    /* Simulate exact fastrpc_shell_unsigned_3 mod_table_open (handle=0, sc=0x00020001) */
    const char uri[] =
        "file:///libgaokun_htp_v68_skel.so?gaokun_htp_v68_skel_invoke&_modver=1.0&_dom=cdsp";
    uint32_t uri_len = (uint32_t)sizeof(uri);
    gk_remote_arg_t open_pra[3];
    memset(open_pra, 0, sizeof(open_pra));
    open_pra[0].buf.pv = &uri_len;
    open_pra[0].buf.nLen = sizeof(uri_len);
    open_pra[1].buf.pv = (void *)(uintptr_t)uri;
    open_pra[1].buf.nLen = sizeof(uri);
    open_pra[2].h64 = 0ULL;

    assert(gaokun_htp_v68_skel_handle_invoke(0ULL, GK_FRPC_SC_HANDLE64_OPEN, open_pra) ==
           GK_AEE_SUCCESS);
    const uint64_t h1 = open_pra[2].h64;
    assert(h1 != 0ULL && (h1 & 0xFFFFFFFF00000000ULL) == GK_FRPC_HANDLE64_PREFIX);

    /* Second open produces a distinct non-zero handle */
    open_pra[2].h64 = 0ULL;
    assert(gaokun_htp_v68_skel_handle_invoke(0ULL, GK_FRPC_SC_HANDLE64_OPEN, open_pra) ==
           GK_AEE_SUCCESS);
    const uint64_t h2 = open_pra[2].h64;
    assert(h2 != 0ULL && h2 != h1 && (h2 & 0xFFFFFFFF00000000ULL) == GK_FRPC_HANDLE64_PREFIX);

    /* User method via 3-arg mod_table_invoke (handle=h1, oin=0, oout=0) */
    gk_frpc_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    gk_remote_arg_t caps_pra[1];
    memset(caps_pra, 0, sizeof(caps_pra));
    caps_pra[0].buf.pv = &caps;
    caps_pra[0].buf.nLen = sizeof(caps);
    assert(gaokun_htp_v68_skel_handle_invoke(h1, GK_REMOTE_SCALARS(GK_FRPC_METHOD_GET_CAPS, 0u, 1u),
                                             caps_pra) == GK_AEE_SUCCESS);
    assert(caps.magic == GK_FRPC_CAPS_MAGIC && caps.abi_version == GAOKUN_NPU_GRAPH_VERSION);

    /* User method with null handle=0 MUST fail */
    assert(gaokun_htp_v68_skel_handle_invoke(0ULL, GK_REMOTE_SCALARS(GK_FRPC_METHOD_GET_CAPS, 0u, 1u),
                                             caps_pra) == GK_AEE_EBADPARM);

    /* Null pra for _open / _close MUST fail */
    assert(gaokun_htp_v68_skel_handle_invoke(0ULL, GK_FRPC_SC_HANDLE64_OPEN, NULL) ==
           GK_AEE_EBADPARM);
    assert(gaokun_htp_v68_skel_handle_invoke(0ULL, GK_FRPC_SC_HANDLE64_CLOSE, NULL) ==
           GK_AEE_EBADPARM);

    /* Simulate exact fastrpc_shell_unsigned_3 mod_table_close (handle=0, pra[0].h64=saved) */
    gk_remote_arg_t close_pra[1];
    memset(close_pra, 0, sizeof(close_pra));
    close_pra[0].h64 = 0ULL;
    assert(gaokun_htp_v68_skel_handle_invoke(0ULL, GK_FRPC_SC_HANDLE64_CLOSE, close_pra) ==
           GK_AEE_EBADPARM);
    close_pra[0].h64 = h1;
    assert(gaokun_htp_v68_skel_handle_invoke(0ULL, GK_FRPC_SC_HANDLE64_CLOSE, close_pra) ==
           GK_AEE_SUCCESS);
    close_pra[0].h64 = h2;
    assert(gaokun_htp_v68_skel_handle_invoke(0ULL, GK_FRPC_SC_HANDLE64_CLOSE, close_pra) ==
           GK_AEE_SUCCESS);
}

int main(void) {
    test_handle64_modver10_lifecycle();
    test_echo_and_get_caps();
    test_exec_graph_e2e_dual_probe();
    test_fastrpc_adversarial_negatives();
    puts("PASS npu_fastrpc_skel_host (FastRPC _modver=1.0 handle64 open/close, ECHO/XOR+CRC32, GET_CAPS, EXEC_GRAPH static+caller VTCM + DualProbe + RO inbuf guard)");
    return 0;
}
