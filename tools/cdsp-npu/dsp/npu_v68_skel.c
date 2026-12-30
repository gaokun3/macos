/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Freestanding Hexagon v68 Graph Bytecode VM ("GKGR") skeleton.
 * Compiles identically for:
 *   1. Hexagon v68 + HVX 128B shared object (clang --target=hexagon-unknown-elf
 *      -mv68 -mhvx -mhvx-length=128b -O2 -fPIC -ffreestanding -fno-builtin +
 *      ld.lld -shared -Bsymbolic --no-undefined -> 0 undefined symbols)
 *   2. macOS host ASan+UBSan deterministic reference & fuzz verification. */
#include "gaokun_npu_graph.h"
#include "npu_fwht_w8a8.h"
#include "gaokun_fastrpc_skel.h"

#define GK_EXPORT __attribute__((visibility("default")))
#define GK_MAX_QUANT_K 4096u

static inline uint8_t *gk_tensor_ptr(const gaokun_npu_tensor_t *t,
                                     const gaokun_npu_exec_ctx_t *ctx) {
    if (t->loc == GK_TLOC_VTCM_ARENA) return ctx->vtcm + t->byte_offset;
    return ctx->ext_bufs[t->ext_idx].data + t->byte_offset;
}

static inline float gk_read_elem_f32(const uint8_t *p, uint16_t dtype, uint32_t idx) {
    if (dtype == GK_DTYPE_FP32) return ((const float *)p)[idx];
    if (dtype == GK_DTYPE_FP16) return gk_f16_to_f32(((const uint16_t *)p)[idx]);
    if (dtype == GK_DTYPE_INT8) return (float)((const int8_t *)p)[idx];
    if (dtype == GK_DTYPE_UINT8) return (float)p[idx];
    if (dtype == GK_DTYPE_INT32) return (float)((const int32_t *)p)[idx];
    return 0.0f;
}

static inline void gk_write_elem_f32(uint8_t *p, uint16_t dtype, uint32_t idx, float val) {
    if (dtype == GK_DTYPE_FP32) ((float *)p)[idx] = val;
    else if (dtype == GK_DTYPE_FP16) ((uint16_t *)p)[idx] = gk_f32_to_f16(val);
    else if (dtype == GK_DTYPE_INT32) ((int32_t *)p)[idx] = gk_round_i32(val);
}

static inline int gk_is_float_dtype(uint16_t dtype) {
    return dtype == GK_DTYPE_FP32 || dtype == GK_DTYPE_FP16;
}

/* Freestanding 32-bit unsigned division (avoids __hexagon_udivsi3 under --no-undefined). */
static inline uint32_t gk_udiv32(uint32_t a, uint32_t b) {
    if (b <= 1u) return a;
    if (b == 2u) return a >> 1;
    uint32_t q = 0u, rem = 0u;
    for (int i = 31; i >= 0; --i) {
        rem = (rem << 1) | ((a >> i) & 1u);
        if (rem >= b) {
            rem -= b;
            q |= (1u << i);
        }
    }
    return q;
}

static inline uint64_t gk_read_pcycles(uint32_t host_step) {
#ifdef __hexagon__
    (void)host_step;
    uint64_t v = 0ULL;
    __asm__ volatile("%0 = c31:30" : "=r"(v));
    return v;
#else
    return (uint64_t)(host_step + 1u);
#endif
}

/* -------------------------------------------------------------------------
 * Op 1: GK_GOP_BPR64_IO (IOSurface 64B-aligned NCHW <-> compact NCHW)
 * params[0] = bpr_bytes (must be >= W * elem_bytes and 64-byte aligned on IOSurface side).
 * flags & GK_OP_FLAG_BPR64_PACK: 0 = unpack IOSurface -> packed; 1 = pack + zero tail!
 * ------------------------------------------------------------------------- */
