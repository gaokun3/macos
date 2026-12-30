/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11/C++17 math, FP16 codec, Block-32 Walsh-Hadamard
 * Transform (FWHT) + dynamic W8A8 (U8 x S8 -> S32) kernels with Hexagon v68
 * HVX-128B (Vqf32 & vrmpybusv) acceleration, and 3-Pass DualProbe gate. */
#ifndef GAOKUN_NPU_FWHT_W8A8_H
#define GAOKUN_NPU_FWHT_W8A8_H

#include <stddef.h>
#include <stdint.h>
#include "gaokun_npu_graph.h"

#ifdef __cplusplus
extern "C" {
#endif

#ifdef __HVX__
typedef int gk_hvx_vec_t __attribute__((__vector_size__(128))) __attribute__((aligned(128)));
typedef int gk_hvx_vec_u_t __attribute__((__vector_size__(128))) __attribute__((aligned(1)));

static inline gk_hvx_vec_t gk_hvx_load_u(const void *p) {
    return *(const gk_hvx_vec_u_t *)p;
}
static inline void gk_hvx_store_u(void *p, gk_hvx_vec_t v) {
    *(gk_hvx_vec_u_t *)p = v;
}
#endif

/* -------------------------------------------------------------------------
 * 1. Zero-libm / Zero-libc Freestanding IEEE-754 Scalar & FP16 Helpers
 *    (Guarantees 0 undefined symbols on Hexagon -nostdlib --no-undefined.)
 * ------------------------------------------------------------------------- */
static inline uint32_t gk_f32_to_bits(float f) {
    union { float f; uint32_t u; } v;
    v.f = f;
    return v.u;
}

static inline float gk_bits_to_f32(uint32_t u) {
    union { float f; uint32_t u; } v;
    v.u = u;
    return v.f;
}

static inline int gk_isfinite_f32(float f) {
    return (gk_f32_to_bits(f) & 0x7F800000u) != 0x7F800000u;
}

static inline float gk_fabs_f32(float f) {
    return gk_bits_to_f32(gk_f32_to_bits(f) & 0x7FFFFFFFu);
}

static inline void gk_zero_bytes(uint8_t *dst, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) dst[i] = 0u;
}

static inline void gk_copy_bytes(uint8_t *dst, const uint8_t *src, uint32_t n) {
    for (uint32_t i = 0u; i < n; ++i) dst[i] = src[i];
}

/* IEEE-754 binary16 -> binary32 */
static inline float gk_f16_to_f32(uint16_t h) {
    uint32_t sign = (uint32_t)(h & 0x8000u) << 16;
    uint32_t exp  = (h >> 10) & 0x1Fu;
    uint32_t mant = h & 0x03FFu;
    uint32_t bits = 0u;
    if (exp == 0u) {
        if (mant == 0u) {
            bits = sign;
        } else {
            int32_t e = 113;
            while ((mant & 0x0400u) == 0u) {
                mant <<= 1;
                --e;
            }
            mant &= 0x03FFu;
            bits = sign | ((uint32_t)e << 23) | (mant << 13);
        }
    } else if (exp == 31u) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 112u) << 23) | (mant << 13);
    }
    return gk_bits_to_f32(bits);
}

/* IEEE-754 binary32 -> binary16 (round-to-nearest-even) */
static inline uint16_t gk_f32_to_f16(float f) {
    uint32_t u = gk_f32_to_bits(f);
    uint32_t sign = (u >> 16) & 0x8000u;
    int32_t  exp  = (int32_t)((u >> 23) & 0xFFu) - 127 + 15;
    uint32_t mant = u & 0x007FFFFFu;
    if (exp <= 0) {
        if (exp < -10) return (uint16_t)sign;
        mant = (mant | 0x00800000u) >> (uint32_t)(1 - exp);
        if ((mant & 0x00001000u) && ((mant & 0x00002FFFu) != 0u)) mant += 0x00002000u;
        return (uint16_t)(sign | (mant >> 13));
    } else if (exp == 0xFF - 127 + 15) {
        if (mant == 0u) return (uint16_t)(sign | 0x7C00u);
        return (uint16_t)(sign | 0x7C00u | (mant >> 13) | 1u);
    } else if (exp >= 31) {
        return (uint16_t)(sign | 0x7C00u);
    }
    uint32_t rounded = mant + 0x00000FFFu + ((mant >> 13) & 1u);
    if (rounded & 0x00800000u) {
        rounded = 0u;
        ++exp;
        if (exp >= 31) return (uint16_t)(sign | 0x7C00u);
    }
    return (uint16_t)(sign | ((uint32_t)exp << 10) | (rounded >> 13));
}

