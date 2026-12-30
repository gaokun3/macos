/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* L2 Userspace Graph Compiler & VTCM Liveness Arena Packer for Hexagon v68 ("GKGR").
 * Pure C11/C++17 host library — emits aligned GKGR bytecodes verified by
 * gk_npu_validate_graph() and executed by libgaokun_htp_v68_skel.so. */
#ifndef GAOKUN_NPU_BUILDER_H
#define GAOKUN_NPU_BUILDER_H

#include <stddef.h>
#include <stdint.h>
#include "gaokun_npu_graph.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GK_NPU_DEFAULT_VTCM_ALIGN  128u              /* 1 HVX-128B vector width */
#define GK_NPU_DEFAULT_VTCM_BUDGET (8u * 1024u * 1024u) /* SC8280XP v68 8 MiB VTCM */
#define GK_NPU_MAX_PACK_K          4096u

enum GaokunNpuBuildErr {
    GK_BUILD_OK              = 0,
    GK_BUILD_ERR_NULL        = -1,
    GK_BUILD_ERR_LIMIT       = -2,
    GK_BUILD_ERR_DTYPE       = -3,
    GK_BUILD_ERR_SHAPE       = -4,
    GK_BUILD_ERR_OVERFLOW    = -5,
    GK_BUILD_ERR_OPCODE      = -6,
    GK_BUILD_ERR_DAG         = -7,
    GK_BUILD_ERR_VTCM_BUDGET = -8,
    GK_BUILD_ERR_BUF_SMALL   = -9,
    GK_BUILD_ERR_ALIGN       = -10,
    GK_BUILD_ERR_WEIGHT      = -11,
};

typedef struct {
    uint32_t vtcm_arena_bytes; /* Packed peak VTCM arena size (aligned to vtcm_align) */
    uint32_t vtcm_naive_bytes; /* Sum of aligned VTCM tensor sizes without reuse */
    uint32_t vtcm_reuse_count; /* Count of VTCM tensors reusing a prior dead slot */
    uint32_t plan_bytes;       /* Exact serialized GKGR bytecode size in bytes */
} gk_npu_build_stats_t;

typedef struct {
    uint32_t vtcm_align;
    uint32_t vtcm_budget;
    uint32_t enable_prof;
    uint32_t prof_buf_offset;
    uint32_t n_tensors;
    uint32_t n_ops;
    gaokun_npu_tensor_t tensors[GK_NPU_MAX_TENSORS];
    gaokun_npu_op_t     ops[GK_NPU_MAX_OPS];
    int32_t             def_op[GK_NPU_MAX_TENSORS];
    int32_t             last_use_op[GK_NPU_MAX_TENSORS];
    uint8_t             is_vtcm[GK_NPU_MAX_TENSORS];
} gk_npu_builder_t;

/* Initialize builder with VTCM alignment (power of 2 in [64, 4096], 0 -> 128)
 * and VTCM byte budget (0 -> 8 MiB). */
int gk_npu_b_init(gk_npu_builder_t *b, uint32_t vtcm_align, uint32_t vtcm_budget);

/* Enable optional per-op Hexagon UPCYCLE profiling in EXT_BUF[0] at 8B-aligned offset. */
int gk_npu_b_enable_prof(gk_npu_builder_t *b, uint32_t prof_buf_offset);

/* Declare an external buffer tensor (inputs, outputs, packed weights).
 * Returns tensor ID [0..GK_NPU_MAX_TENSORS-1] or negative GaokunNpuBuildErr. */
int32_t gk_npu_b_add_ext(gk_npu_builder_t *b,
                         uint16_t dtype,
                         uint32_t ext_idx,
                         uint32_t byte_offset,
                         uint32_t byte_size,
                         uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3);

/* Declare an on-chip VTCM intermediate tensor (offset assigned by liveness packer).
 * Returns tensor ID [0..GK_NPU_MAX_TENSORS-1] or negative GaokunNpuBuildErr. */
int32_t gk_npu_b_add_vtcm(gk_npu_builder_t *b,
                          uint16_t dtype,
                          uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3);

/* Generic op emitter with strict SSA / topological DAG checking.
 * Returns op index >= 0 or negative GaokunNpuBuildErr. */
