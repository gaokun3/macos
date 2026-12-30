/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* End-to-End CoreML MIL + BLOBFILE ('weight.bin') -> gaokun_npu_builder ->
 * GKGR Validator -> Hexagon v68 Graph VM -> 3-Pass DualProbe Verification +
 * Adversarial Fuzz & Fail-Closed MLComputePlan Rejection Suite. */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gaokun_mil_frontend.h"
#include "gaokun_npu_graph.h"
#include "npu_fwht_w8a8.h"

static uint32_t g_rng = 0x55AA1357u;
static float rand_sym(void) {
    uint32_t x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_rng = x;
    return ((float)(int32_t)(x & 0xFFFFu) / 32768.0f) - 1.0f;
}

/* Helper to construct a real Apple CoreML v2 BLOBFILE ('weight.bin') in memory */
typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t used;
    uint32_t count;
} blob_writer_t;

static void bw_init(blob_writer_t *bw, uint32_t cap) {
    bw->buf = (uint8_t *)calloc(1u, cap);
    assert(bw->buf && cap >= 128u);
    bw->cap = cap;
    bw->used = sizeof(gk_blob_storage_hdr_t);
    bw->count = 0u;
    gk_blob_storage_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.version = GK_BLOB_STORAGE_VERSION;
    memcpy(bw->buf, &hdr, sizeof(hdr));
}

static uint64_t bw_append(blob_writer_t *bw, uint32_t mil_dtype, const void *data, uint32_t nbytes) {
    uint32_t meta_off = (bw->used + 63u) & ~63u;
    uint32_t data_off = meta_off + (uint32_t)sizeof(gk_blob_metadata_t);
    uint32_t end_off  = (data_off + nbytes + 63u) & ~63u;
    assert(end_off <= bw->cap);

    gk_blob_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    meta.sentinel = GK_BLOB_METADATA_SENTINEL;
    meta.mil_dtype = mil_dtype;
    meta.size_in_bytes = nbytes;
    meta.data_offset = data_off;
    memcpy(bw->buf + meta_off, &meta, sizeof(meta));
    memcpy(bw->buf + data_off, data, nbytes);
    bw->used = end_off;
    bw->count++;

    gk_blob_storage_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.count = bw->count;
    hdr.version = GK_BLOB_STORAGE_VERSION;
    memcpy(bw->buf, &hdr, sizeof(hdr));
    return (uint64_t)meta_off;
}

/* Independent pure-FP32 references */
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

/* -------------------------------------------------------------------------
 * 1. End-to-End CoreML MIL + BLOBFILE Transformer FFN Block (FP16) -> v68 VM
 * ------------------------------------------------------------------------- */
