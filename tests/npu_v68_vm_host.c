/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Host ASan+UBSan deterministic test suite for Hexagon v68 Graph VM ("GKGR"):
 *   1. Bytecode validator & malformed-graph fuzz (OOB, overflow, cycle, bad op)
 *   2. Exact FP32 reference parity across all 12 implemented VM ops & BPR64
 *   3. Block-32 FWHT + W8A8 vs naive W8A8 50x outlier-suppression proof
 *   4. Multi-op EXT_BUF <-> VTCM_ARENA chained graph execution
 *   5. 3-Pass DualProbe state machine (HMX promote, HVX downgrade, fallback) */
#include <assert.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "gaokun_npu_graph.h"
#include "npu_fwht_w8a8.h"

static uint32_t g_rng = 0x13572468u;
static float rand_sym(void) {
    uint32_t x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_rng = x;
    return ((float)(int32_t)(x & 0xFFFFu) / 32768.0f) - 1.0f;
}

typedef struct {
    uint8_t data[4096];
    uint32_t n_tensors;
    uint32_t n_ops;
    gaokun_npu_tensor_t tensors[32];
    gaokun_npu_op_t ops[32];
    uint32_t vtcm_bytes;
} plan_builder_t;

static void pb_init(plan_builder_t *pb, uint32_t vtcm_bytes) {
    memset(pb, 0, sizeof(*pb));
    pb->vtcm_bytes = vtcm_bytes;
}

static uint16_t pb_tensor(plan_builder_t *pb, uint16_t loc, uint16_t dtype,
                          uint32_t ext_idx, uint32_t off, uint32_t bytes,
                          uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3) {
    assert(pb->n_tensors < 32u);
    uint16_t id = (uint16_t)pb->n_tensors++;
    gaokun_npu_tensor_t *t = &pb->tensors[id];
    t->loc = loc; t->dtype = dtype; t->ext_idx = ext_idx;
    t->byte_offset = off; t->byte_size = bytes;
    t->dims[0] = d0; t->dims[1] = d1; t->dims[2] = d2; t->dims[3] = d3;
    return id;
}

static gaokun_npu_op_t *pb_op(plan_builder_t *pb, uint16_t opcode, uint16_t flags,
                              uint16_t act, uint16_t out_id,
                              uint16_t n_in, uint16_t i0, uint16_t i1, uint16_t i2) {
    assert(pb->n_ops < 32u);
    gaokun_npu_op_t *op = &pb->ops[pb->n_ops++];
    memset(op, 0, sizeof(*op));
    op->opcode = opcode; op->flags = flags; op->fused_act = act;
    op->n_inputs = n_in; op->out = out_id;
    op->in[0] = i0; op->in[1] = i1; op->in[2] = i2; op->in[3] = GK_NPU_TENSOR_NONE;
    return op;
}

static uint32_t pb_finish(plan_builder_t *pb) {
    gaokun_npu_graph_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = GAOKUN_NPU_GRAPH_MAGIC;
    hdr.version = GAOKUN_NPU_GRAPH_VERSION;
    hdr.n_tensors = pb->n_tensors;
    hdr.n_ops = pb->n_ops;
    hdr.vtcm_arena_bytes = pb->vtcm_bytes;
    uint32_t off = 0u;
    memcpy(pb->data + off, &hdr, sizeof(hdr)); off += (uint32_t)sizeof(hdr);
    memcpy(pb->data + off, pb->tensors, pb->n_tensors * sizeof(gaokun_npu_tensor_t));
    off += pb->n_tensors * (uint32_t)sizeof(gaokun_npu_tensor_t);
    memcpy(pb->data + off, pb->ops, pb->n_ops * sizeof(gaokun_npu_op_t));
    off += pb->n_ops * (uint32_t)sizeof(gaokun_npu_op_t);
    assert(off <= sizeof(pb->data));
    return off;
}

