/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* End-to-End Offline Verification of L2 Graph Compiler (gaokun_npu_builder)
 * -> GKGR Validator -> Hexagon v68 Graph VM -> 3-Pass DualProbe:
 *   1. 2-Layer Transformer FFN w/ 40x channel outliers, FP32 & FP16 packed weights,
 *      residual skip connections, VTCM liveness reuse, and DualProbe HMX promotion.
 *   2. MobileNet-style Vision Pipeline (BPR64_IO non-aligned W=7 -> Conv2D_HMX ->
 *      DWConv2D_F16 -> ReLU -> Conv2D_HMX 1x1 -> AvgPool2D -> BPR64_IO tail-zero)
 *      with VTCM reuse and DualProbe HMX promotion.
 *   3. Adversarial builder / VTCM budget / SSA / alignment / NaN-weight / profiling tests. */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gaokun_npu_builder.h"
#include "gaokun_npu_graph.h"
#include "npu_fwht_w8a8.h"

static uint32_t g_rng = 0x2468ACE1u;
static float rand_sym(void) {
    uint32_t x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_rng = x;
    return ((float)(int32_t)(x & 0xFFFFu) / 32768.0f) - 1.0f;
}

/* Independent standard-libm FP32 reference helpers */
static void ref_layernorm(const float *x, const float *gamma, const float *beta,
                          float *y, uint32_t rows, uint32_t D, float eps) {
    for (uint32_t r = 0u; r < rows; ++r) {
        const float *xr = x + r * D;
        float *yr = y + r * D;
        float mean = 0.0f;
        for (uint32_t i = 0u; i < D; ++i) mean += xr[i];
        mean /= (float)D;
        float var = 0.0f;
        for (uint32_t i = 0u; i < D; ++i) {
            float d = xr[i] - mean;
            var += d * d;
        }
        float inv = 1.0f / sqrtf(var / (float)D + eps);
        for (uint32_t i = 0u; i < D; ++i) {
            yr[i] = (xr[i] - mean) * inv * gamma[i] + beta[i];
        }
    }
}

static float ref_gelu(float x) {
    float c = 0.7978845608f * (x + 0.044715f * x * x * x);
    return 0.5f * x * (1.0f + tanhf(c));
}

static void ref_gemm_nt(const float *x, const float *w, const float *bias,
                        float *y, uint32_t M, uint32_t K, uint32_t N) {
    for (uint32_t m = 0u; m < M; ++m) {
        for (uint32_t n = 0u; n < N; ++n) {
            float acc = bias[n];
            for (uint32_t k = 0u; k < K; ++k) acc += x[m * K + k] * w[n * K + k];
            y[m * N + n] = acc;
        }
    }
}

static void ref_conv2d(const float *x, const float *w, const float *b, float *y,
                       uint32_t Cin, uint32_t Cout, uint32_t H, uint32_t W,
                       uint32_t KH, uint32_t KW, uint32_t sh, uint32_t sw,
                       uint32_t ph, uint32_t pw, int relu6) {
    const uint32_t Hout = (H + 2u * ph - KH) / sh + 1u;
    const uint32_t Wout = (W + 2u * pw - KW) / sw + 1u;
    for (uint32_t oc = 0u; oc < Cout; ++oc) {
        for (uint32_t oh = 0u; oh < Hout; ++oh) {
            for (uint32_t ow = 0u; ow < Wout; ++ow) {
                float acc = b[oc];
                for (uint32_t ic = 0u; ic < Cin; ++ic) {
                    for (uint32_t kh = 0u; kh < KH; ++kh) {
                        int32_t ih = (int32_t)(oh * sh + kh) - (int32_t)ph;
                        if (ih < 0 || ih >= (int32_t)H) continue;
                        for (uint32_t kw = 0u; kw < KW; ++kw) {
                            int32_t iw = (int32_t)(ow * sw + kw) - (int32_t)pw;
                            if (iw < 0 || iw >= (int32_t)W) continue;
                            acc += x[(ic * H + (uint32_t)ih) * W + (uint32_t)iw] *
                                   w[((oc * Cin + ic) * KH + kh) * KW + kw];
                        }
                    }
                }
                if (relu6) {
                    if (acc < 0.0f) acc = 0.0f;
                    else if (acc > 6.0f) acc = 6.0f;
                }
                y[(oc * Hout + oh) * Wout + ow] = acc;
            }
        }
    }
}