static int32_t op_bpr64_io(const gaokun_npu_op_t *op,
                           const gaokun_npu_tensor_t *tensors,
                           const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs != 1u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *in  = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *out = &tensors[op->out];
    if (!gk_is_float_dtype(in->dtype) || !gk_is_float_dtype(out->dtype)) return GK_GRAPH_ERR_DTYPE;
    for (uint32_t d = 0u; d < 4u; ++d) {
        if (in->dims[d] != out->dims[d]) return GK_GRAPH_ERR_SHAPE;
    }
    const uint32_t N = in->dims[0], C = in->dims[1], H = in->dims[2], W = in->dims[3];
    const uint32_t rows = N * C * H;
    const uint32_t bpr = op->params[0];
    const int pack = (op->flags & GK_OP_FLAG_BPR64_PACK) != 0u;
    const uint32_t surf_eb = gk_npu_dtype_elem_bytes(pack ? out->dtype : in->dtype);
    const uint64_t row_bytes64 = (uint64_t)W * (uint64_t)surf_eb;
    if (row_bytes64 > (uint64_t)bpr || (bpr & 63u) != 0u) return GK_GRAPH_ERR_BOUNDS;
    const uint32_t row_bytes = (uint32_t)row_bytes64;
    if ((uint64_t)rows * (uint64_t)bpr > (uint64_t)(pack ? out->byte_size : in->byte_size))
        return GK_GRAPH_ERR_BOUNDS;

    const uint8_t *src = gk_tensor_ptr(in, ctx);
    uint8_t *dst = gk_tensor_ptr(out, ctx);
    const uint32_t tail_bytes = bpr - row_bytes;

    for (uint32_t r = 0u; r < rows; ++r) {
        if (!pack) {
            const uint8_t *srow = src + r * bpr;
            uint32_t out_base = r * W;
            for (uint32_t w = 0u; w < W; ++w) {
                gk_write_elem_f32(dst, out->dtype, out_base + w,
                                  gk_read_elem_f32(srow, in->dtype, w));
            }
        } else {
            uint8_t *drow = dst + r * bpr;
            uint32_t in_base = r * W;
            for (uint32_t w = 0u; w < W; ++w) {
                gk_write_elem_f32(drow, out->dtype, w,
                                  gk_read_elem_f32(src, in->dtype, in_base + w));
            }
            /* Pitfall #6 guard: ALWAYS zero trailing BPR64 padding bytes! */
            if (tail_bytes > 0u) gk_zero_bytes(drow + row_bytes, tail_bytes);
        }
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Op 3: GK_GOP_GEMM_FWHT_W8A8 (Online Block-32 FWHT + U8xS8 + row_sum cancel)
 * in[0]: X [1, 1, M, K] (FP32/FP16)
 * in[1]: W [N, K, 1, 1] (GK_DTYPE_HMX_V68_S8_CROUTON)
 * in[2]: optional bias [1, 1, 1, N] (FP32/FP16)
 * out  : Y [1, 1, M, N] (FP32/FP16)
 * ------------------------------------------------------------------------- */
static __attribute__((noinline)) int32_t op_gemm_fwht_w8a8(const gaokun_npu_op_t *op,
                                                           const gaokun_npu_tensor_t *tensors,
                                                           const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs < 2u || op->n_inputs > 3u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *tx = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *tw = &tensors[op->in[1]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    const gaokun_npu_tensor_t *tb = (op->n_inputs == 3u) ? &tensors[op->in[2]] : NULL;

    if (!gk_is_float_dtype(tx->dtype) || tw->dtype != GK_DTYPE_HMX_V68_S8_CROUTON ||
        !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;
    if (tb && !gk_is_float_dtype(tb->dtype)) return GK_GRAPH_ERR_DTYPE;

    const uint32_t M = tx->dims[0] * tx->dims[1] * tx->dims[2];
    const uint32_t K = tx->dims[3];
    const uint32_t N = tw->dims[0];
    if (tw->dims[1] * tw->dims[2] * tw->dims[3] != K) return GK_GRAPH_ERR_SHAPE;
    if (ty->dims[0] * ty->dims[1] * ty->dims[2] != M || ty->dims[3] != N) return GK_GRAPH_ERR_SHAPE;
    if (tb && tb->dims[0] * tb->dims[1] * tb->dims[2] * tb->dims[3] != N) return GK_GRAPH_ERR_SHAPE;

    const uint8_t *wptr = gk_tensor_ptr(tw, ctx);
    const gk_fwht_s8_hdr_t *whdr = (const gk_fwht_s8_hdr_t *)wptr;
    const uint32_t K_pad_exp = (K + 31u) & ~31u;
    if (K == 0u || K > GK_MAX_QUANT_K || whdr->N != N || whdr->K != K ||
        whdr->K_pad != K_pad_exp) return GK_GRAPH_ERR_SHAPE;
    const uint32_t K_pad = whdr->K_pad;
    if (gk_npu_fwht_s8_packed_bytes(N, K) > tw->byte_size) return GK_GRAPH_ERR_BOUNDS;

    const int apply_fwht = (whdr->flags & 1u) != 0u;
    const float   *w_scale = (const float *)(wptr + 16u);
    const int32_t *w_sum   = (const int32_t *)(wptr + 16u + N * 4u);
    const int8_t  *w_q     = (const int8_t *)(wptr + 16u + N * 8u);
    const int32_t max_wsum = (int32_t)(128u * K_pad);
    for (uint32_t n = 0u; n < N; ++n) {
        if (w_sum[n] < -max_wsum || w_sum[n] > max_wsum) return GK_GRAPH_ERR_BOUNDS;
    }

    const uint8_t *xptr = gk_tensor_ptr(tx, ctx);
    const uint8_t *bptr = tb ? gk_tensor_ptr(tb, ctx) : NULL;
    uint8_t *yptr = gk_tensor_ptr(ty, ctx);

    /* Stream Block-32 FWHT directly in 128B L1 tiles -> keeps stack <= 4.5 KiB on QuRT! */
    uint8_t row_u8[GK_MAX_QUANT_K] __attribute__((aligned(128)));
    float blk[32] __attribute__((aligned(128)));

    for (uint32_t m = 0u; m < M; ++m) {
        const uint32_t xbase = m * K;
        float amax = 0.0f;
        for (uint32_t k0 = 0u; k0 < K_pad; k0 += 32u) {
            for (uint32_t c = 0u; c < 32u; ++c) {
                blk[c] = (k0 + c < K) ? gk_read_elem_f32(xptr, tx->dtype, xbase + k0 + c) : 0.0f;
            }
            if (apply_fwht) gk_fwht32_inplace(blk);
            for (uint32_t c = 0u; c < 32u; ++c) {
                float a = gk_fabs_f32(blk[c]);
                if (a > amax) amax = a;
            }
        }
        const float sx = (amax > 0.0f) ? (amax * (1.0f / 127.0f)) : 1.0f;
        const float inv_sx = (amax > 0.0f) ? (127.0f * gk_rcp_f32(amax)) : 0.0f;
        for (uint32_t k0 = 0u; k0 < K_pad; k0 += 32u) {
            for (uint32_t c = 0u; c < 32u; ++c) {
                blk[c] = (k0 + c < K) ? gk_read_elem_f32(xptr, tx->dtype, xbase + k0 + c) : 0.0f;
            }
            if (apply_fwht) gk_fwht32_inplace(blk);
            for (uint32_t c = 0u; c < 32u; ++c) {
                int32_t q = gk_round_i32(blk[c] * inv_sx) + 128;
                if (q < 1) q = 1;
                else if (q > 255) q = 255;
                row_u8[k0 + c] = (uint8_t)q;
            }
        }
        const uint32_t ybase = m * N;
        for (uint32_t n = 0u; n < N; ++n) {
            const int32_t acc = gk_dot_u8_s8(row_u8, w_q + n * K_pad, K_pad);
            /* Cancel +128 unsigned zero-point offset using precomputed row_sum[n] */
            float val = sx * w_scale[n] * (float)(acc - 128 * w_sum[n]);
            if (bptr) val += gk_read_elem_f32(bptr, tb->dtype, n);
            val = gk_apply_act_f32(val, op->fused_act);
            gk_write_elem_f32(yptr, ty->dtype, ybase + n, val);
        }
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Op 5: GK_GOP_GEMM_HVX_F16 (Tier-HVX Vqf32 FP32/FP16 GEMM)
 * in[0]: A [1, 1, M, K]
 * in[1]: B [1, 1, K, N] (or [1, 1, N, K] when GK_OP_FLAG_TRANS_B)
 * in[2]: optional bias [1, 1, 1, N]
 * ------------------------------------------------------------------------- */
static int32_t op_gemm_hvx_f16(const gaokun_npu_op_t *op,
                               const gaokun_npu_tensor_t *tensors,
                               const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs < 2u || op->n_inputs > 3u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *ta = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *tb = &tensors[op->in[1]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    const gaokun_npu_tensor_t *tbias = (op->n_inputs == 3u) ? &tensors[op->in[2]] : NULL;
    if (!gk_is_float_dtype(ta->dtype) || !gk_is_float_dtype(tb->dtype) ||
        !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;
    if (tbias && !gk_is_float_dtype(tbias->dtype)) return GK_GRAPH_ERR_DTYPE;

    const int trans_b = (op->flags & GK_OP_FLAG_TRANS_B) != 0u;
    const uint32_t M = ta->dims[0] * ta->dims[1] * ta->dims[2];
    const uint32_t K = ta->dims[3];
    const uint32_t N = trans_b ? (tb->dims[0] * tb->dims[1] * tb->dims[2]) : tb->dims[3];
    const uint32_t bk = trans_b ? tb->dims[3] : (tb->dims[0] * tb->dims[1] * tb->dims[2]);
    if (bk != K) return GK_GRAPH_ERR_SHAPE;
    if (ty->dims[0] * ty->dims[1] * ty->dims[2] != M || ty->dims[3] != N) return GK_GRAPH_ERR_SHAPE;
    if (tbias && tbias->dims[0] * tbias->dims[1] * tbias->dims[2] * tbias->dims[3] != N)
        return GK_GRAPH_ERR_SHAPE;

    const uint8_t *aptr = gk_tensor_ptr(ta, ctx);
    const uint8_t *bptr = gk_tensor_ptr(tb, ctx);
    const uint8_t *biasptr = tbias ? gk_tensor_ptr(tbias, ctx) : NULL;
    uint8_t *yptr = gk_tensor_ptr(ty, ctx);

    for (uint32_t m = 0u; m < M; ++m) {
        for (uint32_t n = 0u; n < N; ++n) {
            float acc = 0.0f;
            if (trans_b && ta->dtype == GK_DTYPE_FP32 && tb->dtype == GK_DTYPE_FP32) {
                acc = gk_dot_f32(((const float *)aptr) + m * K,
                                 ((const float *)bptr) + n * K, K);
            } else if (trans_b) {
                for (uint32_t k = 0u; k < K; ++k) {
                    acc += gk_read_elem_f32(aptr, ta->dtype, m * K + k) *
                           gk_read_elem_f32(bptr, tb->dtype, n * K + k);
                }
            } else {
                for (uint32_t k = 0u; k < K; ++k) {
                    acc += gk_read_elem_f32(aptr, ta->dtype, m * K + k) *
                           gk_read_elem_f32(bptr, tb->dtype, k * N + n);
                }
            }
            if (biasptr) acc += gk_read_elem_f32(biasptr, tbias->dtype, n);
            acc = gk_apply_act_f32(acc, op->fused_act);
            gk_write_elem_f32(yptr, ty->dtype, m * N + n, acc);
        }
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Ops 8 & 9: GK_GOP_CONV2D_HMX / GK_GOP_CONV2D_HVX_F16 (NCHW)
 * params[0..5]: stride_h, stride_w, pad_h, pad_w, dil_h, dil_w
 * HMX: in[1] is GK_DTYPE_HMX_V68_S8_CROUTON [C_out, C_in, KH, KW], params[6..7]=KH,KW
 * HVX: in[1] is FP32/FP16 [C_out, C_in, KH, KW]
 * ------------------------------------------------------------------------- */
static __attribute__((noinline)) int32_t op_conv2d(const gaokun_npu_op_t *op,
                                                  const gaokun_npu_tensor_t *tensors,
                                                  const gaokun_npu_exec_ctx_t *ctx,
                                                  int use_hmx) {
    if (op->n_inputs < 2u || op->n_inputs > 3u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *tx = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *tw = &tensors[op->in[1]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    const gaokun_npu_tensor_t *tb = (op->n_inputs == 3u) ? &tensors[op->in[2]] : NULL;

    if (!gk_is_float_dtype(tx->dtype) || !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;
    if (use_hmx && tw->dtype != GK_DTYPE_HMX_V68_S8_CROUTON) return GK_GRAPH_ERR_DTYPE;
    if (!use_hmx && !gk_is_float_dtype(tw->dtype)) return GK_GRAPH_ERR_DTYPE;
    if (tb && !gk_is_float_dtype(tb->dtype)) return GK_GRAPH_ERR_DTYPE;

    const uint32_t N = tx->dims[0], Cin = tx->dims[1], Hin = tx->dims[2], Win = tx->dims[3];
    const uint32_t Cout = tw->dims[0], KH = tw->dims[2], KW = tw->dims[3];
    const uint32_t sh = op->params[0] ? op->params[0] : 1u;
    const uint32_t sw = op->params[1] ? op->params[1] : 1u;
    const uint32_t ph = op->params[2], pw = op->params[3];
    const uint32_t dh = op->params[4] ? op->params[4] : 1u;
    const uint32_t dw = op->params[5] ? op->params[5] : 1u;
    if (tw->dims[1] != Cin || KH == 0u || KW == 0u) return GK_GRAPH_ERR_SHAPE;

    const uint64_t eff_kh = (uint64_t)(KH - 1u) * (uint64_t)dh + 1ULL;
    const uint64_t eff_kw = (uint64_t)(KW - 1u) * (uint64_t)dw + 1ULL;
    const uint64_t h_pad  = (uint64_t)Hin + 2ULL * (uint64_t)ph;
    const uint64_t w_pad  = (uint64_t)Win + 2ULL * (uint64_t)pw;
    if (h_pad < eff_kh || w_pad < eff_kw || h_pad > 0x3FFFFFFFULL || w_pad > 0x3FFFFFFFULL)
        return GK_GRAPH_ERR_SHAPE;
    const uint32_t Hout = gk_udiv32((uint32_t)(h_pad - eff_kh), sh) + 1u;
    const uint32_t Wout = gk_udiv32((uint32_t)(w_pad - eff_kw), sw) + 1u;
    if (ty->dims[0] != N || ty->dims[1] != Cout || ty->dims[2] != Hout || ty->dims[3] != Wout)
        return GK_GRAPH_ERR_SHAPE;
    if (tb && tb->dims[0] * tb->dims[1] * tb->dims[2] * tb->dims[3] != Cout)
        return GK_GRAPH_ERR_SHAPE;

    const uint8_t *xptr = gk_tensor_ptr(tx, ctx);
    const uint8_t *wptr = gk_tensor_ptr(tw, ctx);
    const uint8_t *bptr = tb ? gk_tensor_ptr(tb, ctx) : NULL;
    uint8_t *yptr = gk_tensor_ptr(ty, ctx);

    if (use_hmx) {
        const uint64_t K64 = (uint64_t)Cin * (uint64_t)KH * (uint64_t)KW;
        if (K64 == 0ULL || K64 > GK_MAX_QUANT_K) return GK_GRAPH_ERR_SHAPE;
        const uint32_t K = (uint32_t)K64;
        const uint32_t K_pad_exp = (K + 31u) & ~31u;
        const gk_fwht_s8_hdr_t *whdr = (const gk_fwht_s8_hdr_t *)wptr;
        if (whdr->N != Cout || whdr->K != K || whdr->K_pad != K_pad_exp) return GK_GRAPH_ERR_SHAPE;
        if (gk_npu_fwht_s8_packed_bytes(Cout, K) > tw->byte_size) return GK_GRAPH_ERR_BOUNDS;
        const uint32_t K_pad = whdr->K_pad;
        const int apply_fwht = (whdr->flags & 1u) != 0u;
        const float   *w_scale = (const float *)(wptr + 16u);
        const int32_t *w_sum   = (const int32_t *)(wptr + 16u + Cout * 4u);
        const int8_t  *w_q     = (const int8_t *)(wptr + 16u + Cout * 8u);
        const int32_t max_wsum = (int32_t)(128u * K_pad);
        for (uint32_t oc = 0u; oc < Cout; ++oc) {
            if (w_sum[oc] < -max_wsum || w_sum[oc] > max_wsum) return GK_GRAPH_ERR_BOUNDS;
        }

        /* Stream Block-32 FWHT in 128B L1 tiles -> keeps stack <= 4.5 KiB on QuRT! */
        uint8_t patch_u8[GK_MAX_QUANT_K] __attribute__((aligned(128)));
        float blk[32] __attribute__((aligned(128)));

        for (uint32_t n = 0u; n < N; ++n) {
            for (uint32_t oh = 0u; oh < Hout; ++oh) {
                for (uint32_t ow = 0u; ow < Wout; ++ow) {
                    /* Pass 1: find absmax across Block-32 FWHT tiles */
                    float amax = 0.0f;
                    uint32_t bpos = 0u;
                    for (uint32_t ic = 0u; ic < Cin; ++ic) {
                        for (uint32_t kh = 0u; kh < KH; ++kh) {
                            int32_t ih = (int32_t)(oh * sh + kh * dh) - (int32_t)ph;
                            for (uint32_t kw = 0u; kw < KW; ++kw) {
                                int32_t iw = (int32_t)(ow * sw + kw * dw) - (int32_t)pw;
                                float v = 0.0f;
                                if (ih >= 0 && ih < (int32_t)Hin && iw >= 0 && iw < (int32_t)Win) {
                                    uint32_t xidx = ((n * Cin + ic) * Hin + (uint32_t)ih) * Win + (uint32_t)iw;
                                    v = gk_read_elem_f32(xptr, tx->dtype, xidx);
                                }
                                blk[bpos++] = v;
                                if (bpos == 32u) {
                                    if (apply_fwht) gk_fwht32_inplace(blk);
                                    for (uint32_t c = 0u; c < 32u; ++c) {
                                        float a = gk_fabs_f32(blk[c]);
                                        if (a > amax) amax = a;
                                    }
                                    bpos = 0u;
                                }
                            }
                        }
                    }
                    if (bpos > 0u) {
                        for (uint32_t c = bpos; c < 32u; ++c) blk[c] = 0.0f;
                        if (apply_fwht) gk_fwht32_inplace(blk);
                        for (uint32_t c = 0u; c < 32u; ++c) {
                            float a = gk_fabs_f32(blk[c]);
                            if (a > amax) amax = a;
                        }
                    }

                    /* Pass 2: quantize Block-32 FWHT tiles to shifted U8 [1..255] */
                    const float sx = (amax > 0.0f) ? (amax * (1.0f / 127.0f)) : 1.0f;
                    const float inv_sx = (amax > 0.0f) ? (127.0f * gk_rcp_f32(amax)) : 0.0f;
                    uint32_t out_k = 0u;
                    bpos = 0u;
                    for (uint32_t ic = 0u; ic < Cin; ++ic) {
                        for (uint32_t kh = 0u; kh < KH; ++kh) {
                            int32_t ih = (int32_t)(oh * sh + kh * dh) - (int32_t)ph;
                            for (uint32_t kw = 0u; kw < KW; ++kw) {
                                int32_t iw = (int32_t)(ow * sw + kw * dw) - (int32_t)pw;
                                float v = 0.0f;
                                if (ih >= 0 && ih < (int32_t)Hin && iw >= 0 && iw < (int32_t)Win) {
                                    uint32_t xidx = ((n * Cin + ic) * Hin + (uint32_t)ih) * Win + (uint32_t)iw;
                                    v = gk_read_elem_f32(xptr, tx->dtype, xidx);
                                }
                                blk[bpos++] = v;
                                if (bpos == 32u) {
                                    if (apply_fwht) gk_fwht32_inplace(blk);
                                    for (uint32_t c = 0u; c < 32u; ++c) {
                                        int32_t q = gk_round_i32(blk[c] * inv_sx) + 128;
                                        if (q < 1) q = 1;
                                        else if (q > 255) q = 255;
                                        patch_u8[out_k++] = (uint8_t)q;
                                    }
                                    bpos = 0u;
                                }
                            }
                        }
                    }
                    if (bpos > 0u) {
                        for (uint32_t c = bpos; c < 32u; ++c) blk[c] = 0.0f;
                        if (apply_fwht) gk_fwht32_inplace(blk);
                        for (uint32_t c = 0u; c < 32u; ++c) {
                            int32_t q = gk_round_i32(blk[c] * inv_sx) + 128;
                            if (q < 1) q = 1;
                            else if (q > 255) q = 255;
                            patch_u8[out_k++] = (uint8_t)q;
                        }
                    }

                    for (uint32_t oc = 0u; oc < Cout; ++oc) {
                        const int32_t acc = gk_dot_u8_s8(patch_u8, w_q + oc * K_pad, K_pad);
                        float val = sx * w_scale[oc] * (float)(acc - 128 * w_sum[oc]);
                        if (bptr) val += gk_read_elem_f32(bptr, tb->dtype, oc);
                        val = gk_apply_act_f32(val, op->fused_act);
                        uint32_t yidx = ((n * Cout + oc) * Hout + oh) * Wout + ow;
                        gk_write_elem_f32(yptr, ty->dtype, yidx, val);
                    }
                }
            }
        }
        return GK_GRAPH_OK;
    }

    for (uint32_t n = 0u; n < N; ++n) {
        for (uint32_t oc = 0u; oc < Cout; ++oc) {
            const float bias = bptr ? gk_read_elem_f32(bptr, tb->dtype, oc) : 0.0f;
            for (uint32_t oh = 0u; oh < Hout; ++oh) {
                for (uint32_t ow = 0u; ow < Wout; ++ow) {
                    float acc = bias;
                    for (uint32_t ic = 0u; ic < Cin; ++ic) {
                        for (uint32_t kh = 0u; kh < KH; ++kh) {
                            int32_t ih = (int32_t)(oh * sh + kh * dh) - (int32_t)ph;
                            if (ih < 0 || ih >= (int32_t)Hin) continue;
                            for (uint32_t kw = 0u; kw < KW; ++kw) {
                                int32_t iw = (int32_t)(ow * sw + kw * dw) - (int32_t)pw;
                                if (iw < 0 || iw >= (int32_t)Win) continue;
                                uint32_t xidx = ((n * Cin + ic) * Hin + (uint32_t)ih) * Win + (uint32_t)iw;
                                uint32_t widx = ((oc * Cin + ic) * KH + kh) * KW + kw;
                                acc += gk_read_elem_f32(xptr, tx->dtype, xidx) *
                                       gk_read_elem_f32(wptr, tw->dtype, widx);
                            }
                        }
                    }
                    acc = gk_apply_act_f32(acc, op->fused_act);
                    uint32_t yidx = ((n * Cout + oc) * Hout + oh) * Wout + ow;
                    gk_write_elem_f32(yptr, ty->dtype, yidx, acc);
                }
            }
        }
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Op 10: GK_GOP_DWCONV2D_F16 (Depthwise Conv2D NCHW, W [C, 1, KH, KW])
 * ------------------------------------------------------------------------- */
static int32_t op_dwconv2d(const gaokun_npu_op_t *op,
                           const gaokun_npu_tensor_t *tensors,
                           const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs < 2u || op->n_inputs > 3u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *tx = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *tw = &tensors[op->in[1]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    const gaokun_npu_tensor_t *tb = (op->n_inputs == 3u) ? &tensors[op->in[2]] : NULL;
    if (!gk_is_float_dtype(tx->dtype) || !gk_is_float_dtype(tw->dtype) ||
        !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;
    if (tb && !gk_is_float_dtype(tb->dtype)) return GK_GRAPH_ERR_DTYPE;

    const uint32_t N = tx->dims[0], C = tx->dims[1], Hin = tx->dims[2], Win = tx->dims[3];
    const uint32_t KH = tw->dims[2], KW = tw->dims[3];
    const uint32_t sh = op->params[0] ? op->params[0] : 1u;
    const uint32_t sw = op->params[1] ? op->params[1] : 1u;
    const uint32_t ph = op->params[2], pw = op->params[3];
    if (tw->dims[0] != C || tw->dims[1] != 1u || KH == 0u || KW == 0u) return GK_GRAPH_ERR_SHAPE;
    const uint64_t h_pad = (uint64_t)Hin + 2ULL * (uint64_t)ph;
    const uint64_t w_pad = (uint64_t)Win + 2ULL * (uint64_t)pw;
    if (h_pad < (uint64_t)KH || w_pad < (uint64_t)KW ||
        h_pad > 0x3FFFFFFFULL || w_pad > 0x3FFFFFFFULL) return GK_GRAPH_ERR_SHAPE;
    const uint32_t Hout = gk_udiv32((uint32_t)(h_pad - (uint64_t)KH), sh) + 1u;
    const uint32_t Wout = gk_udiv32((uint32_t)(w_pad - (uint64_t)KW), sw) + 1u;
    if (ty->dims[0] != N || ty->dims[1] != C || ty->dims[2] != Hout || ty->dims[3] != Wout)
        return GK_GRAPH_ERR_SHAPE;
    if (tb && tb->dims[0] * tb->dims[1] * tb->dims[2] * tb->dims[3] != C)
        return GK_GRAPH_ERR_SHAPE;

    const uint8_t *xptr = gk_tensor_ptr(tx, ctx);
    const uint8_t *wptr = gk_tensor_ptr(tw, ctx);
    const uint8_t *bptr = tb ? gk_tensor_ptr(tb, ctx) : NULL;
    uint8_t *yptr = gk_tensor_ptr(ty, ctx);

    for (uint32_t n = 0u; n < N; ++n) {
        for (uint32_t c = 0u; c < C; ++c) {
            const float bias = bptr ? gk_read_elem_f32(bptr, tb->dtype, c) : 0.0f;
            for (uint32_t oh = 0u; oh < Hout; ++oh) {
                for (uint32_t ow = 0u; ow < Wout; ++ow) {
                    float acc = bias;
                    for (uint32_t kh = 0u; kh < KH; ++kh) {
                        int32_t ih = (int32_t)(oh * sh + kh) - (int32_t)ph;
                        if (ih < 0 || ih >= (int32_t)Hin) continue;
                        for (uint32_t kw = 0u; kw < KW; ++kw) {
                            int32_t iw = (int32_t)(ow * sw + kw) - (int32_t)pw;
                            if (iw < 0 || iw >= (int32_t)Win) continue;
                            uint32_t xidx = ((n * C + c) * Hin + (uint32_t)ih) * Win + (uint32_t)iw;
                            uint32_t widx = (c * KH + kh) * KW + kw;
                            acc += gk_read_elem_f32(xptr, tx->dtype, xidx) *
                                   gk_read_elem_f32(wptr, tw->dtype, widx);
                        }
                    }
                    acc = gk_apply_act_f32(acc, op->fused_act);
                    uint32_t yidx = ((n * C + c) * Hout + oh) * Wout + ow;
                    gk_write_elem_f32(yptr, ty->dtype, yidx, acc);
                }
            }
        }
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Op 11: GK_GOP_NORM (LayerNorm / RMSNorm along last dim D = dims[3])
 * params[0] = kind (GK_NORM_LAYER / GK_NORM_RMS), params[1] = eps IEEE-754 bits
 * in[0]: X, in[1]: optional gamma [1,1,1,D], in[2]: optional beta [1,1,1,D]
 * ------------------------------------------------------------------------- */
static int32_t op_norm(const gaokun_npu_op_t *op,
                       const gaokun_npu_tensor_t *tensors,
                       const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs < 1u || op->n_inputs > 3u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *tx = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    const gaokun_npu_tensor_t *tg = (op->n_inputs >= 2u) ? &tensors[op->in[1]] : NULL;
    const gaokun_npu_tensor_t *tb = (op->n_inputs >= 3u) ? &tensors[op->in[2]] : NULL;
    if (!gk_is_float_dtype(tx->dtype) || !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;
    for (uint32_t d = 0u; d < 4u; ++d) {
        if (tx->dims[d] != ty->dims[d]) return GK_GRAPH_ERR_SHAPE;
    }
    const uint32_t rows = tx->dims[0] * tx->dims[1] * tx->dims[2];
    const uint32_t D = tx->dims[3];
    if (tg && (!gk_is_float_dtype(tg->dtype) ||
               tg->dims[0] * tg->dims[1] * tg->dims[2] * tg->dims[3] != D))
        return GK_GRAPH_ERR_SHAPE;
    if (tb && (!gk_is_float_dtype(tb->dtype) ||
               tb->dims[0] * tb->dims[1] * tb->dims[2] * tb->dims[3] != D))
        return GK_GRAPH_ERR_SHAPE;

    const uint32_t kind = op->params[0];
    if (kind > GK_NORM_RMS) return GK_GRAPH_ERR_OPCODE;
    const float eps = op->params[1] ? gk_bits_to_f32(op->params[1]) : 1e-5f;
    if (!gk_isfinite_f32(eps) || eps < 0.0f) return GK_GRAPH_ERR_BOUNDS;
    const float inv_d = gk_rcp_f32((float)D);
    const uint8_t *xptr = gk_tensor_ptr(tx, ctx);
    const uint8_t *gptr = tg ? gk_tensor_ptr(tg, ctx) : NULL;
    const uint8_t *bptr = tb ? gk_tensor_ptr(tb, ctx) : NULL;
    uint8_t *yptr = gk_tensor_ptr(ty, ctx);

    for (uint32_t r = 0u; r < rows; ++r) {
        const uint32_t base = r * D;
        float mean = 0.0f;
        if (kind == GK_NORM_LAYER) {
            for (uint32_t i = 0u; i < D; ++i) mean += gk_read_elem_f32(xptr, tx->dtype, base + i);
            mean *= inv_d;
        }
        float sq = 0.0f;
        for (uint32_t i = 0u; i < D; ++i) {
            float v = gk_read_elem_f32(xptr, tx->dtype, base + i) - mean;
            sq += v * v;
        }
        float inv_std = gk_rsqrt_f32(sq * inv_d + eps);
        for (uint32_t i = 0u; i < D; ++i) {
            float v = (gk_read_elem_f32(xptr, tx->dtype, base + i) - mean) * inv_std;
            if (gptr) v *= gk_read_elem_f32(gptr, tg->dtype, i);
            if (bptr) v += gk_read_elem_f32(bptr, tb->dtype, i);
            gk_write_elem_f32(yptr, ty->dtype, base + i, v);
        }
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Op 12: GK_GOP_SOFTMAX (Online Safe-Softmax along last dim D = dims[3])
 * ------------------------------------------------------------------------- */
static int32_t op_softmax(const gaokun_npu_op_t *op,
                          const gaokun_npu_tensor_t *tensors,
                          const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs != 1u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *tx = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    if (!gk_is_float_dtype(tx->dtype) || !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;
    for (uint32_t d = 0u; d < 4u; ++d) {
        if (tx->dims[d] != ty->dims[d]) return GK_GRAPH_ERR_SHAPE;
    }
    const uint32_t rows = tx->dims[0] * tx->dims[1] * tx->dims[2];
    const uint32_t D = tx->dims[3];
    const uint8_t *xptr = gk_tensor_ptr(tx, ctx);
    uint8_t *yptr = gk_tensor_ptr(ty, ctx);

    for (uint32_t r = 0u; r < rows; ++r) {
        const uint32_t base = r * D;
        float mx = gk_read_elem_f32(xptr, tx->dtype, base);
        for (uint32_t i = 1u; i < D; ++i) {
            float v = gk_read_elem_f32(xptr, tx->dtype, base + i);
            if (v > mx) mx = v;
        }
        float sum = 0.0f;
        for (uint32_t i = 0u; i < D; ++i) {
            float e = gk_exp_f32(gk_read_elem_f32(xptr, tx->dtype, base + i) - mx);
            gk_write_elem_f32(yptr, ty->dtype, base + i, e);
            sum += e;
        }
        float inv_s = gk_rcp_f32(sum);
        for (uint32_t i = 0u; i < D; ++i) {
            float v = gk_read_elem_f32(yptr, ty->dtype, base + i) * inv_s;
            gk_write_elem_f32(yptr, ty->dtype, base + i, v);
        }
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Op 13: GK_GOP_UNARY_ACT (params[0] = GaokunActType)
 * ------------------------------------------------------------------------- */
static int32_t op_unary_act(const gaokun_npu_op_t *op,
                            const gaokun_npu_tensor_t *tensors,
                            const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs != 1u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *tx = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    if (!gk_is_float_dtype(tx->dtype) || !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;
    uint64_t n = 0ULL, ny = 0ULL;
    if (!gk_npu_tensor_numel(tx, &n) || !gk_npu_tensor_numel(ty, &ny) || n != ny)
        return GK_GRAPH_ERR_SHAPE;
    const uint32_t act32 = op->params[0] ? op->params[0] : (uint32_t)op->fused_act;
    if (act32 > GK_ACT_HARDSWISH) return GK_GRAPH_ERR_OPCODE;
    const uint16_t act = (uint16_t)act32;
    const uint8_t *xptr = gk_tensor_ptr(tx, ctx);
    uint8_t *yptr = gk_tensor_ptr(ty, ctx);
    for (uint32_t i = 0u; i < (uint32_t)n; ++i) {
        float v = gk_apply_act_f32(gk_read_elem_f32(xptr, tx->dtype, i), act);
        gk_write_elem_f32(yptr, ty->dtype, i, v);
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Op 14: GK_GOP_BINARY_EW (4D broadcast Add/Sub/Mul/Div/Min/Max + HVX fast path)
 * params[0] = GaokunBinaryOp
 * ------------------------------------------------------------------------- */
static int32_t op_binary_ew(const gaokun_npu_op_t *op,
                            const gaokun_npu_tensor_t *tensors,
                            const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs != 2u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *ta = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *tb = &tensors[op->in[1]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    if (!gk_is_float_dtype(ta->dtype) || !gk_is_float_dtype(tb->dtype) ||
        !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;

    int same_shape = 1;
    for (uint32_t d = 0u; d < 4u; ++d) {
        const uint32_t da = ta->dims[d], db = tb->dims[d], dy = ty->dims[d];
        if ((da != dy && da != 1u) || (db != dy && db != 1u)) return GK_GRAPH_ERR_SHAPE;
        if (da != dy || db != dy) same_shape = 0;
    }

    const uint32_t kind = op->params[0];
    const uint8_t *aptr = gk_tensor_ptr(ta, ctx);
    const uint8_t *bptr = gk_tensor_ptr(tb, ctx);
    uint8_t *yptr = gk_tensor_ptr(ty, ctx);

#ifdef __HVX__
    if (same_shape && op->fused_act == GK_ACT_NONE &&
        ta->dtype == GK_DTYPE_FP32 && tb->dtype == GK_DTYPE_FP32 && ty->dtype == GK_DTYPE_FP32 &&
        (kind == GK_BIN_ADD || kind == GK_BIN_MUL)) {
        const uint32_t total = ty->dims[0] * ty->dims[1] * ty->dims[2] * ty->dims[3];
        const float *af = (const float *)aptr;
        const float *bf = (const float *)bptr;
        float *yf = (float *)yptr;
        uint32_t i = 0u;
        gk_hvx_vec_t zero = __builtin_HEXAGON_V6_lvsplatw_128B(0);
        for (; i + 32u <= total; i += 32u) {
            gk_hvx_vec_t va = gk_hvx_load_u(af + i);
            gk_hvx_vec_t vb = gk_hvx_load_u(bf + i);
            gk_hvx_vec_t q = (kind == GK_BIN_MUL)
                ? __builtin_HEXAGON_V6_vmpy_qf32_sf_128B(va, vb)
                : __builtin_HEXAGON_V6_vadd_qf32_mix_128B(
                      __builtin_HEXAGON_V6_vadd_qf32_mix_128B(zero, va), vb);
            gk_hvx_store_u(yf + i, __builtin_HEXAGON_V6_vconv_sf_qf32_128B(q));
        }
        for (; i < total; ++i) yf[i] = (kind == GK_BIN_MUL) ? (af[i] * bf[i]) : (af[i] + bf[i]);
        return GK_GRAPH_OK;
    }
#else
    (void)same_shape;
#endif

    const uint32_t d0 = ty->dims[0], d1 = ty->dims[1], d2 = ty->dims[2], d3 = ty->dims[3];
    for (uint32_t i0 = 0u; i0 < d0; ++i0) {
        const uint32_t a0 = ta->dims[0] == 1u ? 0u : i0;
        const uint32_t b0 = tb->dims[0] == 1u ? 0u : i0;
        for (uint32_t i1 = 0u; i1 < d1; ++i1) {
            const uint32_t a1 = ta->dims[1] == 1u ? 0u : i1;
            const uint32_t b1 = tb->dims[1] == 1u ? 0u : i1;
            for (uint32_t i2 = 0u; i2 < d2; ++i2) {
                const uint32_t a2 = ta->dims[2] == 1u ? 0u : i2;
                const uint32_t b2 = tb->dims[2] == 1u ? 0u : i2;
                for (uint32_t i3 = 0u; i3 < d3; ++i3) {
                    const uint32_t a3 = ta->dims[3] == 1u ? 0u : i3;
                    const uint32_t b3 = tb->dims[3] == 1u ? 0u : i3;
                    const uint32_t ia = ((a0 * ta->dims[1] + a1) * ta->dims[2] + a2) * ta->dims[3] + a3;
                    const uint32_t ib = ((b0 * tb->dims[1] + b1) * tb->dims[2] + b2) * tb->dims[3] + b3;
                    const uint32_t iy = ((i0 * d1 + i1) * d2 + i2) * d3 + i3;
                    const float va = gk_read_elem_f32(aptr, ta->dtype, ia);
                    const float vb = gk_read_elem_f32(bptr, tb->dtype, ib);
                    float r = 0.0f;
                    switch (kind) {
                    case GK_BIN_ADD: r = va + vb; break;
                    case GK_BIN_SUB: r = va - vb; break;
                    case GK_BIN_MUL: r = va * vb; break;
                    case GK_BIN_DIV: r = va * gk_rcp_f32(vb); break;
                    case GK_BIN_MIN: r = va < vb ? va : vb; break;
                    case GK_BIN_MAX: r = va > vb ? va : vb; break;
                    default: return GK_GRAPH_ERR_OPCODE;
                    }
                    r = gk_apply_act_f32(r, op->fused_act);
                    gk_write_elem_f32(yptr, ty->dtype, iy, r);
                }
            }
        }
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Op 16: GK_GOP_POOL2D (MaxPool2D / AvgPool2D / GlobalAvgPool2D, NCHW)
 * params[0..6]: kind, kh, kw, sh, sw, ph, pw
 * ------------------------------------------------------------------------- */
static int32_t op_pool2d(const gaokun_npu_op_t *op,
                         const gaokun_npu_tensor_t *tensors,
                         const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs != 1u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *tx = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    if (!gk_is_float_dtype(tx->dtype) || !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;

    const uint32_t N = tx->dims[0], C = tx->dims[1], Hin = tx->dims[2], Win = tx->dims[3];
    const uint32_t kind = op->params[0];
    if (kind > GK_POOL_GLOBAL_AVG) return GK_GRAPH_ERR_OPCODE;
    const uint8_t *xptr = gk_tensor_ptr(tx, ctx);
    uint8_t *yptr = gk_tensor_ptr(ty, ctx);

    if (kind == GK_POOL_GLOBAL_AVG) {
        if (ty->dims[0] != N || ty->dims[1] != C || ty->dims[2] != 1u || ty->dims[3] != 1u)
            return GK_GRAPH_ERR_SHAPE;
        const float inv = gk_rcp_f32((float)(Hin * Win));
        for (uint32_t n = 0u; n < N; ++n) {
            for (uint32_t c = 0u; c < C; ++c) {
                float sum = 0.0f;
                const uint32_t base = (n * C + c) * Hin * Win;
                for (uint32_t i = 0u; i < Hin * Win; ++i)
                    sum += gk_read_elem_f32(xptr, tx->dtype, base + i);
                gk_write_elem_f32(yptr, ty->dtype, n * C + c, sum * inv);
            }
        }
        return GK_GRAPH_OK;
    }

    const uint32_t kh = op->params[1], kw = op->params[2];
    const uint32_t sh = op->params[3] ? op->params[3] : 1u;
    const uint32_t sw = op->params[4] ? op->params[4] : 1u;
    const uint32_t ph = op->params[5], pw = op->params[6];
    const uint64_t h_pad = (uint64_t)Hin + 2ULL * (uint64_t)ph;
    const uint64_t w_pad = (uint64_t)Win + 2ULL * (uint64_t)pw;
    if (kh == 0u || kw == 0u || h_pad < (uint64_t)kh || w_pad < (uint64_t)kw ||
        h_pad > 0x3FFFFFFFULL || w_pad > 0x3FFFFFFFULL) return GK_GRAPH_ERR_SHAPE;
    const uint32_t Hout = gk_udiv32((uint32_t)(h_pad - (uint64_t)kh), sh) + 1u;
    const uint32_t Wout = gk_udiv32((uint32_t)(w_pad - (uint64_t)kw), sw) + 1u;
    if (ty->dims[0] != N || ty->dims[1] != C || ty->dims[2] != Hout || ty->dims[3] != Wout)
        return GK_GRAPH_ERR_SHAPE;

    for (uint32_t n = 0u; n < N; ++n) {
        for (uint32_t c = 0u; c < C; ++c) {
            for (uint32_t oh = 0u; oh < Hout; ++oh) {
                for (uint32_t ow = 0u; ow < Wout; ++ow) {
                    float acc = (kind == GK_POOL_MAX) ? -3.4028234e38f : 0.0f;
                    uint32_t cnt = 0u;
                    for (uint32_t r = 0u; r < kh; ++r) {
                        int32_t ih = (int32_t)(oh * sh + r) - (int32_t)ph;
                        if (ih < 0 || ih >= (int32_t)Hin) continue;
                        for (uint32_t s = 0u; s < kw; ++s) {
                            int32_t iw = (int32_t)(ow * sw + s) - (int32_t)pw;
                            if (iw < 0 || iw >= (int32_t)Win) continue;
                            uint32_t xidx = ((n * C + c) * Hin + (uint32_t)ih) * Win + (uint32_t)iw;
                            float v = gk_read_elem_f32(xptr, tx->dtype, xidx);
                            if (kind == GK_POOL_MAX) {
                                if (cnt == 0u || v > acc) acc = v;
                            } else {
                                acc += v;
                            }
                            ++cnt;
                        }
                    }
                    if (kind == GK_POOL_AVG && cnt > 0u) acc *= gk_rcp_f32((float)cnt);
                    uint32_t yidx = ((n * C + c) * Hout + oh) * Wout + ow;
                    gk_write_elem_f32(yptr, ty->dtype, yidx, acc);
                }
            }
        }
    }
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Op 20: GK_GOP_RESHAPE_CPY (Copy / FP16<->FP32 convert across EXT <-> VTCM)
 * ------------------------------------------------------------------------- */
static int32_t op_reshape_cpy(const gaokun_npu_op_t *op,
                              const gaokun_npu_tensor_t *tensors,
                              const gaokun_npu_exec_ctx_t *ctx) {
    if (op->n_inputs != 1u) return GK_GRAPH_ERR_BOUNDS;
    const gaokun_npu_tensor_t *tx = &tensors[op->in[0]];
    const gaokun_npu_tensor_t *ty = &tensors[op->out];
    uint64_t nx = 0ULL, ny = 0ULL;
    if (!gk_npu_tensor_numel(tx, &nx) || !gk_npu_tensor_numel(ty, &ny) || nx != ny)
        return GK_GRAPH_ERR_SHAPE;
    const uint8_t *src = gk_tensor_ptr(tx, ctx);
    uint8_t *dst = gk_tensor_ptr(ty, ctx);
    if (tx->dtype == ty->dtype) {
        uint32_t eb = gk_npu_dtype_elem_bytes(tx->dtype);
        if (eb == 0u) return GK_GRAPH_ERR_DTYPE;
        gk_copy_bytes(dst, src, (uint32_t)nx * eb);
        return GK_GRAPH_OK;
    }
    if (!gk_is_float_dtype(tx->dtype) || !gk_is_float_dtype(ty->dtype)) return GK_GRAPH_ERR_DTYPE;
    for (uint32_t i = 0u; i < (uint32_t)nx; ++i) {
        gk_write_elem_f32(dst, ty->dtype, i, gk_read_elem_f32(src, tx->dtype, i));
    }
    return GK_GRAPH_OK;
}

GK_EXPORT uint32_t gk_npu_v68_abi_version(void) {
    return GAOKUN_NPU_GRAPH_VERSION;
}

GK_EXPORT int32_t gk_npu_v68_exec_graph(const uint8_t *plan,
                                        uint32_t plan_bytes,
                                        const gaokun_npu_exec_ctx_t *ctx) {
    int rc = gk_npu_validate_graph(plan, plan_bytes, ctx);
    if (rc != GK_GRAPH_OK) return rc;

    const gaokun_npu_graph_hdr_t *hdr = (const gaokun_npu_graph_hdr_t *)plan;
    const gaokun_npu_tensor_t *tensors =
        (const gaokun_npu_tensor_t *)(plan + sizeof(gaokun_npu_graph_hdr_t));
    const gaokun_npu_op_t *ops =
        (const gaokun_npu_op_t *)(plan + sizeof(gaokun_npu_graph_hdr_t) +
                                  hdr->n_tensors * sizeof(gaokun_npu_tensor_t));

    uint64_t *prof = (hdr->flags & 1u)
        ? (uint64_t *)(ctx->ext_bufs[0].data + hdr->prof_buf_offset)
        : NULL;

    for (uint32_t i = 0u; i < hdr->n_ops; ++i) {
        if (prof) prof[i] = gk_read_pcycles(i);
        const gaokun_npu_op_t *op = &ops[i];
        switch (op->opcode) {
        case GK_GOP_BPR64_IO:       rc = op_bpr64_io(op, tensors, ctx); break;
        case GK_GOP_GEMM_FWHT_W8A8: rc = op_gemm_fwht_w8a8(op, tensors, ctx); break;
        case GK_GOP_GEMM_HVX_F16:   rc = op_gemm_hvx_f16(op, tensors, ctx); break;
        case GK_GOP_CONV2D_HMX:     rc = op_conv2d(op, tensors, ctx, 1); break;
        case GK_GOP_CONV2D_HVX_F16: rc = op_conv2d(op, tensors, ctx, 0); break;
        case GK_GOP_DWCONV2D_F16:   rc = op_dwconv2d(op, tensors, ctx); break;
        case GK_GOP_NORM:           rc = op_norm(op, tensors, ctx); break;
        case GK_GOP_SOFTMAX:        rc = op_softmax(op, tensors, ctx); break;
        case GK_GOP_UNARY_ACT:      rc = op_unary_act(op, tensors, ctx); break;
        case GK_GOP_BINARY_EW:      rc = op_binary_ew(op, tensors, ctx); break;
        case GK_GOP_POOL2D:         rc = op_pool2d(op, tensors, ctx); break;
        case GK_GOP_RESHAPE_CPY:    rc = op_reshape_cpy(op, tensors, ctx); break;
        default:                    return GK_GRAPH_ERR_OPCODE;
        }
        if (rc != GK_GRAPH_OK) return rc;
    }
    if (prof) prof[hdr->n_ops] = gk_read_pcycles(hdr->n_ops);
    return GK_GRAPH_OK;
}

/* -------------------------------------------------------------------------
 * Standard Qualcomm FastRPC Skeleton Interface (SC8280XP fastrpc_shell_unsigned_3)
 *   - Method 0: ECHO (1-in/1-out raw copy OR 2-in/2-out XOR + CRC32 + UPCYCLE)
 *   - Method 1: GET_CAPS (0-in/1-out -> 64 B gk_frpc_caps_t + live UPCYCLE)
 *   - Method 2: EXEC_GRAPH (GKGR bytecode + read-only in_ext + writable out_ext
 *               + built-in atomic-guarded 256 KiB VTCM or caller-provided VTCM)
 * ------------------------------------------------------------------------- */
GK_EXPORT const uint32_t gaokun_htp_v68_skel_invoke_qaic_version = GK_FRPC_QAIC_VERSION;
GK_EXPORT const uint32_t gaokun_htp_v68_skel_handle_invoke_qaic_version = GK_FRPC_QAIC_VERSION;
GK_EXPORT const uint32_t skel_handle_invoke_qaic_version = GK_FRPC_QAIC_VERSION;

/* Built-in 128B-aligned static scratchpad in .bss (0 bytes on disk in ELF).
 * Guarded by atomic busy flag so concurrent FastRPC threads never corrupt each other. */
static uint8_t g_static_vtcm[GK_FRPC_STATIC_VTCM_BYTES] __attribute__((aligned(128)));
static uint32_t g_static_vtcm_busy = 0u;
static uint32_t g_next_handle_seq = 0u;

static inline int gk_buf_overlaps_ptr(const void *a, uint32_t a_sz,
                                      const void *b, uint32_t b_sz) {
    if (!a || !b || a_sz == 0u || b_sz == 0u) return 0;
    return gk_npu_ranges_overlap((uint64_t)(uintptr_t)a, (uint64_t)a_sz,
                                 (uint64_t)(uintptr_t)b, (uint64_t)b_sz);
}

static uint32_t gk_crc32_bytes(const uint8_t *p, uint32_t n) {
    uint32_t crc = 0xFFFFFFFFu;
    for (uint32_t i = 0u; i < n; ++i) {
        crc ^= (uint32_t)p[i];
        for (uint32_t b = 0u; b < 8u; ++b) {
            crc = (crc & 1u) ? ((crc >> 1) ^ 0xEDB88320u) : (crc >> 1);
        }
    }
    return ~crc;
}

static uint32_t gk_supported_op_mask(void) {
    return (1u << GK_GOP_BPR64_IO) |
           (1u << GK_GOP_GEMM_FWHT_W8A8) |
           (1u << GK_GOP_GEMM_HVX_F16) |
           (1u << GK_GOP_CONV2D_HMX) |
           (1u << GK_GOP_CONV2D_HVX_F16) |
           (1u << GK_GOP_DWCONV2D_F16) |
           (1u << GK_GOP_NORM) |
           (1u << GK_GOP_SOFTMAX) |
           (1u << GK_GOP_UNARY_ACT) |
           (1u << GK_GOP_BINARY_EW) |
           (1u << GK_GOP_POOL2D) |
           (1u << GK_GOP_RESHAPE_CPY);
}

static __attribute__((noinline)) int32_t frpc_method_echo(uint32_t inbufs,
                                                          uint32_t outbufs,
                                                          gk_remote_arg_t *pra) {
    if (!((inbufs == 1u && outbufs == 1u) || (inbufs == 2u && outbufs == 2u)))
        return GK_AEE_EBADPARM;

    const void *in_pv = pra[0].buf.pv;
    const size_t in_len_sz = pra[0].buf.nLen;
    void *out_pv = pra[inbufs].buf.pv;
    const size_t out_len_sz = pra[inbufs].buf.nLen;

    if (!in_pv || !out_pv || in_len_sz == 0u || in_len_sz > GK_FRPC_MAX_ECHO_BYTES)
        return GK_AEE_EBADPARM;
    if (out_len_sz < in_len_sz) return GK_AEE_EBUFFERTOOSMALL;
    const uint32_t n = (uint32_t)in_len_sz;
    if (gk_buf_overlaps_ptr(in_pv, n, out_pv, n)) return GK_AEE_EBADPARM;

    if (inbufs == 1u) {
        gk_copy_bytes((uint8_t *)out_pv, (const uint8_t *)in_pv, n);
        return GK_AEE_SUCCESS;
    }

    /* 2-in/2-out: XOR payload with mask + return CRC32 & UPCYCLE stat */
    if (!pra[1].buf.pv || pra[1].buf.nLen != 4u || !pra[3].buf.pv)
        return GK_AEE_EBADPARM;
    if (pra[3].buf.nLen < sizeof(gk_frpc_echo_stat_t)) return GK_AEE_EBUFFERTOOSMALL;
    if (gk_buf_overlaps_ptr(out_pv, n, pra[1].buf.pv, 4u) ||
        gk_buf_overlaps_ptr(out_pv, n, pra[3].buf.pv, (uint32_t)sizeof(gk_frpc_echo_stat_t)) ||
        gk_buf_overlaps_ptr(pra[3].buf.pv, (uint32_t)sizeof(gk_frpc_echo_stat_t), in_pv, n) ||
        gk_buf_overlaps_ptr(pra[3].buf.pv, (uint32_t)sizeof(gk_frpc_echo_stat_t), pra[1].buf.pv, 4u)) {
        return GK_AEE_EBADPARM;
    }

    uint32_t mask32 = 0u;
    gk_copy_bytes((uint8_t *)&mask32, (const uint8_t *)pra[1].buf.pv, 4u);
    const uint8_t mask = (uint8_t)(mask32 & 0xFFu);

    const uint64_t t0 = gk_read_pcycles(0u);
    const uint8_t *src = (const uint8_t *)in_pv;
    uint8_t *dst = (uint8_t *)out_pv;
    for (uint32_t i = 0u; i < n; ++i) dst[i] = (uint8_t)(src[i] ^ mask);
    const uint32_t crc = gk_crc32_bytes(dst, n);
    const uint64_t t1 = gk_read_pcycles(1u);

    gk_frpc_echo_stat_t stat;
    stat.bytes_echoed = n;
    stat.crc32 = crc;
    stat.pcycles = (t1 >= t0) ? (t1 - t0) : 0ULL;
    gk_copy_bytes((uint8_t *)pra[3].buf.pv, (const uint8_t *)&stat, (uint32_t)sizeof(stat));
    return GK_AEE_SUCCESS;
}

static __attribute__((noinline)) int32_t frpc_method_get_caps(uint32_t inbufs,
                                                              uint32_t outbufs,
                                                              gk_remote_arg_t *pra) {
    if (inbufs != 0u || outbufs != 1u) return GK_AEE_EBADPARM;
    if (!pra[0].buf.pv) return GK_AEE_EBADPARM;
    if (pra[0].buf.nLen < sizeof(gk_frpc_caps_t)) return GK_AEE_EBUFFERTOOSMALL;

    gk_frpc_caps_t caps;
    gk_zero_bytes((uint8_t *)&caps, (uint32_t)sizeof(caps));
    caps.magic = GK_FRPC_CAPS_MAGIC;
    caps.abi_version = GAOKUN_NPU_GRAPH_VERSION;
#ifdef __hexagon__
    caps.arch_version = 0x68u;
    caps.hvx_threads = 4u;
#else
    caps.arch_version = 0u;
    caps.hvx_threads = 1u;
#endif
#ifdef __HVX__
    caps.hvx_width_bytes = 128u;
    caps.feature_flags = GK_FRPC_FEAT_HVX_128B | GK_FRPC_FEAT_FWHT_W8A8 |
                         GK_FRPC_FEAT_VQF32 | GK_FRPC_FEAT_UPCYCLE;
#else
    caps.hvx_width_bytes = 0u;
    caps.feature_flags = GK_FRPC_FEAT_FWHT_W8A8;
#endif
    caps.hmx_supported = 1u;
    caps.vtcm_scratch_bytes = GK_FRPC_STATIC_VTCM_BYTES;
    caps.max_quant_k = GK_MAX_QUANT_K;
    caps.max_tensors = GK_NPU_MAX_TENSORS;
    caps.max_ops = GK_NPU_MAX_OPS;
    caps.op_mask = gk_supported_op_mask();
    caps.pcycles_now = gk_read_pcycles(0u);

    gk_copy_bytes((uint8_t *)pra[0].buf.pv, (const uint8_t *)&caps, (uint32_t)sizeof(caps));
    return GK_AEE_SUCCESS;
}

static __attribute__((noinline)) int32_t frpc_method_exec_graph(uint32_t inbufs,
                                                                uint32_t outbufs,
                                                                gk_remote_arg_t *pra) {
    if (inbufs < 2u || outbufs < 1u) return GK_AEE_EBADPARM;
    if (!pra[0].buf.pv || pra[0].buf.nLen != sizeof(gk_frpc_exec_req_t)) return GK_AEE_EBADPARM;
    if (!pra[1].buf.pv || pra[1].buf.nLen < sizeof(gaokun_npu_graph_hdr_t) ||
        pra[1].buf.nLen > GK_FRPC_MAX_PLAN_BYTES)
        return GK_AEE_EBADPARM;
    if (!pra[inbufs].buf.pv) return GK_AEE_EBADPARM;
    if (pra[inbufs].buf.nLen < sizeof(gk_frpc_exec_resp_t)) return GK_AEE_EBUFFERTOOSMALL;

    gk_frpc_exec_req_t req;
    gk_copy_bytes((uint8_t *)&req, (const uint8_t *)pra[0].buf.pv, (uint32_t)sizeof(req));
    if (req.magic != GK_FRPC_REQ_MAGIC || req.abi_version != GAOKUN_NPU_GRAPH_VERSION)
        return GK_AEE_EBADPARM;
    if (req.flags & ~GK_FRPC_EXEC_FLAGS_MASK) return GK_AEE_EBADPARM;

    const uint32_t extra_vtcm = (req.flags & GK_FRPC_EXEC_FLAG_CALLER_VTCM) ? 1u : 0u;
    if (outbufs < 1u + extra_vtcm) return GK_AEE_EBADPARM;
    if (req.n_ext_in != inbufs - 2u || req.n_ext_out != outbufs - 1u - extra_vtcm)
        return GK_AEE_EBADPARM;
    const uint32_t n_ext_total = req.n_ext_in + req.n_ext_out;
    if (n_ext_total > GK_FRPC_MAX_EXT_BUFS) return GK_AEE_EBADPARM;

    const uint8_t *plan = (const uint8_t *)pra[1].buf.pv;
    const uint32_t plan_bytes = (uint32_t)pra[1].buf.nLen;
    uint8_t *resp_pv = (uint8_t *)pra[inbufs].buf.pv;
    const uint32_t resp_bytes = (uint32_t)sizeof(gk_frpc_exec_resp_t);

    if (gk_buf_overlaps_ptr(resp_pv, resp_bytes, pra[0].buf.pv, (uint32_t)sizeof(req)) ||
        gk_buf_overlaps_ptr(resp_pv, resp_bytes, plan, plan_bytes)) {
        return GK_AEE_EBADPARM;
    }

    gaokun_npu_buf_view_t ext_bufs[GK_FRPC_MAX_EXT_BUFS];
    for (uint32_t i = 0u; i < req.n_ext_in; ++i) {
        const size_t sz = pra[2u + i].buf.nLen;
        if (!pra[2u + i].buf.pv || sz == 0u || sz > 0xFFFFFFFFULL) return GK_AEE_EBADPARM;
        ext_bufs[i].data = (uint8_t *)pra[2u + i].buf.pv;
        ext_bufs[i].size = (uint32_t)sz;
        if (gk_buf_overlaps_ptr(resp_pv, resp_bytes, ext_bufs[i].data, ext_bufs[i].size))
            return GK_AEE_EBADPARM;
    }
    for (uint32_t i = 0u; i < req.n_ext_out; ++i) {
        const size_t sz = pra[inbufs + 1u + i].buf.nLen;
        if (!pra[inbufs + 1u + i].buf.pv || sz == 0u || sz > 0xFFFFFFFFULL) return GK_AEE_EBADPARM;
        uint8_t *optr = (uint8_t *)pra[inbufs + 1u + i].buf.pv;
        const uint32_t osz = (uint32_t)sz;
        if (gk_buf_overlaps_ptr(optr, osz, pra[0].buf.pv, (uint32_t)sizeof(req)) ||
            gk_buf_overlaps_ptr(optr, osz, plan, plan_bytes) ||
            gk_buf_overlaps_ptr(optr, osz, resp_pv, resp_bytes)) {
            return GK_AEE_EBADPARM;
        }
        for (uint32_t j = 0u; j < req.n_ext_in; ++j) {
            if (gk_buf_overlaps_ptr(optr, osz, ext_bufs[j].data, ext_bufs[j].size))
                return GK_AEE_EBADPARM;
        }
        ext_bufs[req.n_ext_in + i].data = optr;
        ext_bufs[req.n_ext_in + i].size = osz;
    }

    uint8_t *vtcm_ptr = NULL;
    uint32_t vtcm_sz = 0u;
    int acquired_static_vtcm = 0;

    if (extra_vtcm) {
        const uint32_t vidx = inbufs + 1u + req.n_ext_out;
        const size_t vsz = pra[vidx].buf.nLen;
        if (!pra[vidx].buf.pv || vsz == 0u || vsz > 0xFFFFFFFFULL) return GK_AEE_EBADPARM;
        vtcm_ptr = (uint8_t *)pra[vidx].buf.pv;
        vtcm_sz = (uint32_t)vsz;
        if (gk_buf_overlaps_ptr(vtcm_ptr, vtcm_sz, pra[0].buf.pv, (uint32_t)sizeof(req)) ||
            gk_buf_overlaps_ptr(vtcm_ptr, vtcm_sz, plan, plan_bytes) ||
            gk_buf_overlaps_ptr(vtcm_ptr, vtcm_sz, resp_pv, resp_bytes)) {
            return GK_AEE_EBADPARM;
        }
        for (uint32_t i = 0u; i < n_ext_total; ++i) {
            if (gk_buf_overlaps_ptr(vtcm_ptr, vtcm_sz, ext_bufs[i].data, ext_bufs[i].size))
                return GK_AEE_EBADPARM;
        }
    } else {
        if (__atomic_exchange_n(&g_static_vtcm_busy, 1u, __ATOMIC_ACQUIRE) != 0u)
            return GK_AEE_EBADSTATE;
        acquired_static_vtcm = 1;
        vtcm_ptr = g_static_vtcm;
        vtcm_sz = GK_FRPC_STATIC_VTCM_BYTES;
    }

    gaokun_npu_exec_ctx_t ctx;
    ctx.ext_bufs = n_ext_total ? ext_bufs : NULL;
    ctx.n_ext_bufs = n_ext_total;
    ctx.vtcm = vtcm_ptr;
    ctx.vtcm_size = vtcm_sz;

    gk_frpc_exec_resp_t resp;
    gk_zero_bytes((uint8_t *)&resp, resp_bytes);
    resp.magic = GK_FRPC_RESP_MAGIC;
    resp.abi_version = GAOKUN_NPU_GRAPH_VERSION;

    int32_t rc = gk_npu_validate_graph(plan, plan_bytes, &ctx);
    if (rc == GK_GRAPH_OK) {
        const gaokun_npu_graph_hdr_t *hdr = (const gaokun_npu_graph_hdr_t *)plan;
        const gaokun_npu_tensor_t *tensors =
            (const gaokun_npu_tensor_t *)(plan + sizeof(gaokun_npu_graph_hdr_t));
        const gaokun_npu_op_t *ops =
            (const gaokun_npu_op_t *)(plan + sizeof(gaokun_npu_graph_hdr_t) +
                                      hdr->n_tensors * sizeof(gaokun_npu_tensor_t));

        /* Enforce read-only FastRPC inbufs: no op may write to ext_idx < n_ext_in. */
        if ((hdr->flags & 1u) && req.n_ext_in > 0u &&
            !(req.flags & GK_FRPC_EXEC_FLAG_ALLOW_INBUF0_PROF)) {
            rc = GK_GRAPH_ERR_BOUNDS;
        }
        for (uint32_t i = 0u; rc == GK_GRAPH_OK && i < hdr->n_ops; ++i) {
            const gaokun_npu_tensor_t *tout = &tensors[ops[i].out];
            if (tout->loc == GK_TLOC_EXT_BUF && tout->ext_idx < req.n_ext_in) {
                rc = GK_GRAPH_ERR_BOUNDS;
            }
        }
        if (rc == GK_GRAPH_OK) {
            const uint64_t t0 = gk_read_pcycles(0u);
            rc = gk_npu_v68_exec_graph(plan, plan_bytes, &ctx);
            const uint64_t t1 = gk_read_pcycles(hdr->n_ops);
            if (rc == GK_GRAPH_OK) {
                resp.ops_executed = hdr->n_ops;
                resp.vtcm_used = hdr->vtcm_arena_bytes;
                resp.total_pcycles = (t1 >= t0) ? (t1 - t0) : 0ULL;
            }
        }
    }

    if (acquired_static_vtcm) {
        __atomic_store_n(&g_static_vtcm_busy, 0u, __ATOMIC_RELEASE);
    }

    resp.graph_rc = rc;
    gk_copy_bytes(resp_pv, (const uint8_t *)&resp, resp_bytes);
    return (rc == GK_GRAPH_OK) ? GK_AEE_SUCCESS : GK_AEE_EBADPARM;
}

static __attribute__((noinline)) int32_t frpc_handle64_open(gk_remote_arg_t *pra) {
    if (!pra) return GK_AEE_EBADPARM;
    const uint32_t seq = __atomic_add_fetch(&g_next_handle_seq, 1u, __ATOMIC_RELAXED);
    const uint64_t h = GK_FRPC_HANDLE64_PREFIX | (uint64_t)(seq ? seq : 1u);
    /* Write the 8-byte non-zero handle directly into pra[2] (out=0, oout=1).
     * Copy byte-wise to match libloadalgo_skel.so and avoid any misaligned memd. */
    gk_zero_bytes((uint8_t *)&pra[2], (uint32_t)sizeof(pra[2]));
    gk_copy_bytes((uint8_t *)&pra[2], (const uint8_t *)&h, (uint32_t)sizeof(h));
    return GK_AEE_SUCCESS;
}

static __attribute__((noinline)) int32_t frpc_handle64_close(const gk_remote_arg_t *pra) {
    if (!pra) return GK_AEE_EBADPARM;
    /* mod_table_close passes arg0 (handle) == 0ULL and places the saved 64-bit
     * handle in pra[0] (in=0, out=0, oin=1, oout=0). */
    uint64_t h_in = 0ULL;
    gk_copy_bytes((uint8_t *)&h_in, (const uint8_t *)&pra[0], (uint32_t)sizeof(h_in));
    if (h_in == 0ULL) return GK_AEE_EBADPARM;
    return GK_AEE_SUCCESS;
}

GK_EXPORT int32_t gaokun_htp_v68_skel_handle_invoke(uint64_t handle, uint32_t sc,
                                                    gk_remote_arg_t *pra) {
    /* Qualcomm fastrpc_shell_unsigned_3 _modver=1.0 remote_handle64 lifecycle calls
     * are strictly disjoint from user methods (oin=0, oout=0). */
    if (sc == GK_FRPC_SC_HANDLE64_OPEN)  return frpc_handle64_open(pra);
    if (sc == GK_FRPC_SC_HANDLE64_CLOSE) return frpc_handle64_close(pra);

    if (GK_SC_INHANDLES(sc) != 0u || GK_SC_OUTHANDLES(sc) != 0u) return GK_AEE_EBADPARM;
    if (handle == 0ULL) return GK_AEE_EBADPARM;
    const uint32_t method = GK_SC_METHOD(sc);
    const uint32_t inbufs = GK_SC_INBUFS(sc);
    const uint32_t outbufs = GK_SC_OUTBUFS(sc);
    if ((inbufs + outbufs) > 0u && !pra) return GK_AEE_EBADPARM;

    switch (method) {
    case GK_FRPC_METHOD_ECHO:       return frpc_method_echo(inbufs, outbufs, pra);
    case GK_FRPC_METHOD_GET_CAPS:   return frpc_method_get_caps(inbufs, outbufs, pra);
    case GK_FRPC_METHOD_EXEC_GRAPH: return frpc_method_exec_graph(inbufs, outbufs, pra);
    default:                        return GK_AEE_EUNSUPPORTED;
    }
}

#ifdef __hexagon__
GK_EXPORT int32_t gaokun_htp_v68_skel_invoke(uint64_t handle, uint32_t sc,
                                             gk_remote_arg_t *pra) {
    return gaokun_htp_v68_skel_handle_invoke(handle, sc, pra);
}

GK_EXPORT int32_t skel_handle_invoke(uint64_t handle, uint32_t sc,
                                     gk_remote_arg_t *pra) {
    return gaokun_htp_v68_skel_handle_invoke(handle, sc, pra);
}
#else
GK_EXPORT int32_t gaokun_htp_v68_skel_invoke(uint32_t sc, gk_remote_arg_t *pra) {
    return gaokun_htp_v68_skel_handle_invoke(GK_FRPC_HANDLE64_MAGIC, sc, pra);
}

GK_EXPORT int32_t skel_handle_invoke(uint32_t sc, gk_remote_arg_t *pra) {
    return gaokun_htp_v68_skel_handle_invoke(GK_FRPC_HANDLE64_MAGIC, sc, pra);
}
#endif