/* Full-precision IEEE-754 reciprocal 1/x via exponent-normalized Newton-Raphson
 * (zero __hexagon_divsf3; exact across normals, subnormals, FLT_MAX, +-Inf, NaN). */
static inline float gk_rcp_f32(float x) {
    uint32_t u = gk_f32_to_bits(x);
    uint32_t sign = u & 0x80000000u;
    uint32_t au = u & 0x7FFFFFFFu;
    if (au == 0u) return 0.0f;
    if (au >= 0x7F800000u) return (au > 0x7F800000u) ? x : gk_bits_to_f32(sign);

    int32_t e = 0;
    uint32_t nu = au;
    if (au < 0x00800000u) {
        /* Normalize binary32 subnormal by multiplying by 2^24 (exact). */
        nu = gk_f32_to_bits(gk_bits_to_f32(au) * 16777216.0f);
        e = (int32_t)((nu >> 23) & 0xFFu) - 127 - 24;
    } else {
        e = (int32_t)((au >> 23) & 0xFFu) - 127;
    }
    /* m in [1.0, 2.0) -> 4 NR iterations give 1/m in (0.5, 1.0] to full 24-bit precision. */
    float m = gk_bits_to_f32((nu & 0x007FFFFFu) | 0x3F800000u);
    float y = 1.5f - 0.5f * m;
    y = y * (2.0f - m * y);
    y = y * (2.0f - m * y);
    y = y * (2.0f - m * y);
    y = y * (2.0f - m * y);

    uint32_t yu = gk_f32_to_bits(y);
    int32_t res_e = ((int32_t)((yu >> 23) & 0xFFu) - 127) - e;
    uint32_t y_mant = yu & 0x007FFFFFu;
    if (res_e > 127) return gk_bits_to_f32(sign | 0x7F800000u); /* signed +-Inf */
    if (res_e >= -126) {
        return gk_bits_to_f32(sign | ((uint32_t)(res_e + 127) << 23) | y_mant);
    }
    if (res_e >= -149) {
        /* Exact subnormal result (e.g., 1 / 2.5e38f = 4.0e-39f). */
        uint32_t shift = (uint32_t)(-126 - res_e);
        uint32_t full = 0x00800000u | y_mant;
        uint32_t sub = (full + (1u << (shift - 1u))) >> shift;
        return gk_bits_to_f32(sign | sub);
    }
    return gk_bits_to_f32(sign); /* signed +-0.0f on underflow */
}

static inline float gk_rsqrt_f32(float x) {
    if (!gk_isfinite_f32(x) || x <= 0.0f) return 0.0f;
    float post = 1.0f;
    if (gk_f32_to_bits(x) < 0x00800000u) {
        x *= 16777216.0f; /* 2^24 -> normal */
        post = 4096.0f;   /* sqrt(2^24) = 2^12 */
    }
    float half = 0.5f * x;
    float y = gk_bits_to_f32(0x5F3759DFu - (gk_f32_to_bits(x) >> 1));
    y = y * (1.5f - (half * y) * y);
    y = y * (1.5f - (half * y) * y);
    y = y * (1.5f - (half * y) * y);
    return y * post;
}

static inline float gk_sqrt_f32(float x) {
    if (!gk_isfinite_f32(x) || x <= 0.0f) return 0.0f;
    return x * gk_rsqrt_f32(x);
}

/* Accurate freestanding exp(x) via range reduction x = k*ln(2) + r, |r| <= ln(2)/2
 * and degree-6 minimax polynomial (~2e-7 relative error across [-87, +88]). */