static void test_mil_e2e_transformer_ffn(void) {
    enum { M = 6, D = 64, H = 128 };
    float g1[D], bt1[D], w1[H * D], b1[H], w2[D * H], b2[D];
    uint16_t g1_h[D], bt1_h[D], w1_h[H * D], b1_h[H], w2_h[D * H], b2_h[D];
    for (int i = 0; i < D; ++i) {
        g1[i] = 1.0f + 0.15f * rand_sym(); bt1[i] = 0.05f * rand_sym(); b2[i] = 0.05f * rand_sym();
        g1_h[i] = gk_f32_to_f16(g1[i]); bt1_h[i] = gk_f32_to_f16(bt1[i]); b2_h[i] = gk_f32_to_f16(b2[i]);
    }
    for (int i = 0; i < H; ++i) { b1[i] = 0.05f * rand_sym(); b1_h[i] = gk_f32_to_f16(b1[i]); }
    for (int i = 0; i < H * D; ++i) { w1[i] = rand_sym() * 0.3f; w1_h[i] = gk_f32_to_f16(w1[i]); }
    for (int i = 0; i < D * H; ++i) { w2[i] = rand_sym() * 0.25f; w2_h[i] = gk_f32_to_f16(w2[i]); }

    blob_writer_t bw;
    bw_init(&bw, 65536u);
    uint64_t off_g1  = bw_append(&bw, GK_BLOB_DTYPE_FP16, g1_h, sizeof(g1_h));
    uint64_t off_bt1 = bw_append(&bw, GK_BLOB_DTYPE_FP16, bt1_h, sizeof(bt1_h));
    uint64_t off_w1  = bw_append(&bw, GK_BLOB_DTYPE_FP16, w1_h, sizeof(w1_h));
    uint64_t off_b1  = bw_append(&bw, GK_BLOB_DTYPE_FP16, b1_h, sizeof(b1_h));
    uint64_t off_w2  = bw_append(&bw, GK_BLOB_DTYPE_FP16, w2_h, sizeof(w2_h));
    uint64_t off_b2  = bw_append(&bw, GK_BLOB_DTYPE_FP16, b2_h, sizeof(b2_h));

    char mil[4096];
    int mlen = snprintf(mil, sizeof(mil),
        "program(1.3)\n"
        "[buildInfo = dict<string, string>({{\"coremlc-version\", \"27.3\"}})]\n"
        "{\n"
        "  func main<ios18>(tensor<fp16, [1, %d, %d]> x) {\n"
        "    tensor<fp16, [%d]> g1 = const()[val = tensor<fp16, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d]> bt1 = const()[val = tensor<fp16, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d, %d]> w1 = const()[val = tensor<fp16, [%d, %d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d]> b1 = const()[val = tensor<fp16, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d, %d]> w2 = const()[val = tensor<fp16, [%d, %d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d]> b2 = const()[val = tensor<fp16, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [1, %d, %d]> ln = layer_norm(x = x, axes = [-1], gamma = g1, beta = bt1, epsilon = fp16(1e-5))[name = string(\"ln\")];\n"
        "    tensor<fp16, [1, %d, %d]> h1 = linear(x = ln, weight = w1, bias = b1)[name = string(\"fc1\")];\n"
        "    tensor<fp16, [1, %d, %d]> act = gelu(x = h1)[name = string(\"gelu\")];\n"
        "    tensor<fp16, [1, %d, %d]> p1 = linear(x = act, weight = w2, bias = b2)[name = string(\"fc2\")];\n"
        "    tensor<fp16, [1, %d, %d]> res = add(x = x, y = p1)[name = string(\"res\")];\n"
        "  } -> (res);\n"
        "}\n",
        M, D,
        D, D, (unsigned long long)off_g1,
        D, D, (unsigned long long)off_bt1,
        H, D, H, D, (unsigned long long)off_w1,
        H, H, (unsigned long long)off_b1,
        D, H, D, H, (unsigned long long)off_w2,
        D, D, (unsigned long long)off_b2,
        M, D, M, H, M, H, M, D, M, D);
    assert(mlen > 0 && mlen < (int)sizeof(mil));

    uint8_t *w_arena = (uint8_t *)malloc(65536u);
    uint8_t *plan = (uint8_t *)malloc(8192u);
    assert(w_arena && plan);
    gk_mil_compile_opts_t opts = {128u, 16u * 1024u, 1};
    gk_mil_compile_result_t res;
    int rc = gk_mil_compile(mil, (uint32_t)mlen, bw.buf, bw.used, &opts,
                            w_arena, 65536u, plan, 8192u, &res);
    assert(rc == GK_MIL_OK);
    assert(res.n_inputs == 1u && res.n_outputs == 1u);
    assert(strcmp(res.inputs[0].name, "x") == 0 && res.inputs[0].ext_idx == 1u);
    assert(strcmp(res.outputs[0].name, "res") == 0 && res.outputs[0].ext_idx == 2u);
    assert(res.build_stats.vtcm_arena_bytes < res.build_stats.vtcm_naive_bytes);

    uint8_t *vtcm = (uint8_t *)malloc(res.build_stats.vtcm_arena_bytes);
    uint16_t x_buf[M * D], y_buf[M * D];
    assert(vtcm);
    gaokun_npu_buf_view_t bufs[3] = {
        {w_arena, res.weight_bytes_used},
        {(uint8_t *)x_buf, sizeof(x_buf)},
        {(uint8_t *)y_buf, sizeof(y_buf)},
    };
    gaokun_npu_exec_ctx_t ctx = {bufs, 3u, vtcm, res.build_stats.vtcm_arena_bytes};
    assert(gk_npu_validate_graph(plan, res.plan_bytes, &ctx) == GK_GRAPH_OK);

    gk_dual_probe_t probe;
    gk_dual_probe_init(&probe);
    float x_f[M * D], r_ln[M * D], r_h1[M * H], r_p1[M * D], r_out[M * D], cand[M * D];
    for (int step = 0; step < 3; ++step) {
        for (int i = 0; i < M * D; ++i) {
            float v = rand_sym() * 0.7f;
            x_buf[i] = gk_f32_to_f16(v);
            x_f[i] = gk_f16_to_f32(x_buf[i]);
        }
        /* Inject 30x activation outlier */
        for (int m = 0; m < M; ++m) {
            x_buf[m * D + 7] = gk_f32_to_f16(21.0f);
            x_f[m * D + 7] = gk_f16_to_f32(x_buf[m * D + 7]);
        }
        assert(gk_npu_v68_exec_graph(plan, res.plan_bytes, &ctx) == GK_GRAPH_OK);
        for (int i = 0; i < M * D; ++i) cand[i] = gk_f16_to_f32(y_buf[i]);

        ref_layernorm(x_f, g1, bt1, r_ln, M, D, 1e-5f);
        for (int m = 0; m < M; ++m) {
            for (int n = 0; n < H; ++n) {
                float s = b1[n];
                for (int k = 0; k < D; ++k) s += r_ln[m * D + k] * w1[n * D + k];
                r_h1[m * H + n] = ref_gelu(s);
            }
            for (int n = 0; n < D; ++n) {
                float s = b2[n];
                for (int k = 0; k < H; ++k) s += r_h1[m * H + k] * w2[n * H + k];
                r_p1[m * D + n] = s;
                r_out[m * D + n] = x_f[m * D + n] + s;
            }
        }
        (void)gk_dual_probe_observe(&probe, r_out, cand, M * D, 1);
    }
    assert(probe.state == GK_PROBE_PROMOTED_NPU && probe.active_tier == GK_PROBE_HMX);

    /* Also verify Tier-HVX pure FP16/Vqf32 recompilation path (use_hmx_fwht = 0) */
    {
        gk_mil_compile_opts_t hvx_opts = {128u, 16u * 1024u, 0};
        gk_mil_compile_result_t hvx_res;
        assert(gk_mil_compile(mil, (uint32_t)mlen, bw.buf, bw.used, &hvx_opts,
                              w_arena, 65536u, plan, 8192u, &hvx_res) == GK_MIL_OK);
        uint8_t *hvx_vtcm = (uint8_t *)malloc(hvx_res.build_stats.vtcm_arena_bytes);
        assert(hvx_vtcm);
        gaokun_npu_buf_view_t hbufs[3] = {
            {w_arena, hvx_res.weight_bytes_used},
            {(uint8_t *)x_buf, sizeof(x_buf)},
            {(uint8_t *)y_buf, sizeof(y_buf)},
        };
        gaokun_npu_exec_ctx_t hctx = {hbufs, 3u, hvx_vtcm, hvx_res.build_stats.vtcm_arena_bytes};
        assert(gk_npu_v68_exec_graph(plan, hvx_res.plan_bytes, &hctx) == GK_GRAPH_OK);
        for (int i = 0; i < M * D; ++i) cand[i] = gk_f16_to_f32(y_buf[i]);
        float cos_v = 0.0f, rel_l2 = 0.0f;
        assert(gk_dual_probe_metrics(r_out, cand, M * D, &cos_v, &rel_l2, NULL) == 1);
        assert(cos_v >= 0.999f && rel_l2 <= 0.015f);
        free(hvx_vtcm);
    }

    free(vtcm); free(w_arena); free(plan); free(bw.buf);
}