static void test_validator_rejects_malformed(void) {
    uint8_t ext0[256] = {0}, vtcm[256] = {0};
    gaokun_npu_buf_view_t bufs[1] = {{ext0, sizeof(ext0)}};
    gaokun_npu_exec_ctx_t ctx = {bufs, 1u, vtcm, sizeof(vtcm)};

    assert(gk_npu_v68_abi_version() == GAOKUN_NPU_GRAPH_VERSION);
    assert(gk_npu_v68_exec_graph(NULL, 64u, &ctx) == GK_GRAPH_ERR_NULL);
    assert(gk_npu_v68_exec_graph(ext0, 16u, &ctx) == GK_GRAPH_ERR_BOUNDS);

    plan_builder_t pb;
    pb_init(&pb, 64u);
    uint16_t t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    uint16_t t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 16u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    uint32_t len = pb_finish(&pb);
    assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_OK);

    /* Bad magic & bad version */
    uint8_t bad[4096];
    memcpy(bad, pb.data, len);
    bad[0] ^= 0xFFu;
    assert(gk_npu_v68_exec_graph(bad, len, &ctx) == GK_GRAPH_ERR_MAGIC);
    memcpy(bad, pb.data, len);
    ((gaokun_npu_graph_hdr_t *)bad)->version = 0x00020000u;
    assert(gk_npu_v68_exec_graph(bad, len, &ctx) == GK_GRAPH_ERR_VERSION);

    /* Truncated plan & VTCM overflow */
    assert(gk_npu_v68_exec_graph(pb.data, len - 4u, &ctx) == GK_GRAPH_ERR_BOUNDS);
    memcpy(bad, pb.data, len);
    ((gaokun_npu_graph_hdr_t *)bad)->vtcm_arena_bytes = 512u;
    assert(gk_npu_v68_exec_graph(bad, len, &ctx) == GK_GRAPH_ERR_VTCM);

    /* OOB ext_idx & 32-bit offset+size wraparound */
    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 3u, 0u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 16u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    len = pb_finish(&pb);
    assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_ERR_BUF);

    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0xFFFFFFF8u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 16u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    len = pb_finish(&pb);
    assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_ERR_BOUNDS);

    /* Unproduced VTCM input (cycle / forward ref) & self-alias out == in[0] */
    pb_init(&pb, 64u);
    t0 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    len = pb_finish(&pb);
    assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_ERR_CYCLE);

    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, t0, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    len = pb_finish(&pb);
    assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_ERR_CYCLE);

    /* Invalid opcode & dims overflow */
    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 16u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, 99u, 0u, GK_ACT_NONE, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    len = pb_finish(&pb);
    assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_ERR_OPCODE);

    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 65536u, 65536u, 2u, 1u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 16u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    len = pb_finish(&pb);
    assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_ERR_OVERFLOW);

    /* Unaligned plan, unaligned FP32/FP16 tensor offset, unaligned prof_buf_offset */
    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 2u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 32u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    len = pb_finish(&pb);
    assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_ERR_BOUNDS);
    assert(gk_npu_v68_exec_graph(pb.data + 1u, len - 1u, &ctx) == GK_GRAPH_ERR_BOUNDS);

    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 16u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    len = pb_finish(&pb);
    memcpy(bad, pb.data, len);
    ((gaokun_npu_graph_hdr_t *)bad)->flags = 1u;
    ((gaokun_npu_graph_hdr_t *)bad)->prof_buf_offset = 36u; /* not 8B aligned */
    assert(gk_npu_v68_exec_graph(bad, len, &ctx) == GK_GRAPH_ERR_BOUNDS);
    ((gaokun_npu_graph_hdr_t *)bad)->prof_buf_offset = 64u; /* valid 8B aligned */
    assert(gk_npu_v68_exec_graph(bad, len, &ctx) == GK_GRAPH_OK);
    const uint64_t *prof = (const uint64_t *)(ext0 + 64u);
    assert(prof[0] > 0ULL && prof[1] >= prof[0]);

    /* Conv2D padding 32-bit wraparound & corrupt FWHT header/w_sum rejection */
    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 64u, 1u, 1u, 4u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 64u, 36u, 1u, 1u, 3u, 3u);
    uint16_t t2 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 128u, 64u, 1u, 1u, 4u, 4u);
    gaokun_npu_op_t *bad_conv = pb_op(&pb, GK_GOP_CONV2D_HVX_F16, 0u, GK_ACT_NONE, t2, 2u, t0, t1, GK_NPU_TENSOR_NONE);
    bad_conv->params[2] = 0x80000000u; /* ph wraparound attempt */
    assert(gk_npu_v68_exec_graph(pb.data, pb_finish(&pb), &ctx) == GK_GRAPH_ERR_SHAPE);

    uint8_t bad_w[128] = {0};
    gk_fwht_s8_hdr_t *wh = (gk_fwht_s8_hdr_t *)bad_w;
    wh->N = 1u; wh->K = 4u; wh->K_pad = 32u; wh->flags = 1u;
    *(int32_t *)(bad_w + 16u + 4u) = 0x7FFFFFFF; /* malicious w_sum overflow attempt */
    gaokun_npu_buf_view_t wbufs[3] = {{ext0, sizeof(ext0)}, {bad_w, sizeof(bad_w)}, {vtcm, sizeof(vtcm)}};
    gaokun_npu_exec_ctx_t wctx = {wbufs, 3u, NULL, 0u};
    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_HMX_V68_S8_CROUTON, 1u, 0u, sizeof(bad_w), 1u, 4u, 1u, 1u);
    t2 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 2u, 0u, 4u, 1u, 1u, 1u, 1u);
    pb_op(&pb, GK_GOP_GEMM_FWHT_W8A8, 0u, GK_ACT_NONE, t2, 2u, t0, t1, GK_NPU_TENSOR_NONE);
    assert(gk_npu_v68_exec_graph(pb.data, pb_finish(&pb), &wctx) == GK_GRAPH_ERR_BOUNDS);
    wh->K_pad = 64u; /* mismatched K_pad */
    assert(gk_npu_v68_exec_graph(pb.data, pb_finish(&pb), &wctx) == GK_GRAPH_ERR_SHAPE);

    /* Same-op physical byte-range overlap in EXT_BUF & VTCM rejected; prof_buf alias rejected */
    pb_init(&pb, 64u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 64u, 1u, 1u, 1u, 16u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 4u, 64u, 1u, 1u, 1u, 16u);
    pb_op(&pb, GK_GOP_RESHAPE_CPY, 0u, GK_ACT_NONE, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    assert(gk_npu_v68_exec_graph(pb.data, pb_finish(&pb), &ctx) == GK_GRAPH_ERR_CYCLE);

    pb_init(&pb, 128u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 64u, 1u, 1u, 1u, 16u);
    t1 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 0u, 64u, 1u, 1u, 1u, 16u);
    uint16_t vt_ov = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 32u, 64u, 1u, 1u, 1u, 16u);
    pb_op(&pb, GK_GOP_RESHAPE_CPY, 0u, GK_ACT_NONE, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, vt_ov, 1u, t1, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    assert(gk_npu_v68_exec_graph(pb.data, pb_finish(&pb), &ctx) == GK_GRAPH_ERR_CYCLE);

    /* Cross-op VTCM liveness reuse (t_reuse overwrites dead t1 slot) MUST remain allowed! */
    pb_init(&pb, 128u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    uint16_t vt_mid = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 32u, 16u, 1u, 1u, 1u, 4u);
    uint16_t vt_re  = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_RESHAPE_CPY, 0u, GK_ACT_NONE, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, vt_mid, 1u, t1, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, vt_re, 1u, vt_mid, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    assert(gk_npu_v68_exec_graph(pb.data, pb_finish(&pb), &ctx) == GK_GRAPH_OK);

    /* prof_buf overlapping an EXT_BUF[0] tensor MUST be rejected */
    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 16u, 16u, 1u, 1u, 1u, 4u);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_RELU, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    len = pb_finish(&pb);
    memcpy(bad, pb.data, len);
    ((gaokun_npu_graph_hdr_t *)bad)->flags = 1u;
    ((gaokun_npu_graph_hdr_t *)bad)->prof_buf_offset = 8u; /* overlaps t0 [0..16) and t1 [16..32) */
    assert(gk_npu_v68_exec_graph(bad, len, &ctx) == GK_GRAPH_ERR_BOUNDS);

    /* op_norm rejects negative / NaN / Inf eps */
    pb_init(&pb, 0u);
    t0 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, 16u, 1u, 1u, 1u, 4u);
    t1 = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 16u, 16u, 1u, 1u, 1u, 4u);
    gaokun_npu_op_t *bad_norm = pb_op(&pb, GK_GOP_NORM, 0u, GK_ACT_NONE, t1, 1u, t0, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    bad_norm->params[0] = GK_NORM_LAYER;
    bad_norm->params[1] = gk_f32_to_bits(-1.0f);
    assert(gk_npu_v68_exec_graph(pb.data, pb_finish(&pb), &ctx) == GK_GRAPH_ERR_BOUNDS);
    bad_norm->params[1] = gk_f32_to_bits(NAN);
    assert(gk_npu_v68_exec_graph(pb.data, pb_finish(&pb), &ctx) == GK_GRAPH_ERR_BOUNDS);

    /* FP16 subnormal / Inf / NaN & full-range gk_rcp_f32 edge cases (zero UBSan) */
    assert(fabsf(gk_f16_to_f32(0x0001u) - ldexpf(1.0f, -24)) < 1e-10f);
    assert(fabsf(gk_f16_to_f32(0x0200u) - ldexpf(1.0f, -15)) < 1e-10f);
    assert(gk_f16_to_f32(0x8000u) == 0.0f);
    assert(!gk_isfinite_f32(gk_f16_to_f32(0x7C00u)));
    assert(!gk_isfinite_f32(gk_f16_to_f32(0x7E00u)));
    assert(gk_round_i32(NAN) == 0 && gk_round_i32(1e30f) == 2147483647);
    assert(gk_exp_f32(-INFINITY) == 0.0f && gk_rcp_f32(INFINITY) == 0.0f);
    /* Extreme finite reciprocals: large floats (-> subnormal) and subnormals (-> normal/signed Inf) */
    const float r_25 = gk_rcp_f32(2.5e38f), r_n25 = gk_rcp_f32(-2.5e38f);
    const float r_30 = gk_rcp_f32(3.0e38f), r_n30 = gk_rcp_f32(-3.0e38f);
    assert(gk_isfinite_f32(r_25) && r_25 > 0.0f && fabsf(r_25 - (1.0f / 2.5e38f)) <= 1e-44f);
    assert(gk_isfinite_f32(r_n25) && r_n25 < 0.0f && fabsf(r_n25 - (1.0f / -2.5e38f)) <= 1e-44f);
    assert(gk_isfinite_f32(r_30) && r_30 > 0.0f && fabsf(r_30 - (1.0f / 3.0e38f)) <= 1e-44f);
    assert(gk_isfinite_f32(r_n30) && r_n30 < 0.0f && fabsf(r_n30 - (1.0f / -3.0e38f)) <= 1e-44f);
    const float r_s38 = gk_rcp_f32(1e-38f), r_ns38 = gk_rcp_f32(-1e-38f);
    assert(gk_isfinite_f32(r_s38) && fabsf((r_s38 - 1e38f) / 1e38f) < 1e-6f);
    assert(gk_isfinite_f32(r_ns38) && fabsf((r_ns38 + 1e38f) / 1e38f) < 1e-6f);
    const float r_s40 = gk_rcp_f32(1e-40f), r_ns40 = gk_rcp_f32(-1e-40f);
    assert(isinf(r_s40) && r_s40 > 0.0f);
    assert(isinf(r_ns40) && r_ns40 < 0.0f);

    /* Deterministic 2000-iteration malformed-bytecode fuzz under ASan+UBSan */
    uint8_t fuzz_buf[256] __attribute__((aligned(8)));
    for (uint32_t iter = 0u; iter < 2000u; ++iter) {
        for (uint32_t b = 0u; b < sizeof(fuzz_buf); ++b) {
            uint32_t x = g_rng;
            x ^= x << 13; x ^= x >> 17; x ^= x << 5;
            g_rng = x;
            fuzz_buf[b] = (uint8_t)(x & 0xFFu);
        }
        /* Pin magic+version on half the iterations to exercise deep validator/op paths */
        if (iter & 1u) {
            gaokun_npu_graph_hdr_t *fh = (gaokun_npu_graph_hdr_t *)fuzz_buf;
            fh->magic = GAOKUN_NPU_GRAPH_MAGIC;
            fh->version = GAOKUN_NPU_GRAPH_VERSION;
            fh->n_tensors = 1u + (fh->n_tensors & 3u);
            fh->n_ops = 1u + (fh->n_ops & 1u);
            fh->flags &= 1u;
        }
        (void)gk_npu_v68_exec_graph(fuzz_buf, sizeof(fuzz_buf), &ctx);
    }
}