static inline float gk_exp_f32(float x) {
    if (!gk_isfinite_f32(x)) return (gk_f32_to_bits(x) == 0xFF800000u) ? 0.0f : x;
    if (x < -87.3f) return 0.0f;
    if (x > 88.3f) return 3.4028234e38f;
    const float inv_ln2 = 1.4426950408889634f;
    const float ln2_hi  = 0.6931457519531250f;
    const float ln2_lo  = 1.4286067653301870e-6f;
    float kf = x * inv_ln2;
    int32_t k = (int32_t)(kf >= 0.0f ? (kf + 0.5f) : (kf - 0.5f));
    float r = (x - (float)k * ln2_hi) - (float)k * ln2_lo;
    /* Horner polynomial for exp(r) */
    float p = 1.0f + r * (1.0f + r * (0.5f + r * (0.16666667f +
              r * (0.041666668f + r * (0.008333334f + r * 0.001388889f)))));
    /* Multiply by 2^k via IEEE-754 exponent adjustment */
    int32_t e = k + 127;
    if (e <= 0) return 0.0f;
    if (e >= 255) return 3.4028234e38f;
    float scale = gk_bits_to_f32((uint32_t)e << 23);
    return p * scale;
}

static inline float gk_tanh_f32(float x) {
    if (x > 10.0f) return 1.0f;
    if (x < -10.0f) return -1.0f;
    float e2 = gk_exp_f32(2.0f * x);
    return (e2 - 1.0f) * gk_rcp_f32(e2 + 1.0f);
}

static inline float gk_apply_act_f32(float x, uint16_t act) {
    switch (act) {
    case GK_ACT_RELU:
        return x > 0.0f ? x : 0.0f;
    case GK_ACT_RELU6:
        return x < 0.0f ? 0.0f : (x > 6.0f ? 6.0f : x);
    case GK_ACT_SIGMOID:
        return gk_rcp_f32(1.0f + gk_exp_f32(-x));
    case GK_ACT_SILU:
        return x * gk_rcp_f32(1.0f + gk_exp_f32(-x));
    case GK_ACT_GELU: {
        /* 0.5 * x * (1 + tanh(sqrt(2/pi) * (x + 0.044715 * x^3))) */
        float c = 0.7978845608f * (x + 0.044715f * x * x * x);
        return 0.5f * x * (1.0f + gk_tanh_f32(c));
    }
    case GK_ACT_TANH:
        return gk_tanh_f32(x);
    case GK_ACT_HARDSWISH: {
        float t = x + 3.0f;
        if (t < 0.0f) t = 0.0f;
        else if (t > 6.0f) t = 6.0f;
        return x * t * (1.0f / 6.0f);
    }
    default:
        return x;
    }
}

static inline int32_t gk_round_i32(float x) {
    if (!gk_isfinite_f32(x)) return 0;
    if (x >= 2147483520.0f) return 2147483647;
    if (x <= -2147483648.0f) return (-2147483647 - 1);
    return (int32_t)(x >= 0.0f ? (x + 0.5f) : (x - 0.5f));
}

/* -------------------------------------------------------------------------
 * 2. Block-32 Orthonormal Walsh-Hadamard Transform (FWHT) & W8A8 (U8 x S8)
 *    H_tilde_32 = (1 / sqrt(32)) * H_32; H_tilde_32^T = H_tilde_32; H^2 = I.
 * ------------------------------------------------------------------------- */
static inline void gk_fwht32_inplace(float v[32]) {
    for (uint32_t len = 1u; len < 32u; len <<= 1) {
        uint32_t step = len << 1;
        for (uint32_t i = 0u; i < 32u; i += step) {
            for (uint32_t j = 0u; j < len; ++j) {
                float a = v[i + j];
                float b = v[i + j + len];
                v[i + j]       = a + b;
                v[i + j + len] = a - b;
            }
        }
    }
    const float inv_sqrt32 = 0.17677669529663688f; /* 1 / sqrt(32) */
#ifdef __HVX__
    gk_hvx_vec_t vv = gk_hvx_load_u(v);
    gk_hvx_vec_t vs = __builtin_HEXAGON_V6_lvsplatw_128B((int32_t)gk_f32_to_bits(inv_sqrt32));
    gk_hvx_vec_t q  = __builtin_HEXAGON_V6_vmpy_qf32_sf_128B(vv, vs);
    gk_hvx_store_u(v, __builtin_HEXAGON_V6_vconv_sf_qf32_128B(q));
#else
    for (uint32_t i = 0u; i < 32u; ++i) v[i] *= inv_sqrt32;
#endif
}

/* Packed binary layout header for GK_DTYPE_HMX_V68_S8_CROUTON */
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t N;
    uint32_t K;
    uint32_t K_pad;
    uint32_t flags; /* bit 0 = Block-32 FWHT rotated */
} gk_fwht_s8_hdr_t;