/* -------------------------------------------------------------------------
 * 2. End-to-End CoreML MIL Vision Conv -> DWConv -> ReLU -> AvgPool -> Softmax
 * ------------------------------------------------------------------------- */
static void test_mil_e2e_vision_conv_dw_pool(void) {
    enum { Cin = 4, Cout = 8, H = 6, W = 6 };
    float wc[Cout * Cin * 9], bc[Cout], wdw[Cout * 9], bdw[Cout];
    for (int i = 0; i < Cout * Cin * 9; ++i) wc[i] = rand_sym() * 0.35f;
    for (int i = 0; i < Cout; ++i) { bc[i] = 0.05f * rand_sym(); bdw[i] = 0.05f * rand_sym(); }
    for (int i = 0; i < Cout * 9; ++i) wdw[i] = rand_sym() * 0.35f;

    blob_writer_t bw;
    bw_init(&bw, 32768u);
    int32_t st1_i32[2] = {1, 1};
    int32_t pad1_i32[4] = {1, 1, 1, 1};
    int32_t shape_i32[2] = {1, Cout * 9};
    uint64_t off_wc   = bw_append(&bw, GK_BLOB_DTYPE_FP32, wc, sizeof(wc));
    uint64_t off_bc   = bw_append(&bw, GK_BLOB_DTYPE_FP32, bc, sizeof(bc));
    uint64_t off_wdw  = bw_append(&bw, GK_BLOB_DTYPE_FP32, wdw, sizeof(wdw));
    uint64_t off_bdw  = bw_append(&bw, GK_BLOB_DTYPE_FP32, bdw, sizeof(bdw));
    /* Real Apple CoreML BlobDataType::Int32 == 14 in weight.bin for strides/pad/reshape.shape */
    uint64_t off_st1  = bw_append(&bw, GK_BLOB_DTYPE_INT32, st1_i32, sizeof(st1_i32));
    uint64_t off_pad1 = bw_append(&bw, GK_BLOB_DTYPE_INT32, pad1_i32, sizeof(pad1_i32));
    uint64_t off_shp  = bw_append(&bw, GK_BLOB_DTYPE_INT32, shape_i32, sizeof(shape_i32));
    assert(GK_BLOB_DTYPE_INT32 == 14u && GK_BLOB_DTYPE_INT4 == 8u);

    char mil[4096];
    int mlen = snprintf(mil, sizeof(mil),
        "program(1.3) {\n"
        "  func main<ios18>(tensor<fp32, [1, %d, %d, %d]> img) {\n"
        "    tensor<fp32, [%d, %d, 3, 3]> wc = const()[val = tensor<fp32, [%d, %d, 3, 3]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [%d]> bc = const()[val = tensor<fp32, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [%d, 1, 3, 3]> wdw = const()[val = tensor<fp32, [%d, 1, 3, 3]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [%d]> bdw = const()[val = tensor<fp32, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<int32, [2]> st1 = const()[val = tensor<int32, [2]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<int32, [4]> p1 = const()[val = tensor<int32, [4]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<int32, [2]> fshp = const()[val = tensor<int32, [2]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [1, %d, %d, %d]> c1 = conv(x = img, weight = wc, bias = bc, strides = st1, pad_type = string(\"custom\"), pad = p1, dilations = [1, 1], groups = 1);\n"
        "    tensor<fp32, [1, %d, %d, %d]> dw = conv(x = c1, weight = wdw, bias = bdw, strides = [1, 1], pad_type = string(\"same\"), groups = %d);\n"
        "    tensor<fp32, [1, %d, %d, %d]> r1 = relu(x = dw);\n"
        "    tensor<fp32, [1, %d, 3, 3]> pl = avg_pool(x = r1, kernel_sizes = [2, 2], strides = [2, 2]);\n"
        "    tensor<fp32, [1, %d]> flat = reshape(x = pl, shape = fshp);\n"
        "    tensor<fp32, [1, %d]> probs = softmax(x = flat, axis = -1);\n"
        "  } -> (probs);\n"
        "}\n",
        Cin, H, W,
        Cout, Cin, Cout, Cin, (unsigned long long)off_wc,
        Cout, Cout, (unsigned long long)off_bc,
        Cout, Cout, (unsigned long long)off_wdw,
        Cout, Cout, (unsigned long long)off_bdw,
        (unsigned long long)off_st1,
        (unsigned long long)off_pad1,
        (unsigned long long)off_shp,
        Cout, H, W,
        Cout, H, W, Cout,
        Cout, H, W,
        Cout,
        Cout * 9, Cout * 9);
    assert(mlen > 0 && mlen < (int)sizeof(mil));

    uint8_t *w_arena = (uint8_t *)malloc(32768u);
    uint8_t *plan = (uint8_t *)malloc(8192u);
    assert(w_arena && plan);
    gk_mil_compile_result_t res;
    assert(gk_mil_compile(mil, (uint32_t)mlen, bw.buf, bw.used, NULL,
                          w_arena, 32768u, plan, 8192u, &res) == GK_MIL_OK);
    assert(res.build_stats.vtcm_arena_bytes < res.build_stats.vtcm_naive_bytes);

    uint8_t *vtcm = (uint8_t *)malloc(res.build_stats.vtcm_arena_bytes);
    float img[Cin * H * W], probs[Cout * 9];
    assert(vtcm);
    for (int i = 0; i < Cin * H * W; ++i) img[i] = rand_sym();
    gaokun_npu_buf_view_t bufs[3] = {
        {w_arena, res.weight_bytes_used},
        {(uint8_t *)img, sizeof(img)},
        {(uint8_t *)probs, sizeof(probs)},
    };
    gaokun_npu_exec_ctx_t ctx = {bufs, 3u, vtcm, res.build_stats.vtcm_arena_bytes};
    assert(gk_npu_v68_exec_graph(plan, res.plan_bytes, &ctx) == GK_GRAPH_OK);

    float sum = 0.0f;
    for (int i = 0; i < Cout * 9; ++i) {
        assert(gk_isfinite_f32(probs[i]) && probs[i] > 0.0f && probs[i] < 1.0f);
        sum += probs[i];
    }
    assert(fabsf(sum - 1.0f) < 1e-5f);

    free(vtcm); free(w_arena); free(plan); free(bw.buf);
}