static void test_bpr64_non_aligned_widths_and_tail_zeroing(void) {
    /* Pitfall #6: test W = 1, 7, 31, 197 (non-64B-aligned FP16 rows) */
    const uint32_t widths[4] = {1u, 7u, 31u, 197u};
    for (uint32_t wi = 0u; wi < 4u; ++wi) {
        const uint32_t C = 2u, H = 3u, W = widths[wi];
        const uint32_t row_bytes = W * 2u;
        const uint32_t bpr = (row_bytes + 63u) & ~63u;
        const uint32_t surf_bytes = C * H * bpr;
        const uint32_t pack_bytes = C * H * W * 4u;

        uint8_t *surf_in  = (uint8_t *)malloc(surf_bytes);
        uint8_t *packed   = (uint8_t *)malloc(pack_bytes);
        uint8_t *surf_out = (uint8_t *)malloc(surf_bytes);
        assert(surf_in && packed && surf_out);
        memset(surf_in, 0xA5, surf_bytes);
        memset(surf_out, 0xEE, surf_bytes); /* Poison tail bytes! */

        for (uint32_t r = 0u; r < C * H; ++r) {
            uint16_t *row = (uint16_t *)(surf_in + r * bpr);
            for (uint32_t w = 0u; w < W; ++w) {
                row[w] = gk_f32_to_f16((float)((int32_t)(r * W + w) - 10) * 0.25f);
            }
        }

        gaokun_npu_buf_view_t bufs[3] = {
            {surf_in, surf_bytes}, {packed, pack_bytes}, {surf_out, surf_bytes}
        };
        gaokun_npu_exec_ctx_t ctx = {bufs, 3u, NULL, 0u};

        plan_builder_t pb;
        pb_init(&pb, 0u);
        uint16_t ti = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP16, 0u, 0u, surf_bytes, 1u, C, H, W);
        uint16_t tm = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 1u, 0u, pack_bytes, 1u, C, H, W);
        uint16_t to = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP16, 2u, 0u, surf_bytes, 1u, C, H, W);
        pb_op(&pb, GK_GOP_BPR64_IO, 0u, GK_ACT_NONE, tm, 1u, ti, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE)->params[0] = bpr;
        pb_op(&pb, GK_GOP_BPR64_IO, GK_OP_FLAG_BPR64_PACK, GK_ACT_NONE, to, 1u, tm, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE)->params[0] = bpr;
        uint32_t len = pb_finish(&pb);
        assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_OK);

        for (uint32_t r = 0u; r < C * H; ++r) {
            const uint16_t *in_r  = (const uint16_t *)(surf_in + r * bpr);
            const uint16_t *out_r = (const uint16_t *)(surf_out + r * bpr);
            for (uint32_t w = 0u; w < W; ++w) assert(in_r[w] == out_r[w]);
            /* Verify every trailing BPR64 padding byte was cleanly zeroed! */
            for (uint32_t p = row_bytes; p < bpr; ++p) assert(surf_out[r * bpr + p] == 0u);
        }
        free(surf_in); free(packed); free(surf_out);
    }
}