/* Pack FP32 weight matrix W[N, K] into GK_DTYPE_HMX_V68_S8_CROUTON buffer:
 *   [16B hdr] [float scale_w[N]] [int32 row_sum[N]] [int8 W_q[N * K_pad]]
 * If `apply_fwht != 0`, applies orthonormal Block-32 FWHT along K before
 * per-output-channel symmetric int8 quantization [-127, 127]. */
static inline int gk_pack_fwht_s8_weights(const float *W, uint32_t N, uint32_t K,
                                          int apply_fwht,
                                          uint8_t *dst, uint32_t dst_bytes) {
    if (!W || !dst || N == 0u || K == 0u) return 0;
    uint32_t need = gk_npu_fwht_s8_packed_bytes(N, K);
    if (need == 0u || dst_bytes < need) return 0;
    uint32_t K_pad = (K + 31u) & ~31u;

    gk_fwht_s8_hdr_t *hdr = (gk_fwht_s8_hdr_t *)dst;
    hdr->N = N;
    hdr->K = K;
    hdr->K_pad = K_pad;
    hdr->flags = apply_fwht ? 1u : 0u;

    float   *scales  = (float *)(dst + 16u);
    int32_t *row_sum = (int32_t *)(dst + 16u + N * 4u);
    int8_t  *wq      = (int8_t *)(dst + 16u + N * 8u);

    float blk[32];
    for (uint32_t j = 0u; j < N; ++j) {
        const float *wrow = W + j * K;
        /* Pass 1: find absmax after Block-32 FWHT */
        float amax = 0.0f;
        for (uint32_t k0 = 0u; k0 < K_pad; k0 += 32u) {
            for (uint32_t c = 0u; c < 32u; ++c) {
                blk[c] = (k0 + c < K) ? wrow[k0 + c] : 0.0f;
            }
            if (apply_fwht) gk_fwht32_inplace(blk);
            for (uint32_t c = 0u; c < 32u; ++c) {
                float a = gk_fabs_f32(blk[c]);
                if (a > amax) amax = a;
            }
        }
        float scale = (amax > 0.0f) ? (amax * (1.0f / 127.0f)) : 1.0f;
        float inv_scale = (amax > 0.0f) ? (127.0f * gk_rcp_f32(amax)) : 0.0f;
        scales[j] = scale;

        /* Pass 2: quantize to S8 [-127, 127] and accumulate exact row_sum */
        int32_t sum = 0;
        int8_t *qrow = wq + j * K_pad;
        for (uint32_t k0 = 0u; k0 < K_pad; k0 += 32u) {
            for (uint32_t c = 0u; c < 32u; ++c) {
                blk[c] = (k0 + c < K) ? wrow[k0 + c] : 0.0f;
            }
            if (apply_fwht) gk_fwht32_inplace(blk);
            for (uint32_t c = 0u; c < 32u; ++c) {
                int32_t q = gk_round_i32(blk[c] * inv_scale);
                if (q < -127) q = -127;
                else if (q > 127) q = 127;
                qrow[k0 + c] = (int8_t)q;
                sum += q;
            }
        }
        row_sum[j] = sum;
    }
    return 1;
}

/* Online Block-32 FWHT + dynamic U8 quantization (shifted by +128 for v68 HMX U8xS8). */
static inline float gk_quant_fwht_u8_row(const float *x, uint32_t K, uint32_t K_pad,
                                         int apply_fwht, uint8_t *out_u8) {
    float blk[32];
    float amax = 0.0f;
    for (uint32_t k0 = 0u; k0 < K_pad; k0 += 32u) {
        for (uint32_t c = 0u; c < 32u; ++c) {
            blk[c] = (k0 + c < K) ? x[k0 + c] : 0.0f;
        }
        if (apply_fwht) gk_fwht32_inplace(blk);
        for (uint32_t c = 0u; c < 32u; ++c) {
            float a = gk_fabs_f32(blk[c]);
            if (a > amax) amax = a;
        }
    }
    float scale = (amax > 0.0f) ? (amax * (1.0f / 127.0f)) : 1.0f;
    float inv_scale = (amax > 0.0f) ? (127.0f * gk_rcp_f32(amax)) : 0.0f;
    for (uint32_t k0 = 0u; k0 < K_pad; k0 += 32u) {
        for (uint32_t c = 0u; c < 32u; ++c) {
            blk[c] = (k0 + c < K) ? x[k0 + c] : 0.0f;
        }
        if (apply_fwht) gk_fwht32_inplace(blk);
        for (uint32_t c = 0u; c < 32u; ++c) {
            int32_t q = gk_round_i32(blk[c] * inv_scale) + 128;
            if (q < 1) q = 1;       /* symmetric [-127, 127] + 128 -> [1, 255] */
            else if (q > 255) q = 255;
            out_u8[k0 + c] = (uint8_t)q;
        }
    }
    return scale;
}