static void ref_dwconv2d(const float *x, const float *w, const float *b, float *y,
                         uint32_t C, uint32_t H, uint32_t W, uint32_t KH, uint32_t KW,
                         uint32_t ph, uint32_t pw) {
    for (uint32_t c = 0u; c < C; ++c) {
        for (uint32_t oh = 0u; oh < H; ++oh) {
            for (uint32_t ow = 0u; ow < W; ++ow) {
                float acc = b[c];
                for (uint32_t kh = 0u; kh < KH; ++kh) {
                    int32_t ih = (int32_t)(oh + kh) - (int32_t)ph;
                    if (ih < 0 || ih >= (int32_t)H) continue;
                    for (uint32_t kw = 0u; kw < KW; ++kw) {
                        int32_t iw = (int32_t)(ow + kw) - (int32_t)pw;
                        if (iw < 0 || iw >= (int32_t)W) continue;
                        acc += x[(c * H + (uint32_t)ih) * W + (uint32_t)iw] *
                               w[(c * KH + kh) * KW + kw];
                    }
                }
                y[(c * H + oh) * W + ow] = acc;
            }
        }
    }
}

/* -------------------------------------------------------------------------
 * 1. End-to-End 2-Layer Transformer FFN with Residual Skips + 40x Outliers
 *    Layer 1 uses FP32 offline weight packer; Layer 2 uses FP16 weight packer.
 * ------------------------------------------------------------------------- */