/* -------------------------------------------------------------------------
 * 3. Fail-Closed MLComputePlan Rejection + BLOBFILE Bounds + Syntax Fuzz
 * ------------------------------------------------------------------------- */
static void test_fail_closed_and_fuzz(void) {
    uint8_t w_arena[4096] __attribute__((aligned(8)));
    uint8_t plan[4096] __attribute__((aligned(8)));
    gk_mil_compile_result_t res;

    /* Unsupported ops -> GK_MIL_ERR_UNSUPPORTED_OP with op name in err_detail */
    const char *bad_lstm =
        "program(1.3) { func main<ios18>(tensor<fp16, [1, 4, 8]> x) { "
        "tensor<fp16, [1, 4, 8]> y = lstm(x = x); } -> (y); }";
    assert(gk_mil_compile(bad_lstm, (uint32_t)strlen(bad_lstm), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res)
           == GK_MIL_ERR_UNSUPPORTED_OP);
    assert(strcmp(res.err_detail, "lstm") == 0);

    const char *bad_scatter =
        "program(1.3) { func main<ios18>(tensor<fp16, [1, 4, 8]> x) { "
        "tensor<fp16, [1, 4, 8]> y = scatter_nd(x = x); } -> (y); }";
    assert(gk_mil_compile(bad_scatter, (uint32_t)strlen(bad_scatter), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res)
           == GK_MIL_ERR_UNSUPPORTED_OP);
    assert(strcmp(res.err_detail, "scatter_nd") == 0);

    const char *bad_cond =
        "program(1.3) { func main<ios18>(tensor<fp16, [1, 4, 8]> x) { "
        "tensor<fp16, [1, 4, 8]> y = cond(x = x); } -> (y); }";
    assert(gk_mil_compile(bad_cond, (uint32_t)strlen(bad_cond), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res)
           == GK_MIL_ERR_UNSUPPORTED_OP);

    /* Dynamic shape (is0, ?, -1, rank>4) -> GK_MIL_ERR_DYNAMIC_SHAPE */
    const char *dyn_is0 =
        "program(1.3) { func main<ios18>(tensor<fp16, [1, is0, 64]> x) { "
        "tensor<fp16, [1, is0, 64]> y = relu(x = x); } -> (y); }";
    assert(gk_mil_compile(dyn_is0, (uint32_t)strlen(dyn_is0), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res)
           == GK_MIL_ERR_DYNAMIC_SHAPE);
    assert(strcmp(res.err_detail, "is0") == 0);

    const char *dyn_q =
        "program(1.3) { func main<ios18>(tensor<fp16, [1, ?, 64]> x) { "
        "tensor<fp16, [1, 4, 64]> y = relu(x = x); } -> (y); }";
    assert(gk_mil_compile(dyn_q, (uint32_t)strlen(dyn_q), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res)
           == GK_MIL_ERR_DYNAMIC_SHAPE);

    const char *rank5 =
        "program(1.3) { func main<ios18>(tensor<fp16, [1, 1, 1, 1, 4]> x) { "
        "tensor<fp16, [1, 1, 1, 1, 4]> y = relu(x = x); } -> (y); }";
    assert(gk_mil_compile(rank5, (uint32_t)strlen(rank5), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res)
           == GK_MIL_ERR_DYNAMIC_SHAPE);

    /* Asymmetric 'same' conv pad (H=6, KH=3, stride=2 -> total_pad=1), avg_pool include_pad,
     * dynamic reshape, huge-float array literal [1e30] (zero UBSan), and trailing garbage */
    const char *asym_conv =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 1, 6, 6]> x, tensor<fp32, [1, 1, 3, 3]> w) { "
        "tensor<fp32, [1, 1, 3, 3]> y = conv(x = x, weight = w, strides = [2, 2], pad_type = string(\"same\")); } -> (y); }";
    assert(gk_mil_compile(asym_conv, (uint32_t)strlen(asym_conv), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res)
           == GK_MIL_ERR_UNSUPPORTED_OP);

    const char *pad_avg =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 1, 4, 4]> x) { "
        "tensor<fp32, [1, 1, 4, 4]> y = avg_pool(x = x, kernel_sizes = [3, 3], strides = [1, 1], pad_type = string(\"custom\"), pad = [1, 1, 1, 1]); } -> (y); }";
    assert(gk_mil_compile(pad_avg, (uint32_t)strlen(pad_avg), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res)
           == GK_MIL_ERR_UNSUPPORTED_OP);

    const char *dyn_reshape =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 4]> x, tensor<fp32, [2]> s) { "
        "tensor<fp32, [2, 2]> y = reshape(x = x, shape = s); } -> (y); }";
    assert(gk_mil_compile(dyn_reshape, (uint32_t)strlen(dyn_reshape), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res)
           == GK_MIL_ERR_DYNAMIC_SHAPE);

    const char *huge_flt =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 2]> x) { "
        "tensor<fp32, [1, 2]> c = const()[val = tensor<fp32, [1, 2]>([1e30, -1e30])]; "
        "tensor<fp32, [1, 2]> y = add(x = x, y = c); } -> (y); }";
    assert(gk_mil_compile(huge_flt, (uint32_t)strlen(huge_flt), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res) == GK_MIL_OK);

    const char *trailing =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 2]> x) { "
        "tensor<fp32, [1, 2]> y = relu(x = x); } -> (y); } trailing_garbage";
    assert(gk_mil_compile(trailing, (uint32_t)strlen(trailing), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res) == GK_MIL_ERR_SYNTAX);

    /* Compile-time shape validation: bad layer_norm gamma/beta & mismatched unary shape */
    const char *bad_ln_gamma =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 4]> x) { "
        "tensor<fp32, [2]> g = const()[val = tensor<fp32, [2]>([1.0, 1.0])]; "
        "tensor<fp32, [1, 4]> y = layer_norm(x = x, axes = [-1], gamma = g); } -> (y); }";
    assert(gk_mil_compile(bad_ln_gamma, (uint32_t)strlen(bad_ln_gamma), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res) == GK_MIL_ERR_SHAPE);

    const char *bad_unary_shape =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 2, 4]> x) { "
        "tensor<fp32, [1, 4, 2]> y = relu(x = x); } -> (y); }";
    assert(gk_mil_compile(bad_unary_shape, (uint32_t)strlen(bad_unary_shape), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res) == GK_MIL_ERR_SHAPE);

    /* Integer-valued inline float weights [[1, 0], [0, 1]] must promote cleanly to FP32 HMX */
    {
        const char *int_lit_w =
            "program(1.3) { func main<ios18>(tensor<fp32, [1, 2]> x) { "
            "tensor<fp32, [2, 2]> w = const()[val = tensor<fp32, [2, 2]>([[1, 0], [0, 1]])]; "
            "tensor<fp32, [1, 2]> y = linear(x = x, weight = w); } -> (y); }";
        assert(gk_mil_compile(int_lit_w, (uint32_t)strlen(int_lit_w), NULL, 0u, NULL,
                              w_arena, sizeof(w_arena), plan, sizeof(plan), &res) == GK_MIL_OK);
        uint8_t *vtcm = (uint8_t *)malloc(res.build_stats.vtcm_arena_bytes);
        float xin[2] = {3.0f, -5.0f}, yout[2] = {0.0f, 0.0f};
        assert(vtcm);
        gaokun_npu_buf_view_t bufs[3] = {
            {w_arena, res.weight_bytes_used}, {(uint8_t *)xin, sizeof(xin)}, {(uint8_t *)yout, sizeof(yout)}
        };
        gaokun_npu_exec_ctx_t ctx = {bufs, 3u, vtcm, res.build_stats.vtcm_arena_bytes};
        assert(gk_npu_v68_exec_graph(plan, res.plan_bytes, &ctx) == GK_GRAPH_OK);
        assert(fabsf(yout[0] - 3.0f) < 0.2f && fabsf(yout[1] + 5.0f) < 0.2f);
        free(vtcm);
    }

    /* Verify BlobDataType::Int4 (8) is rejected when expecting Int32 (14) */
    {
        blob_writer_t ibw;
        bw_init(&ibw, 512u);
        int32_t iv[2] = {1, 1};
        uint64_t off_int4 = bw_append(&ibw, GK_BLOB_DTYPE_INT4, iv, sizeof(iv));
        uint64_t off_int32 = bw_append(&ibw, GK_BLOB_DTYPE_INT32, iv, sizeof(iv));
        const uint8_t *bp = NULL;
        assert(gk_mil_blob_read(ibw.buf, ibw.used, off_int4, GK_BLOB_DTYPE_INT32, sizeof(iv), &bp) == GK_MIL_ERR_BLOB);
        assert(gk_mil_blob_read(ibw.buf, ibw.used, off_int32, GK_BLOB_DTYPE_INT32, sizeof(iv), &bp) == GK_MIL_OK);
        free(ibw.buf);
    }

    /* BLOBFILE corruption / OOB / sentinel / version / offset wrap tests */
    blob_writer_t bw;
    bw_init(&bw, 512u);
    float dummy[4] = {1.0f, 2.0f, 3.0f, 4.0f};
    uint64_t off = bw_append(&bw, GK_BLOB_DTYPE_FP32, dummy, sizeof(dummy));
    const uint8_t *p = NULL;
    assert(gk_mil_blob_read(bw.buf, bw.used, off, GK_BLOB_DTYPE_FP32, sizeof(dummy), &p) == GK_MIL_OK);
    assert(gk_mil_blob_read(bw.buf, 32u, off, GK_BLOB_DTYPE_FP32, sizeof(dummy), &p) == GK_MIL_ERR_BLOB);
    assert(gk_mil_blob_read(bw.buf, bw.used, 0u, GK_BLOB_DTYPE_FP32, sizeof(dummy), &p) == GK_MIL_ERR_BLOB);
    assert(gk_mil_blob_read(bw.buf, bw.used, UINT64_MAX - 8ULL, GK_BLOB_DTYPE_FP32, sizeof(dummy), &p) == GK_MIL_ERR_BLOB);
    assert(gk_mil_blob_read(bw.buf, bw.used, off, GK_BLOB_DTYPE_FP16, sizeof(dummy), &p) == GK_MIL_ERR_BLOB);
    assert(gk_mil_blob_read(bw.buf, bw.used, off, GK_BLOB_DTYPE_FP32, 8u, &p) == GK_MIL_ERR_BLOB);

    /* Corrupt sentinel & payload offset wraparound */
    uint8_t bad_blob[512];
    memcpy(bad_blob, bw.buf, bw.used);
    ((gk_blob_metadata_t *)(bad_blob + off))->sentinel = 0x12345678u;
    assert(gk_mil_blob_read(bad_blob, bw.used, off, GK_BLOB_DTYPE_FP32, sizeof(dummy), &p) == GK_MIL_ERR_BLOB);

    memcpy(bad_blob, bw.buf, bw.used);
    ((gk_blob_metadata_t *)(bad_blob + off))->data_offset = UINT64_MAX - 4ULL;
    assert(gk_mil_blob_read(bad_blob, bw.used, off, GK_BLOB_DTYPE_FP32, sizeof(dummy), &p) == GK_MIL_ERR_BLOB);

    memcpy(bad_blob, bw.buf, bw.used);
    ((gk_blob_storage_hdr_t *)bad_blob)->version = 99u;
    assert(gk_mil_blob_read(bad_blob, bw.used, off, GK_BLOB_DTYPE_FP32, sizeof(dummy), &p) == GK_MIL_ERR_BLOB);

    /* Deeply nested / unterminated / overflow token / random MIL syntax fuzz (1500 iters) */
    const char *deep_nest = "program((((((((((((((((((((((((((1)))))))))))))))))))))))))) {}";
    assert(gk_mil_compile(deep_nest, (uint32_t)strlen(deep_nest), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res) == GK_MIL_ERR_SYNTAX);
    const char *unterm_str = "program(1.3) { func main(tensor<fp16, [1, 4]> x) { tensor<fp16, [1, 4]> y = relu(x = \"unterm";
    assert(gk_mil_compile(unterm_str, (uint32_t)strlen(unterm_str), NULL, 0u, NULL,
                          w_arena, sizeof(w_arena), plan, sizeof(plan), &res) == GK_MIL_ERR_SYNTAX);

    char fuzz_mil[256];
    const char *alphabet = "programfuncmain()[]{}<>,;=->\"1234567890.e-+_xyzBLOFIEtensorfp16 \n";
    size_t alen = strlen(alphabet);
    for (uint32_t iter = 0u; iter < 1500u; ++iter) {
        uint32_t flen = 1u + (iter % 240u);
        for (uint32_t i = 0u; i < flen; ++i) {
            uint32_t x = g_rng;
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            g_rng = x;
            fuzz_mil[i] = alphabet[x % alen];
        }
        (void)gk_mil_compile(fuzz_mil, flen, bw.buf, bw.used, NULL,
                             w_arena, sizeof(w_arena), plan, sizeof(plan), &res);
    }

    free(bw.buf);
}

int main(void) {
    test_mil_e2e_transformer_ffn();
    test_mil_e2e_vision_conv_dw_pool();
    test_fail_closed_and_fuzz();
    puts("PASS npu_mil_frontend_host (CoreML MIL + BLOBFILE -> GKGR -> v68 VM DualProbe + fail-closed MLComputePlan + 1500-iter fuzz)");
    return 0;
}