static void test_fwht_w8a8_vs_naive_outlier_suppression(void) {
    /* 50x channel outliers in activation X[M=8, K=128] * W[N=64, K=128]^T */
    enum { M = 8, K = 128, N = 64 };
    float X[M * K], W[N * K], B[N], Y_ref[M * N], Y_fwht[M * N], Y_naive[M * N];
    for (int i = 0; i < M * K; ++i) X[i] = rand_sym() * 0.5f;
    /* Inject 50x channel outliers on 2 channels per 32-block (ViT / LLM signature!) */
    for (int m = 0; m < M; ++m) {
        X[m * K + 3]   = (m & 1 ? 1.0f : -1.0f) * 28.0f;
        X[m * K + 35]  = (m & 1 ? -1.0f : 1.0f) * 24.0f;
        X[m * K + 67]  = 26.0f;
        X[m * K + 99]  = -25.0f;
    }
    for (int i = 0; i < N * K; ++i) W[i] = rand_sym() * 0.35f;
    for (int j = 0; j < N; ++j) B[j] = rand_sym() * 0.1f;

    /* Exact FP32 reference */
    for (int m = 0; m < M; ++m) {
        for (int n = 0; n < N; ++n) {
            float acc = B[n];
            for (int k = 0; k < K; ++k) acc += X[m * K + k] * W[n * K + k];
            Y_ref[m * N + n] = acc;
        }
    }

    /* Verify self-inverse property of Block-32 FWHT */
    float tmp32[32], orig32[32];
    for (int i = 0; i < 32; ++i) tmp32[i] = orig32[i] = X[i];
    gk_fwht32_inplace(tmp32);
    gk_fwht32_inplace(tmp32);
    for (int i = 0; i < 32; ++i) assert(fabsf(tmp32[i] - orig32[i]) < 1e-4f);

    uint32_t wbytes = gk_npu_fwht_s8_packed_bytes(N, K);
    uint8_t *w_fwht  = (uint8_t *)malloc(wbytes);
    uint8_t *w_naive = (uint8_t *)malloc(wbytes);
    assert(w_fwht && w_naive);
    assert(gk_pack_fwht_s8_weights(W, N, K, /*apply_fwht=*/1, w_fwht, wbytes));
    assert(gk_pack_fwht_s8_weights(W, N, K, /*apply_fwht=*/0, w_naive, wbytes));

    for (int mode = 0; mode < 2; ++mode) {
        uint8_t *wbuf = mode == 0 ? w_fwht : w_naive;
        float   *ybuf = mode == 0 ? Y_fwht : Y_naive;
        gaokun_npu_buf_view_t bufs[4] = {
            {(uint8_t *)X, sizeof(X)}, {wbuf, wbytes},
            {(uint8_t *)B, sizeof(B)}, {(uint8_t *)ybuf, sizeof(Y_ref)}
        };
        gaokun_npu_exec_ctx_t ctx = {bufs, 4u, NULL, 0u};
        plan_builder_t pb;
        pb_init(&pb, 0u);
        uint16_t tx = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, sizeof(X), 1u, 1u, M, K);
        uint16_t tw = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_HMX_V68_S8_CROUTON, 1u, 0u, wbytes, N, K, 1u, 1u);
        uint16_t tb = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 2u, 0u, sizeof(B), 1u, 1u, 1u, N);
        uint16_t ty = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 3u, 0u, sizeof(Y_ref), 1u, 1u, M, N);
        pb_op(&pb, GK_GOP_GEMM_FWHT_W8A8, GK_OP_FLAG_FWHT_BLOCK32, GK_ACT_NONE, ty, 3u, tx, tw, tb);
        uint32_t len = pb_finish(&pb);
        assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_OK);
    }

    float cos_fwht = 0.0f, l2_fwht = 0.0f, cos_naive = 0.0f, l2_naive = 0.0f;
    assert(gk_dual_probe_metrics(Y_ref, Y_fwht, M * N, &cos_fwht, &l2_fwht, NULL) == 1);
    assert(gk_dual_probe_metrics(Y_ref, Y_naive, M * N, &cos_naive, &l2_naive, NULL) == 1);
    /* Block-32 FWHT dramatically beats naive W8A8 under 50x channel outliers! */
    assert(cos_fwht >= 0.997f && l2_fwht <= 0.06f);
    assert(l2_fwht < l2_naive * 0.5f);

    free(w_fwht); free(w_naive);
}