static void test_e2e_transformer_ffn_2layer(void) {
    enum { M = 8, D = 64, H = 128 };
    float g1[D], bt1[D], w1[H * D], b1[H], w2[D * H], b2[D];
    float g2[D], bt2[D], w3[H * D], b3[H], w4[D * H], b4[D];
    uint16_t w3_f16[H * D], w4_f16[D * H];

    for (int i = 0; i < D; ++i) {
        g1[i] = 0.9f + 0.2f * rand_sym(); bt1[i] = 0.05f * rand_sym();
        g2[i] = 1.0f + 0.2f * rand_sym(); bt2[i] = 0.05f * rand_sym();
        b2[i] = 0.05f * rand_sym();       b4[i]  = 0.05f * rand_sym();
    }
    for (int i = 0; i < H; ++i) { b1[i] = 0.05f * rand_sym(); b3[i] = 0.05f * rand_sym(); }
    for (int i = 0; i < H * D; ++i) {
        w1[i] = rand_sym() * 0.28f;
        w3[i] = rand_sym() * 0.28f;
        w3_f16[i] = gk_f32_to_f16(w3[i]);
    }
    for (int i = 0; i < D * H; ++i) {
        w2[i] = rand_sym() * 0.22f;
        w4[i] = rand_sym() * 0.22f;
        w4_f16[i] = gk_f32_to_f16(w4[i]);
    }

    uint32_t sz_hd = gk_npu_fwht_s8_packed_bytes(H, D);
    uint32_t sz_dh = gk_npu_fwht_s8_packed_bytes(D, H);
    uint8_t *pw1 = (uint8_t *)malloc(sz_hd);
    uint8_t *pw2 = (uint8_t *)malloc(sz_dh);
    uint8_t *pw3 = (uint8_t *)malloc(sz_hd);
    uint8_t *pw4 = (uint8_t *)malloc(sz_dh);
    assert(pw1 && pw2 && pw3 && pw4);

    assert(gk_npu_pack_weights_f32(w1, H, D, 1, pw1, sz_hd) == GK_BUILD_OK);
    assert(gk_npu_pack_weights_f32(w2, D, H, 1, pw2, sz_dh) == GK_BUILD_OK);
    assert(gk_npu_pack_weights_f16(w3_f16, H, D, 1, pw3, sz_hd) == GK_BUILD_OK);
    assert(gk_npu_pack_weights_f16(w4_f16, D, H, 1, pw4, sz_dh) == GK_BUILD_OK);

    /* Pack weights & params into a single EXT_BUF[1] blob, I/O in EXT_BUF[0] and [2] */
    float x_in[M * D], y_out[M * D];
    uint8_t ext0[sizeof(x_in) + 256u] __attribute__((aligned(8)));
    memset(ext0, 0, sizeof(ext0));
    uint32_t prof_off = (uint32_t)((sizeof(x_in) + 7u) & ~7u);

    gk_npu_builder_t *b = (gk_npu_builder_t *)malloc(sizeof(*b));
    assert(b && gk_npu_b_init(b, 128u, 16u * 1024u) == GK_BUILD_OK);
    assert(gk_npu_b_enable_prof(b, prof_off) == GK_BUILD_OK);

    int32_t tx  = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 0u, 0u, sizeof(x_in), 1u, 1u, M, D);
    int32_t tg1 = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 1u, 0u, sizeof(g1),   1u, 1u, 1u, D);
    int32_t tb1 = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 2u, 0u, sizeof(bt1),  1u, 1u, 1u, D);
    int32_t tw1 = gk_npu_b_add_ext(b, GK_DTYPE_HMX_V68_S8_CROUTON, 3u, 0u, sz_hd, H, D, 1u, 1u);
    int32_t tbi1= gk_npu_b_add_ext(b, GK_DTYPE_FP32, 4u, 0u, sizeof(b1),   1u, 1u, 1u, H);
    int32_t tw2 = gk_npu_b_add_ext(b, GK_DTYPE_HMX_V68_S8_CROUTON, 5u, 0u, sz_dh, D, H, 1u, 1u);
    int32_t tbi2= gk_npu_b_add_ext(b, GK_DTYPE_FP32, 6u, 0u, sizeof(b2),   1u, 1u, 1u, D);
    int32_t tg2 = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 7u, 0u, sizeof(g2),   1u, 1u, 1u, D);
    int32_t tb2 = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 8u, 0u, sizeof(bt2),  1u, 1u, 1u, D);
    int32_t tw3 = gk_npu_b_add_ext(b, GK_DTYPE_HMX_V68_S8_CROUTON, 9u, 0u, sz_hd, H, D, 1u, 1u);
    int32_t tbi3= gk_npu_b_add_ext(b, GK_DTYPE_FP32, 10u, 0u, sizeof(b3),  1u, 1u, 1u, H);
    int32_t tw4 = gk_npu_b_add_ext(b, GK_DTYPE_HMX_V68_S8_CROUTON, 11u, 0u, sz_dh, D, H, 1u, 1u);
    int32_t tbi4= gk_npu_b_add_ext(b, GK_DTYPE_FP32, 12u, 0u, sizeof(b4),  1u, 1u, 1u, D);
    int32_t ty  = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 13u, 0u, sizeof(y_out), 1u, 1u, M, D);

    /* 9 intermediate VTCM tensors — naive sum = 24 KiB, liveness packed <= 10 KiB! */
    int32_t v_ln1 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, D); /* 2048 B */
    int32_t v_h1  = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, H); /* 4096 B */
    int32_t v_g1  = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, H); /* 4096 B */
    int32_t v_p1  = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, D); /* 2048 B */
    int32_t v_r1  = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, D); /* 2048 B (skip live across L2!) */
    int32_t v_ln2 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, D); /* 2048 B */
    int32_t v_h2  = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, H); /* 4096 B */
    int32_t v_g2  = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, H); /* 4096 B */
    int32_t v_p2  = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, M, D); /* 2048 B */
    assert(tx >= 0 && ty >= 0 && v_p2 >= 0);

    assert(gk_npu_b_norm(b, (uint16_t)tx, (uint16_t)tg1, (uint16_t)tb1, (uint16_t)v_ln1, GK_NORM_LAYER, 1e-5f) >= 0);
    assert(gk_npu_b_gemm_fwht(b, (uint16_t)v_ln1, (uint16_t)tw1, (uint16_t)tbi1, (uint16_t)v_h1, GK_ACT_NONE) >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)v_h1, (uint16_t)v_g1, GK_ACT_GELU) >= 0);
    assert(gk_npu_b_gemm_fwht(b, (uint16_t)v_g1, (uint16_t)tw2, (uint16_t)tbi2, (uint16_t)v_p1, GK_ACT_NONE) >= 0);
    assert(gk_npu_b_binary(b, (uint16_t)tx, (uint16_t)v_p1, (uint16_t)v_r1, GK_BIN_ADD, GK_ACT_NONE) >= 0);

    assert(gk_npu_b_norm(b, (uint16_t)v_r1, (uint16_t)tg2, (uint16_t)tb2, (uint16_t)v_ln2, GK_NORM_LAYER, 1e-5f) >= 0);
    assert(gk_npu_b_gemm_fwht(b, (uint16_t)v_ln2, (uint16_t)tw3, (uint16_t)tbi3, (uint16_t)v_h2, GK_ACT_NONE) >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)v_h2, (uint16_t)v_g2, GK_ACT_GELU) >= 0);
    assert(gk_npu_b_gemm_fwht(b, (uint16_t)v_g2, (uint16_t)tw4, (uint16_t)tbi4, (uint16_t)v_p2, GK_ACT_NONE) >= 0);
    assert(gk_npu_b_binary(b, (uint16_t)v_r1, (uint16_t)v_p2, (uint16_t)ty, GK_BIN_ADD, GK_ACT_NONE) >= 0);

    uint8_t plan[4096] __attribute__((aligned(8)));
    gk_npu_build_stats_t st;
    assert(gk_npu_b_finalize(b, plan, sizeof(plan), &st) == GK_BUILD_OK);
    /* Prove dramatic VTCM peak reduction via liveness packing:
     * Naive sum = 26,624 B (which EXCEEDS our 16 KiB budget!), packed <= 12,288 B! */
    assert(st.vtcm_naive_bytes == 26624u);
    assert(st.vtcm_arena_bytes <= 12288u);
    assert(st.vtcm_arena_bytes < st.vtcm_naive_bytes / 2u);
    assert(st.vtcm_reuse_count >= 5u);

    /* Exhaustive pairwise liveness-disjointness & 128B alignment proof on serialized plan */
    {
        const gaokun_npu_graph_hdr_t *ph = (const gaokun_npu_graph_hdr_t *)plan;
        const gaokun_npu_tensor_t *pt = (const gaokun_npu_tensor_t *)(plan + sizeof(*ph));
        for (uint32_t i = 0u; i < ph->n_tensors; ++i) {
            if (!b->is_vtcm[i]) continue;
            assert((pt[i].byte_offset & 127u) == 0u);
            int32_t si = b->def_op[i];
            int32_t ei = (b->last_use_op[i] >= si) ? b->last_use_op[i] : si;
            for (uint32_t j = i + 1u; j < ph->n_tensors; ++j) {
                if (!b->is_vtcm[j]) continue;
                int32_t sj = b->def_op[j];
                int32_t ej = (b->last_use_op[j] >= sj) ? b->last_use_op[j] : sj;
                if (si <= ej && sj <= ei) {
                    assert(!gk_npu_ranges_overlap((uint64_t)pt[i].byte_offset, (uint64_t)pt[i].byte_size,
                                                  (uint64_t)pt[j].byte_offset, (uint64_t)pt[j].byte_size));
                }
            }
        }
    }

    uint8_t *vtcm = (uint8_t *)malloc(st.vtcm_arena_bytes);
    assert(vtcm);
    gaokun_npu_buf_view_t bufs[14] = {
        {ext0, sizeof(ext0)}, {(uint8_t *)g1, sizeof(g1)}, {(uint8_t *)bt1, sizeof(bt1)},
        {pw1, sz_hd}, {(uint8_t *)b1, sizeof(b1)}, {pw2, sz_dh}, {(uint8_t *)b2, sizeof(b2)},
        {(uint8_t *)g2, sizeof(g2)}, {(uint8_t *)bt2, sizeof(bt2)},
        {pw3, sz_hd}, {(uint8_t *)b3, sizeof(b3)}, {pw4, sz_dh}, {(uint8_t *)b4, sizeof(b4)},
        {(uint8_t *)y_out, sizeof(y_out)},
    };
    gaokun_npu_exec_ctx_t ctx = {bufs, 14u, vtcm, st.vtcm_arena_bytes};
    assert(gk_npu_validate_graph(plan, st.plan_bytes, &ctx) == GK_GRAPH_OK);

    /* Run 4 distinct input batches w/ 40x channel outliers through 3-pass DualProbe */
    gk_dual_probe_t probe;
    gk_dual_probe_init(&probe);

    float r_ln1[M * D], r_h1[M * H], r_p1[M * D], r_r1[M * D];
    float r_ln2[M * D], r_h2[M * H], r_p2[M * D], r_out[M * D];

    for (int step = 0; step < 4; ++step) {
        for (int i = 0; i < M * D; ++i) x_in[i] = rand_sym() * 0.6f;
        /* Inject 40x channel outliers (ViT / LLM activation profile) */
        for (int m = 0; m < M; ++m) {
            x_in[m * D + 5]  = ((m + step) & 1 ? 1.0f : -1.0f) * 24.0f;
            x_in[m * D + 37] = ((m + step) & 1 ? -1.0f : 1.0f) * 20.0f;
        }
        memcpy(ext0, x_in, sizeof(x_in));
        memset(vtcm, 0xCC, st.vtcm_arena_bytes);
        assert(gk_npu_v68_exec_graph(plan, st.plan_bytes, &ctx) == GK_GRAPH_OK);

        /* Verify profiling buffer populated monotonically */
        const uint64_t *prof = (const uint64_t *)(ext0 + prof_off);
        assert(prof[0] > 0ULL && prof[10] >= prof[0]);

        /* Independent pure FP32 reference */
        ref_layernorm(x_in, g1, bt1, r_ln1, M, D, 1e-5f);
        ref_gemm_nt(r_ln1, w1, b1, r_h1, M, D, H);
        for (int i = 0; i < M * H; ++i) r_h1[i] = ref_gelu(r_h1[i]);
        ref_gemm_nt(r_h1, w2, b2, r_p1, M, H, D);
        for (int i = 0; i < M * D; ++i) r_r1[i] = x_in[i] + r_p1[i];

        ref_layernorm(r_r1, g2, bt2, r_ln2, M, D, 1e-5f);
        ref_gemm_nt(r_ln2, w3, b3, r_h2, M, D, H);
        for (int i = 0; i < M * H; ++i) r_h2[i] = ref_gelu(r_h2[i]);
        ref_gemm_nt(r_h2, w4, b4, r_p2, M, H, D);
        for (int i = 0; i < M * D; ++i) r_out[i] = r_r1[i] + r_p2[i];

        uint32_t state = gk_dual_probe_observe(&probe, r_out, y_out, M * D, 1);
        if (step < 2) assert(state == GK_PROBE_HMX);
        else assert(state == GK_PROBE_PROMOTED_NPU);
    }
    assert(probe.state == GK_PROBE_PROMOTED_NPU && probe.active_tier == GK_PROBE_HMX);
    assert(probe.demotions == 0u && probe.last_cos >= 0.997f && probe.last_rel_l2 <= 0.05f);

    free(vtcm); free(b); free(pw1); free(pw2); free(pw3); free(pw4);
}