/* Exact U8 x S8 -> S32 dot product using Hexagon v68 HVX vrmpybusv_acc_128B */
static inline int32_t gk_dot_u8_s8(const uint8_t *a, const int8_t *b, uint32_t n) {
    int32_t total = 0;
    uint32_t i = 0u;
#ifdef __HVX__
    if (n >= 128u) {
        gk_hvx_vec_t acc = __builtin_HEXAGON_V6_lvsplatw_128B(0);
        for (; i + 128u <= n; i += 128u) {
            acc = __builtin_HEXAGON_V6_vrmpybusv_acc_128B(
                acc, gk_hvx_load_u(a + i), gk_hvx_load_u(b + i));
        }
        int32_t lanes[32] __attribute__((aligned(128)));
        *(gk_hvx_vec_t *)lanes = acc;
        for (uint32_t k = 0u; k < 32u; ++k) total += lanes[k];
    }
#endif
    for (; i < n; ++i) total += (int32_t)a[i] * (int32_t)b[i];
    return total;
}

/* HVX Vqf32-accelerated FP32 vector dot product */
static inline float gk_dot_f32(const float *a, const float *b, uint32_t n) {
    float total = 0.0f;
    uint32_t i = 0u;
#ifdef __HVX__
    if (n >= 32u) {
        gk_hvx_vec_t acc = __builtin_HEXAGON_V6_lvsplatw_128B(0);
        for (; i + 32u <= n; i += 32u) {
            gk_hvx_vec_t p = __builtin_HEXAGON_V6_vmpy_qf32_sf_128B(
                gk_hvx_load_u(a + i), gk_hvx_load_u(b + i));
            acc = __builtin_HEXAGON_V6_vadd_qf32_128B(acc, p);
        }
        float lanes[32] __attribute__((aligned(128)));
        *(gk_hvx_vec_t *)lanes = __builtin_HEXAGON_V6_vconv_sf_qf32_128B(acc);
        for (uint32_t k = 0u; k < 32u; ++k) total += lanes[k];
    }
#endif
    for (; i < n; ++i) total += a[i] * b[i];
    return total;
}

/* -------------------------------------------------------------------------
 * 3. 3-Pass DualProbe Numerical Precision Gate (npu/03 §5)
 * ------------------------------------------------------------------------- */
enum GaokunDualProbeState {
    GK_PROBE_HMX              = 0u, /* Probing Tier-HMX FWHT+W8A8 (cos>=0.995, rel_l2<=0.06) */
    GK_PROBE_HVX_F16          = 1u, /* Fallback probing Tier-HVX Vqf32 (cos>=0.999, rel_l2<=0.015) */
    GK_PROBE_PROMOTED_NPU     = 2u, /* 3/3 non-zero passes met -> direct NPU fast path */
    GK_PROBE_DEMOTED_FALLBACK = 3u, /* Persistent mismatch or DSP error -> CPU/GPU fallback */
};

typedef struct {
    uint32_t state;
    uint32_t active_tier; /* GK_PROBE_HMX or GK_PROBE_HVX_F16 */
    uint32_t pass_streak;
    uint32_t total_checks;
    uint32_t demotions;
    float    last_cos;
    float    last_rel_l2;
    float    last_max_abs;
} gk_dual_probe_t;

static inline void gk_dual_probe_init(gk_dual_probe_t *p) {
    p->state = GK_PROBE_HMX;
    p->active_tier = GK_PROBE_HMX;
    p->pass_streak = 0u;
    p->total_checks = 0u;
    p->demotions = 0u;
    p->last_cos = 0.0f;
    p->last_rel_l2 = 0.0f;
    p->last_max_abs = 0.0f;
}