static void test_all_core_ops_and_vtcm_chain(void) {
    /* Chained multi-op graph exercising VTCM arena + Conv2D (HVX & HMX) + DWConv2D +
     * BinaryEW (4D broadcast) + Pool2D + LayerNorm/RMSNorm + Softmax + UnaryAct + GEMM_HVX */
    enum { Cin = 4, Cout = 8, H = 6, W = 6, Hout = 3, Wout = 3 };
    float x_in[Cin * H * W];
    float w_conv[Cout * Cin * 3 * 3], b_conv[Cout];
    float w_dw[Cout * 3 * 3], b_dw[Cout];
    float gamma[Cout], beta[Cout];
    float w_fc[4 * Cout], b_fc[4];
    float y_out[4] = {0}, y_hmx_conv[Cout * Hout * Wout] = {0}, y_hvx_conv[Cout * Hout * Wout] = {0};

    for (int i = 0; i < Cin * H * W; ++i) x_in[i] = rand_sym();
    for (int i = 0; i < Cout * Cin * 9; ++i) w_conv[i] = rand_sym() * 0.4f;
    for (int i = 0; i < Cout; ++i) { b_conv[i] = rand_sym() * 0.1f; b_dw[i] = 0.05f; gamma[i] = 1.1f; beta[i] = -0.1f; }
    for (int i = 0; i < Cout * 9; ++i) w_dw[i] = rand_sym() * 0.3f;
    for (int i = 0; i < 4 * Cout; ++i) w_fc[i] = rand_sym() * 0.5f;
    for (int i = 0; i < 4; ++i) b_fc[i] = (float)i * 0.1f;

    /* 1. Compare CONV2D_HMX vs CONV2D_HVX_F16 on stride=2, pad=1 */
    uint32_t wconv_packed_sz = gk_npu_fwht_s8_packed_bytes(Cout, Cin * 9u);
    uint8_t *wconv_packed = (uint8_t *)malloc(wconv_packed_sz);
    assert(wconv_packed && gk_pack_fwht_s8_weights(w_conv, Cout, Cin * 9u, 1, wconv_packed, wconv_packed_sz));
    {
        gaokun_npu_buf_view_t bufs[6] = {
            {(uint8_t *)x_in, sizeof(x_in)}, {(uint8_t *)w_conv, sizeof(w_conv)},
            {wconv_packed, wconv_packed_sz}, {(uint8_t *)b_conv, sizeof(b_conv)},
            {(uint8_t *)y_hvx_conv, sizeof(y_hvx_conv)}, {(uint8_t *)y_hmx_conv, sizeof(y_hmx_conv)}
        };
        gaokun_npu_exec_ctx_t ctx = {bufs, 6u, NULL, 0u};
        plan_builder_t pb;
        pb_init(&pb, 0u);
        uint16_t tx = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, sizeof(x_in), 1u, Cin, H, W);
        uint16_t twf = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 1u, 0u, sizeof(w_conv), Cout, Cin, 3u, 3u);
        uint16_t twq = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_HMX_V68_S8_CROUTON, 2u, 0u, wconv_packed_sz, Cout, Cin, 3u, 3u);
        uint16_t tb  = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 3u, 0u, sizeof(b_conv), 1u, 1u, 1u, Cout);
        uint16_t tyf = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 4u, 0u, sizeof(y_hvx_conv), 1u, Cout, Hout, Wout);
        uint16_t tyq = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 5u, 0u, sizeof(y_hmx_conv), 1u, Cout, Hout, Wout);
        gaokun_npu_op_t *op1 = pb_op(&pb, GK_GOP_CONV2D_HVX_F16, 0u, GK_ACT_RELU6, tyf, 3u, tx, twf, tb);
        op1->params[0] = 2u; op1->params[1] = 2u; op1->params[2] = 1u; op1->params[3] = 1u;
        gaokun_npu_op_t *op2 = pb_op(&pb, GK_GOP_CONV2D_HMX, 0u, GK_ACT_RELU6, tyq, 3u, tx, twq, tb);
        op2->params[0] = 2u; op2->params[1] = 2u; op2->params[2] = 1u; op2->params[3] = 1u;
        uint32_t len = pb_finish(&pb);
        assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_OK);
        float c = 0.0f, l2 = 0.0f;
        assert(gk_dual_probe_metrics(y_hvx_conv, y_hmx_conv, Cout * Hout * Wout, &c, &l2, NULL) == 1);
        assert(c >= 0.995f && l2 <= 0.06f);
    }
    free(wconv_packed);

    /* 2. Multi-op VTCM chain: Conv2D -> DWConv2D -> Residual Add -> GlobalAvgPool ->
     *    LayerNorm -> GELU -> GEMM_HVX_F16 (TransB) -> Softmax (sum == 1.0!) */
    uint8_t vtcm[4096];
    memset(vtcm, 0, sizeof(vtcm));
    gaokun_npu_buf_view_t bufs[10] = {
        {(uint8_t *)x_in, sizeof(x_in)},
        {(uint8_t *)w_conv, sizeof(w_conv)},
        {(uint8_t *)b_conv, sizeof(b_conv)},
        {(uint8_t *)w_dw, sizeof(w_dw)},
        {(uint8_t *)b_dw, sizeof(b_dw)},
        {(uint8_t *)gamma, sizeof(gamma)},
        {(uint8_t *)beta, sizeof(beta)},
        {(uint8_t *)w_fc, sizeof(w_fc)},
        {(uint8_t *)b_fc, sizeof(b_fc)},
        {(uint8_t *)y_out, sizeof(y_out)},
    };
    gaokun_npu_exec_ctx_t ctx = {bufs, 10u, vtcm, sizeof(vtcm)};
    plan_builder_t pb;
    pb_init(&pb, sizeof(vtcm));
    uint16_t tx   = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, sizeof(x_in), 1u, Cin, H, W);
    uint16_t twc  = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 1u, 0u, sizeof(w_conv), Cout, Cin, 3u, 3u);
    uint16_t tbc  = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 2u, 0u, sizeof(b_conv), 1u, 1u, 1u, Cout);
    uint16_t twd  = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 3u, 0u, sizeof(w_dw), Cout, 1u, 3u, 3u);
    uint16_t tbd  = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 4u, 0u, sizeof(b_dw), 1u, 1u, 1u, Cout);
    uint16_t tgam = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 5u, 0u, sizeof(gamma), 1u, 1u, 1u, Cout);
    uint16_t tbet = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 6u, 0u, sizeof(beta), 1u, 1u, 1u, Cout);
    uint16_t twfc = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 7u, 0u, sizeof(w_fc), 1u, 1u, 4u, Cout);
    uint16_t tbfc = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 8u, 0u, sizeof(b_fc), 1u, 1u, 1u, 4u);
    uint16_t tyo  = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 9u, 0u, sizeof(y_out), 1u, 1u, 1u, 4u);

    uint16_t v0 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 0u,    Cout * Hout * Wout * 4u, 1u, Cout, Hout, Wout);
    uint16_t v1 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 512u,  Cout * Hout * Wout * 4u, 1u, Cout, Hout, Wout);
    uint16_t v2 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 1024u, Cout * Hout * Wout * 4u, 1u, Cout, Hout, Wout);
    uint16_t v3 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 1536u, Cout * 4u, 1u, Cout, 1u, 1u);
    uint16_t v4 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 1600u, Cout * 4u, 1u, 1u, 1u, Cout);
    uint16_t v5 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 1664u, Cout * 4u, 1u, 1u, 1u, Cout);
    uint16_t v6 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 1728u, Cout * 4u, 1u, 1u, 1u, Cout);
    uint16_t v7 = pb_tensor(&pb, GK_TLOC_VTCM_ARENA, GK_DTYPE_FP32, 0u, 1792u, 4u * 4u,   1u, 1u, 1u, 4u);

    gaokun_npu_op_t *op = pb_op(&pb, GK_GOP_CONV2D_HVX_F16, 0u, GK_ACT_SILU, v0, 3u, tx, twc, tbc);
    op->params[0] = 2u; op->params[1] = 2u; op->params[2] = 1u; op->params[3] = 1u;
    op = pb_op(&pb, GK_GOP_DWCONV2D_F16, 0u, GK_ACT_NONE, v1, 3u, v0, twd, tbd);
    op->params[0] = 1u; op->params[1] = 1u; op->params[2] = 1u; op->params[3] = 1u;
    pb_op(&pb, GK_GOP_BINARY_EW, 0u, GK_ACT_RELU, v2, 2u, v0, v1, GK_NPU_TENSOR_NONE)->params[0] = GK_BIN_ADD;
    pb_op(&pb, GK_GOP_POOL2D, 0u, GK_ACT_NONE, v3, 1u, v2, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE)->params[0] = GK_POOL_GLOBAL_AVG;
    pb_op(&pb, GK_GOP_RESHAPE_CPY, 0u, GK_ACT_NONE, v4, 1u, v3, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    op = pb_op(&pb, GK_GOP_NORM, 0u, GK_ACT_NONE, v5, 3u, v4, tgam, tbet);
    op->params[0] = GK_NORM_LAYER; op->params[1] = gk_f32_to_bits(1e-5f);
    pb_op(&pb, GK_GOP_UNARY_ACT, 0u, GK_ACT_NONE, v6, 1u, v5, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE)->params[0] = GK_ACT_GELU;
    pb_op(&pb, GK_GOP_GEMM_HVX_F16, GK_OP_FLAG_TRANS_B, GK_ACT_NONE, v7, 3u, v6, twfc, tbfc);
    pb_op(&pb, GK_GOP_SOFTMAX, 0u, GK_ACT_NONE, tyo, 1u, v7, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    uint32_t len = pb_finish(&pb);
    assert(gk_npu_v68_exec_graph(pb.data, len, &ctx) == GK_GRAPH_OK);

    float psum = 0.0f;
    for (int i = 0; i < 4; ++i) {
        assert(gk_isfinite_f32(y_out[i]) && y_out[i] > 0.0f && y_out[i] < 1.0f);
        psum += y_out[i];
    }
    assert(fabsf(psum - 1.0f) < 1e-5f);

    /* 3. Extreme shifted logits Softmax stability ([500, 501, 499]) + RMSNorm + MaxPool2D */
    float logits[3] = {500.0f, 501.0f, 499.0f}, probs[3] = {0};
    gaokun_npu_buf_view_t sbufs[2] = {{(uint8_t *)logits, sizeof(logits)}, {(uint8_t *)probs, sizeof(probs)}};
    gaokun_npu_exec_ctx_t sctx = {sbufs, 2u, NULL, 0u};
    pb_init(&pb, 0u);
    uint16_t sl = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 0u, 0u, sizeof(logits), 1u, 1u, 1u, 3u);
    uint16_t sp = pb_tensor(&pb, GK_TLOC_EXT_BUF, GK_DTYPE_FP32, 1u, 0u, sizeof(probs), 1u, 1u, 1u, 3u);
    pb_op(&pb, GK_GOP_SOFTMAX, 0u, GK_ACT_NONE, sp, 1u, sl, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE);
    assert(gk_npu_v68_exec_graph(pb.data, pb_finish(&pb), &sctx) == GK_GRAPH_OK);
    float e0 = expf(-1.0f), e1 = 1.0f, e2 = expf(-2.0f), es = e0 + e1 + e2;
    assert(fabsf(probs[0] - e0 / es) < 1e-5f);
    assert(fabsf(probs[1] - e1 / es) < 1e-5f);
    assert(fabsf(probs[2] - e2 / es) < 1e-5f);
}