/* -------------------------------------------------------------------------
 * 2. End-to-End MobileNet-Style Vision Pipeline with Non-Aligned BPR64_IO
 *    BPR64_IO(unpack) -> Conv2D_HMX(3x3) -> DWConv2D(3x3) -> ReLU ->
 *    Conv2D_HMX(1x1) -> AvgPool2D(2x2) -> BPR64_IO(pack + zero tail)
 * ------------------------------------------------------------------------- */
static void test_e2e_mobilenet_bpr64_pipeline(void) {
    enum { Cin = 4, Cmid = 12, Cout = 8, H = 6, W = 7, Hp = 3, Wp = 3 };
    const uint32_t in_row_bytes  = W * 2u;                  /* 14 B (non-64B aligned!) */
    const uint32_t in_bpr        = (in_row_bytes + 63u) & ~63u;  /* 64 B */
    const uint32_t out_row_bytes = Wp * 2u;                 /* 6 B (non-64B aligned!) */
    const uint32_t out_bpr       = (out_row_bytes + 63u) & ~63u; /* 64 B */
    const uint32_t surf_in_sz    = Cin * H * in_bpr;
    const uint32_t surf_out_sz   = Cout * Hp * out_bpr;

    float w_exp[Cmid * Cin * 9], b_exp[Cmid];
    float w_dw[Cmid * 9], b_dw[Cmid];
    float w_proj[Cout * Cmid], b_proj[Cout];
    for (int i = 0; i < Cmid * Cin * 9; ++i) w_exp[i] = rand_sym() * 0.35f;
    for (int i = 0; i < Cmid; ++i) { b_exp[i] = 0.05f * rand_sym(); b_dw[i] = 0.05f * rand_sym(); }
    for (int i = 0; i < Cmid * 9; ++i) w_dw[i] = rand_sym() * 0.35f;
    for (int i = 0; i < Cout * Cmid; ++i) w_proj[i] = rand_sym() * 0.4f;
    for (int i = 0; i < Cout; ++i) b_proj[i] = 0.05f * rand_sym();

    uint32_t sz_exp  = gk_npu_fwht_s8_packed_bytes(Cmid, Cin * 9u);
    uint32_t sz_proj = gk_npu_fwht_s8_packed_bytes(Cout, Cmid);
    uint8_t *pw_exp  = (uint8_t *)malloc(sz_exp);
    uint8_t *pw_proj = (uint8_t *)malloc(sz_proj);
    uint8_t *surf_in = (uint8_t *)malloc(surf_in_sz);
    uint8_t *surf_out= (uint8_t *)malloc(surf_out_sz);
    assert(pw_exp && pw_proj && surf_in && surf_out);
    assert(gk_npu_pack_conv2d_weights_f32(w_exp, Cmid, Cin, 3u, 3u, 1, pw_exp, sz_exp) == GK_BUILD_OK);
    assert(gk_npu_pack_conv2d_weights_f32(w_proj, Cout, Cmid, 1u, 1u, 1, pw_proj, sz_proj) == GK_BUILD_OK);

    gk_npu_builder_t *b = (gk_npu_builder_t *)malloc(sizeof(*b));
    assert(b && gk_npu_b_init(b, 64u, 8u * 1024u) == GK_BUILD_OK);

    int32_t t_sin  = gk_npu_b_add_ext(b, GK_DTYPE_FP16, 0u, 0u, surf_in_sz,  1u, Cin,  H,  W);
    int32_t t_wexp = gk_npu_b_add_ext(b, GK_DTYPE_HMX_V68_S8_CROUTON, 1u, 0u, sz_exp, Cmid, Cin, 3u, 3u);
    int32_t t_bexp = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 2u, 0u, sizeof(b_exp), 1u, 1u, 1u, Cmid);
    int32_t t_wdw  = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 3u, 0u, sizeof(w_dw), Cmid, 1u, 3u, 3u);
    int32_t t_bdw  = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 4u, 0u, sizeof(b_dw), 1u, 1u, 1u, Cmid);
    int32_t t_wprj = gk_npu_b_add_ext(b, GK_DTYPE_HMX_V68_S8_CROUTON, 5u, 0u, sz_proj, Cout, Cmid, 1u, 1u);
    int32_t t_bprj = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 6u, 0u, sizeof(b_proj), 1u, 1u, 1u, Cout);
    int32_t t_sout = gk_npu_b_add_ext(b, GK_DTYPE_FP16, 7u, 0u, surf_out_sz, 1u, Cout, Hp, Wp);

    int32_t v0 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, Cin,  H,  W);
    int32_t v1 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, Cmid, H,  W);
    int32_t v2 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, Cmid, H,  W);
    int32_t v3 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, Cmid, H,  W);
    int32_t v4 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, Cout, H,  W);
    int32_t v5 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, Cout, Hp, Wp);
    assert(t_sin >= 0 && t_sout >= 0 && v5 >= 0);

    assert(gk_npu_b_bpr64_io(b, (uint16_t)t_sin, (uint16_t)v0, in_bpr, /*pack=*/0) >= 0);
    assert(gk_npu_b_conv2d(b, (uint16_t)v0, (uint16_t)t_wexp, (uint16_t)t_bexp, (uint16_t)v1,
                           /*use_hmx=*/1, 1u, 1u, 1u, 1u, 1u, 1u, GK_ACT_RELU6) >= 0);
    assert(gk_npu_b_dwconv2d(b, (uint16_t)v1, (uint16_t)t_wdw, (uint16_t)t_bdw, (uint16_t)v2,
                             1u, 1u, 1u, 1u, GK_ACT_NONE) >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)v2, (uint16_t)v3, GK_ACT_RELU) >= 0);
    assert(gk_npu_b_conv2d(b, (uint16_t)v3, (uint16_t)t_wprj, (uint16_t)t_bprj, (uint16_t)v4,
                           /*use_hmx=*/1, 1u, 1u, 0u, 0u, 1u, 1u, GK_ACT_NONE) >= 0);
    assert(gk_npu_b_pool2d(b, (uint16_t)v4, (uint16_t)v5, GK_POOL_AVG, 2u, 2u, 2u, 2u, 0u, 0u) >= 0);
    assert(gk_npu_b_bpr64_io(b, (uint16_t)v5, (uint16_t)t_sout, out_bpr, /*pack=*/1) >= 0);

    uint8_t plan[4096] __attribute__((aligned(8)));
    gk_npu_build_stats_t st;
    assert(gk_npu_b_finalize(b, plan, sizeof(plan), &st) == GK_BUILD_OK);
    assert(st.vtcm_arena_bytes < st.vtcm_naive_bytes);
    assert(st.vtcm_reuse_count >= 3u);

    uint8_t *vtcm = (uint8_t *)malloc(st.vtcm_arena_bytes);
    assert(vtcm);
    gaokun_npu_buf_view_t bufs[8] = {
        {surf_in, surf_in_sz}, {pw_exp, sz_exp}, {(uint8_t *)b_exp, sizeof(b_exp)},
        {(uint8_t *)w_dw, sizeof(w_dw)}, {(uint8_t *)b_dw, sizeof(b_dw)},
        {pw_proj, sz_proj}, {(uint8_t *)b_proj, sizeof(b_proj)}, {surf_out, surf_out_sz},
    };
    gaokun_npu_exec_ctx_t ctx = {bufs, 8u, vtcm, st.vtcm_arena_bytes};
    assert(gk_npu_validate_graph(plan, st.plan_bytes, &ctx) == GK_GRAPH_OK);

    gk_dual_probe_t probe;
    gk_dual_probe_init(&probe);
    float x_ref[Cin * H * W], r1[Cmid * H * W], r2[Cmid * H * W], r4[Cout * H * W];
    float r_pool[Cout * Hp * Wp], cand_out[Cout * Hp * Wp];

    for (int frame = 0; frame < 3; ++frame) {
        memset(surf_in, 0xA5, surf_in_sz);
        memset(surf_out, 0xEE, surf_out_sz); /* Poison BPR64 padding bytes */
        for (uint32_t c = 0u; c < Cin; ++c) {
            for (uint32_t h = 0u; h < H; ++h) {
                uint16_t *row = (uint16_t *)(surf_in + (c * H + h) * in_bpr);
                for (uint32_t w = 0u; w < W; ++w) {
                    float v = rand_sym() * 1.2f;
                    row[w] = gk_f32_to_f16(v);
                    x_ref[(c * H + h) * W + w] = gk_f16_to_f32(row[w]);
                }
            }
        }
        assert(gk_npu_v68_exec_graph(plan, st.plan_bytes, &ctx) == GK_GRAPH_OK);

        /* Verify every output row's trailing BPR64 padding bytes were cleanly zeroed! */
        for (uint32_t r = 0u; r < Cout * Hp; ++r) {
            const uint16_t *orow = (const uint16_t *)(surf_out + r * out_bpr);
            for (uint32_t w = 0u; w < Wp; ++w) cand_out[r * Wp + w] = gk_f16_to_f32(orow[w]);
            for (uint32_t p = out_row_bytes; p < out_bpr; ++p)
                assert(surf_out[r * out_bpr + p] == 0u);
        }

        /* Independent FP32 reference */
        ref_conv2d(x_ref, w_exp, b_exp, r1, Cin, Cmid, H, W, 3u, 3u, 1u, 1u, 1u, 1u, /*relu6=*/1);
        ref_dwconv2d(r1, w_dw, b_dw, r2, Cmid, H, W, 3u, 3u, 1u, 1u);
        for (int i = 0; i < Cmid * H * W; ++i) if (r2[i] < 0.0f) r2[i] = 0.0f;
        ref_conv2d(r2, w_proj, b_proj, r4, Cmid, Cout, H, W, 1u, 1u, 1u, 1u, 0u, 0u, /*relu6=*/0);
        for (uint32_t c = 0u; c < Cout; ++c) {
            for (uint32_t oh = 0u; oh < Hp; ++oh) {
                for (uint32_t ow = 0u; ow < Wp; ++ow) {
                    float s = 0.0f;
                    for (uint32_t kh = 0u; kh < 2u; ++kh)
                        for (uint32_t kw = 0u; kw < 2u; ++kw)
                            s += r4[(c * H + (oh * 2u + kh)) * W + (ow * 2u + kw)];
                    r_pool[(c * Hp + oh) * Wp + ow] = s * 0.25f;
                }
            }
        }

        uint32_t state = gk_dual_probe_observe(&probe, r_pool, cand_out, Cout * Hp * Wp, 1);
        if (frame < 2) assert(state == GK_PROBE_HMX);
        else assert(state == GK_PROBE_PROMOTED_NPU);
    }
    assert(probe.state == GK_PROBE_PROMOTED_NPU && probe.active_tier == GK_PROBE_HMX);

    free(vtcm); free(b); free(pw_exp); free(pw_proj); free(surf_in); free(surf_out);
}