/* Compute cosine similarity, relative L2 error, and max abs error.
 * Returns: 1 = non-zero valid comparison, 0 = trivial all-zero ref (skip streak),
 * -1 = NaN/Inf encountered (immediate fail). */
static inline int gk_dual_probe_metrics(const float *ref, const float *cand, uint32_t n,
                                        float *cos_out, float *rel_l2_out, float *max_abs_out) {
    if (!ref || !cand || n == 0u) return -1;
    float dot = 0.0f, ref_sq = 0.0f, cand_sq = 0.0f, diff_sq = 0.0f, max_abs = 0.0f;
    for (uint32_t i = 0u; i < n; ++i) {
        float r = ref[i], c = cand[i];
        if (!gk_isfinite_f32(r) || !gk_isfinite_f32(c)) return -1;
        float d = gk_fabs_f32(r - c);
        if (d > max_abs) max_abs = d;
        dot     += r * c;
        ref_sq  += r * r;
        cand_sq += c * c;
        diff_sq += (r - c) * (r - c);
    }
    if (max_abs_out) *max_abs_out = max_abs;
    if (ref_sq <= 1e-12f) {
        if (cos_out) *cos_out = (cand_sq <= 1e-12f) ? 1.0f : 0.0f;
        if (rel_l2_out) *rel_l2_out = gk_sqrt_f32(diff_sq);
        return (cand_sq <= 1e-12f) ? 0 : -1; /* non-zero garbage on zero ref fails! */
    }
    float ref_n  = gk_sqrt_f32(ref_sq);
    float cand_n = gk_sqrt_f32(cand_sq);
    float cos_v  = (cand_n > 1e-12f) ? (dot * gk_rcp_f32(ref_n * cand_n)) : 0.0f;
    float rel_l2 = gk_sqrt_f32(diff_sq) * gk_rcp_f32(ref_n);
    if (cos_out) *cos_out = cos_v;
    if (rel_l2_out) *rel_l2_out = rel_l2;
    return 1;
}

static inline uint32_t gk_dual_probe_observe(gk_dual_probe_t *p,
                                             const float *ref,
                                             const float *cand,
                                             uint32_t n,
                                             int dsp_ok) {
    if (!p) return GK_PROBE_DEMOTED_FALLBACK;
    if (p->state == GK_PROBE_PROMOTED_NPU || p->state == GK_PROBE_DEMOTED_FALLBACK) {
        if (!dsp_ok && p->state == GK_PROBE_PROMOTED_NPU) {
            p->state = GK_PROBE_DEMOTED_FALLBACK;
            ++p->demotions;
        }
        return p->state;
    }
    ++p->total_checks;
    if (!dsp_ok) {
        p->pass_streak = 0u;
        ++p->demotions;
        if (p->state == GK_PROBE_HMX) {
            p->state = GK_PROBE_HVX_F16;
            p->active_tier = GK_PROBE_HVX_F16;
        } else {
            p->state = GK_PROBE_DEMOTED_FALLBACK;
        }
        return p->state;
    }
    float cos_v = 0.0f, rel_l2 = 0.0f, max_abs = 0.0f;
    int m = gk_dual_probe_metrics(ref, cand, n, &cos_v, &rel_l2, &max_abs);
    p->last_cos = cos_v;
    p->last_rel_l2 = rel_l2;
    p->last_max_abs = max_abs;
    if (m == 0) return p->state; /* Trivial all-zero input: do not count toward 3 passes */

    const float min_cos = (p->state == GK_PROBE_HMX) ? 0.995f : 0.999f;
    const float max_l2  = (p->state == GK_PROBE_HMX) ? 0.06f  : 0.015f;
    if (m > 0 && cos_v >= min_cos && rel_l2 <= max_l2) {
        if (++p->pass_streak >= 3u) p->state = GK_PROBE_PROMOTED_NPU;
    } else {
        p->pass_streak = 0u;
        ++p->demotions;
        if (p->state == GK_PROBE_HMX) {
            p->state = GK_PROBE_HVX_F16;
            p->active_tier = GK_PROBE_HVX_F16;
        } else {
            p->state = GK_PROBE_DEMOTED_FALLBACK;
        }
    }
    return p->state;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GAOKUN_NPU_FWHT_W8A8_H */