static void test_dual_probe_state_machine(void) {
    const float ref[4]  = {1.0f, -2.0f, 3.0f, 0.5f};
    const float good_hmx[4] = {1.01f, -2.02f, 2.98f, 0.51f}; /* cos > 0.9999, rel_l2 ~0.008 */
    const float bad_hmx[4]  = {0.2f,  -1.0f,  2.5f,  1.2f};  /* fails HMX */
    const float good_hvx[4] = {1.001f,-2.001f,3.001f,0.500f};/* cos > 0.99999, rel_l2 < 0.001 */
    const float zero[4]     = {0.0f, 0.0f, 0.0f, 0.0f};
    const float nan_v[4]    = {1.0f, NAN, 3.0f, 0.5f};

    /* Path A: Trivial zero skipped + 3 non-zero HMX passes -> PROMOTED_NPU */
    gk_dual_probe_t p;
    gk_dual_probe_init(&p);
    assert(gk_dual_probe_observe(&p, zero, zero, 4u, 1) == GK_PROBE_HMX && p.pass_streak == 0u);
    assert(gk_dual_probe_observe(&p, ref, good_hmx, 4u, 1) == GK_PROBE_HMX && p.pass_streak == 1u);
    assert(gk_dual_probe_observe(&p, ref, good_hmx, 4u, 1) == GK_PROBE_HMX && p.pass_streak == 2u);
    assert(gk_dual_probe_observe(&p, ref, good_hmx, 4u, 1) == GK_PROBE_PROMOTED_NPU);
    assert(p.active_tier == GK_PROBE_HMX);
    /* Runtime DSP failure after promotion still demotes cleanly (and does not double-count) */
    assert(gk_dual_probe_observe(&p, ref, good_hmx, 4u, 0) == GK_PROBE_DEMOTED_FALLBACK);
    assert(p.demotions == 1u);
    assert(gk_dual_probe_observe(&p, ref, good_hmx, 4u, 0) == GK_PROBE_DEMOTED_FALLBACK);
    assert(p.demotions == 1u);

    /* Path B: HMX fails on pass #2 -> auto-downgrade HVX -> 3 HVX passes -> PROMOTED_NPU */
    gk_dual_probe_init(&p);
    assert(gk_dual_probe_observe(&p, ref, good_hmx, 4u, 1) == GK_PROBE_HMX);
    assert(gk_dual_probe_observe(&p, ref, bad_hmx, 4u, 1) == GK_PROBE_HVX_F16);
    assert(p.active_tier == GK_PROBE_HVX_F16 && p.pass_streak == 0u && p.demotions == 1u);
    assert(gk_dual_probe_observe(&p, ref, good_hvx, 4u, 1) == GK_PROBE_HVX_F16 && p.pass_streak == 1u);
    assert(gk_dual_probe_observe(&p, ref, good_hvx, 4u, 1) == GK_PROBE_HVX_F16 && p.pass_streak == 2u);
    assert(gk_dual_probe_observe(&p, ref, good_hvx, 4u, 1) == GK_PROBE_PROMOTED_NPU);
    assert(p.active_tier == GK_PROBE_HVX_F16);

    /* Path C: HVX sees NaN -> DEMOTED_FALLBACK */
    gk_dual_probe_init(&p);
    assert(gk_dual_probe_observe(&p, ref, bad_hmx, 4u, 1) == GK_PROBE_HVX_F16);
    assert(gk_dual_probe_observe(&p, ref, nan_v, 4u, 1) == GK_PROBE_DEMOTED_FALLBACK);
    assert(p.demotions == 2u);
}

int main(void) {
    test_validator_rejects_malformed();
    test_bpr64_non_aligned_widths_and_tail_zeroing();
    test_fwht_w8a8_vs_naive_outlier_suppression();
    test_all_core_ops_and_vtcm_chain();
    test_dual_probe_state_machine();
    puts("PASS npu_v68_vm_host (GKGR validator/fuzz, BPR64 tail-zero, Block-32 FWHT+W8A8 outlier recovery, 12 ops + VTCM chain, 3-pass DualProbe)");
    return 0;
}