/* -------------------------------------------------------------------------
 * 3. Adversarial Builder, Liveness Budget, Alignment & Packer Negative Tests
 * ------------------------------------------------------------------------- */
static void test_builder_adversarial_negatives(void) {
    gk_npu_builder_t *b = (gk_npu_builder_t *)malloc(sizeof(*b));
    assert(b);
    uint8_t plan[1024] __attribute__((aligned(8)));
    gk_npu_build_stats_t st;

    /* Bad VTCM alignment rejected */
    assert(gk_npu_b_init(b, 32u, 4096u) == GK_BUILD_ERR_ALIGN);
    assert(gk_npu_b_init(b, 96u, 4096u) == GK_BUILD_ERR_ALIGN);
    assert(gk_npu_b_init(b, 8192u, 4096u) == GK_BUILD_ERR_ALIGN);

    /* Unproduced VTCM input & double-defined VTCM rejected */
    assert(gk_npu_b_init(b, 64u, 4096u) == GK_BUILD_OK);
    int32_t tx = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 0u, 0u, 64u, 1u, 1u, 1u, 16u);
    int32_t v0 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, 1u, 16u);
    int32_t v1 = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, 1u, 16u);
    assert(tx >= 0 && v0 >= 0 && v1 >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)v0, (uint16_t)v1, GK_ACT_RELU) == GK_BUILD_ERR_DAG);
    assert(gk_npu_b_unary(b, (uint16_t)tx, (uint16_t)v0, GK_ACT_RELU) >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)tx, (uint16_t)v0, GK_ACT_RELU) == GK_BUILD_ERR_DAG);
    /* v1 was never produced -> finalize must reject! */
    assert(gk_npu_b_finalize(b, plan, sizeof(plan), &st) == GK_BUILD_ERR_DAG);

    /* Tight VTCM budget proof: 4-step chain of 256B VTCM tensors -> naive=1024B, peak=512B */
    assert(gk_npu_b_init(b, 64u, 256u) == GK_BUILD_OK); /* too tight (< 512 B)! */
    tx = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 0u, 0u, 256u, 1u, 1u, 1u, 64u);
    int32_t ty = gk_npu_b_add_ext(b, GK_DTYPE_FP32, 1u, 0u, 256u, 1u, 1u, 1u, 64u);
    int32_t va = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, 1u, 64u);
    int32_t vb = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, 1u, 64u);
    int32_t vc = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, 1u, 64u);
    int32_t vd = gk_npu_b_add_vtcm(b, GK_DTYPE_FP32, 1u, 1u, 1u, 64u);
    assert(gk_npu_b_unary(b, (uint16_t)tx, (uint16_t)va, GK_ACT_RELU) >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)va, (uint16_t)vb, GK_ACT_RELU) >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)vb, (uint16_t)vc, GK_ACT_RELU) >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)vc, (uint16_t)vd, GK_ACT_RELU) >= 0);
    assert(gk_npu_b_unary(b, (uint16_t)vd, (uint16_t)ty, GK_ACT_RELU) >= 0);
    assert(gk_npu_b_finalize(b, plan, sizeof(plan), &st) == GK_BUILD_ERR_VTCM_BUDGET);
    /* Exact 512 B budget (< 1024 B naive!) MUST succeed via ping-pong liveness reuse! */
    b->vtcm_budget = 512u;
    assert(gk_npu_b_finalize(b, plan, sizeof(plan), &st) == GK_BUILD_OK);
    assert(st.vtcm_arena_bytes == 512u && st.vtcm_naive_bytes == 1024u && st.vtcm_reuse_count == 2u);
    /* Unaligned plan_out or undersized plan_cap rejected */
    assert(gk_npu_b_finalize(b, plan + 1u, sizeof(plan) - 1u, &st) == GK_BUILD_ERR_ALIGN);
    assert(gk_npu_b_finalize(b, plan, st.plan_bytes - 4u, &st) == GK_BUILD_ERR_BUF_SMALL);
    /* Overlapping prof_buf_offset with EXT_BUF[0] tensor [0..256) rejected */
    assert(gk_npu_b_enable_prof(b, 4u) == GK_BUILD_ERR_ALIGN);
    assert(gk_npu_b_enable_prof(b, 128u) == GK_BUILD_OK);
    assert(gk_npu_b_finalize(b, plan, sizeof(plan), &st) == GK_BUILD_ERR_DAG);

    /* Unaligned EXT_BUF offset & NaN/Inf weight packing rejected */
    assert(gk_npu_b_add_ext(b, GK_DTYPE_FP32, 0u, 2u, 16u, 1u, 1u, 1u, 4u) == GK_BUILD_ERR_ALIGN);
    float bad_w[4] = {1.0f, NAN, 0.5f, -0.5f};
    uint16_t bad_w16[4] = {0x3C00u, 0x7E00u, 0x3800u, 0xB800u};
    uint8_t dst_w[128] __attribute__((aligned(4)));
    assert(gk_npu_pack_weights_f32(bad_w, 1u, 4u, 1, dst_w, sizeof(dst_w)) == GK_BUILD_ERR_WEIGHT);
    assert(gk_npu_pack_weights_f16(bad_w16, 1u, 4u, 1, dst_w, sizeof(dst_w)) == GK_BUILD_ERR_WEIGHT);
    assert(gk_npu_pack_weights_f32(bad_w, 1u, 4u, 1, dst_w + 1u, sizeof(dst_w) - 1u) == GK_BUILD_ERR_ALIGN);
    assert(gk_npu_pack_weights_f32(bad_w, 1u, 4u, 1, dst_w, 16u) == GK_BUILD_ERR_BUF_SMALL);
    assert(gk_npu_b_bpr64_io(b, (uint16_t)tx, (uint16_t)ty, 32u, 0) == GK_BUILD_ERR_ALIGN);

    /* Bit-exact parity between FP32 and FP16 offline weight packers on non-32-multiple K=37 */
    {
        enum { PN = 5, PK = 37 };
        float wf32[PN * PK];
        uint16_t wf16[PN * PK];
        for (int i = 0; i < PN * PK; ++i) {
            wf16[i] = gk_f32_to_f16(rand_sym() * 0.5f);
            wf32[i] = gk_f16_to_f32(wf16[i]);
        }
        uint32_t psz = gk_npu_fwht_s8_packed_bytes(PN, PK);
        uint8_t *p32 = (uint8_t *)malloc(psz);
        uint8_t *p16 = (uint8_t *)malloc(psz);
        assert(p32 && p16);
        memset(p32, 0x11, psz);
        memset(p16, 0x22, psz);
        assert(gk_npu_pack_weights_f32(wf32, PN, PK, 1, p32, psz) == GK_BUILD_OK);
        assert(gk_npu_pack_weights_f16(wf16, PN, PK, 1, p16, psz) == GK_BUILD_OK);
        assert(memcmp(p32, p16, psz) == 0);
        free(p32); free(p16);
    }

    free(b);
}

int main(void) {
    test_e2e_transformer_ffn_2layer();
    test_e2e_mobilenet_bpr64_pipeline();
    test_builder_adversarial_negatives();
    puts("PASS npu_l2_e2e_host (2-layer Transformer FFN FP32+FP16 + MobileNet BPR64 + VTCM liveness reuse + DualProbe HMX promotion)");
    return 0;
}