int32_t gk_npu_b_add_op(gk_npu_builder_t *b,
                        uint16_t opcode,
                        uint16_t flags,
                        uint16_t fused_act,
                        uint16_t out_id,
                        uint16_t n_inputs,
                        const uint16_t *in_ids,
                        const uint32_t params[12]);

/* Typed convenience emitters for the 12 core Hexagon v68 VM ops. */
int32_t gk_npu_b_bpr64_io(gk_npu_builder_t *b, uint16_t in_id, uint16_t out_id,
                          uint32_t bpr_bytes, int pack);
int32_t gk_npu_b_gemm_fwht(gk_npu_builder_t *b, uint16_t x_id, uint16_t w_id,
                           uint16_t bias_or_none, uint16_t out_id, uint16_t fused_act);
int32_t gk_npu_b_gemm_hvx(gk_npu_builder_t *b, uint16_t a_id, uint16_t b_id,
                          uint16_t bias_or_none, uint16_t out_id,
                          int trans_b, uint16_t fused_act);
int32_t gk_npu_b_conv2d(gk_npu_builder_t *b, uint16_t x_id, uint16_t w_id,
                        uint16_t bias_or_none, uint16_t out_id, int use_hmx,
                        uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw,
                        uint32_t dh, uint32_t dw, uint16_t fused_act);
int32_t gk_npu_b_dwconv2d(gk_npu_builder_t *b, uint16_t x_id, uint16_t w_id,
                          uint16_t bias_or_none, uint16_t out_id,
                          uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw,
                          uint16_t fused_act);
int32_t gk_npu_b_norm(gk_npu_builder_t *b, uint16_t x_id,
                      uint16_t gamma_or_none, uint16_t beta_or_none,
                      uint16_t out_id, uint32_t kind, float eps);
int32_t gk_npu_b_softmax(gk_npu_builder_t *b, uint16_t x_id, uint16_t out_id);
int32_t gk_npu_b_unary(gk_npu_builder_t *b, uint16_t x_id, uint16_t out_id, uint16_t act);
int32_t gk_npu_b_binary(gk_npu_builder_t *b, uint16_t a_id, uint16_t b_id,
                        uint16_t out_id, uint32_t bin_op, uint16_t fused_act);
int32_t gk_npu_b_pool2d(gk_npu_builder_t *b, uint16_t x_id, uint16_t out_id,
                        uint32_t kind, uint32_t kh, uint32_t kw,
                        uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw);
int32_t gk_npu_b_reshape_cpy(gk_npu_builder_t *b, uint16_t x_id, uint16_t out_id);

/* Return exact byte length required for serialized GKGR plan (0 if empty/invalid). */
uint32_t gk_npu_b_plan_bytes(const gk_npu_builder_t *b);

/* Run closed-interval VTCM liveness arena packing and serialize 4B-aligned GKGR plan.
 * Returns GK_BUILD_OK (0) or negative GaokunNpuBuildErr. */
int gk_npu_b_finalize(gk_npu_builder_t *b,
                      uint8_t *plan_out,
                      uint32_t plan_cap,
                      gk_npu_build_stats_t *stats_out);

/* Offline HMX_V68_S8_CROUTON weight packers (FP32 and FP16, with optional Block-32 FWHT).
 * Precomputes per-output-channel scale_w[N] and exact row_sum[N] for v68 U8xS8 cancellation. */
int gk_npu_pack_weights_f32(const float *W, uint32_t N, uint32_t K, int apply_fwht,
                            uint8_t *dst, uint32_t dst_bytes);
int gk_npu_pack_weights_f16(const uint16_t *W_f16, uint32_t N, uint32_t K, int apply_fwht,
                            uint8_t *dst, uint32_t dst_bytes);
int gk_npu_pack_conv2d_weights_f32(const float *W_oihw,
                                   uint32_t Cout, uint32_t Cin, uint32_t KH, uint32_t KW,
                                   int apply_fwht, uint8_t *dst, uint32_t dst_bytes);
int gk_npu_pack_conv2d_weights_f16(const uint16_t *W_oihw_f16,
                                   uint32_t Cout, uint32_t Cin, uint32_t KH, uint32_t KW,
                                   int apply_fwht, uint8_t *dst, uint32_t dst_bytes);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GAOKUN_NPU_BUILDER_H */
