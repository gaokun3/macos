/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared Host <-> Hexagon v68 Graph Bytecode ABI ("GKGR") & Validator.
 * Pure freestanding C11/C++17 — zero libc/libm dependencies. */
#ifndef GAOKUN_NPU_GRAPH_H
#define GAOKUN_NPU_GRAPH_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define GK_NPU_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
extern "C" {
#else
#define GK_NPU_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define GAOKUN_NPU_GRAPH_MAGIC       0x474B4752u /* "GKGR" */
#define GAOKUN_NPU_GRAPH_VERSION     0x00010000u
#define GK_NPU_MAX_TENSORS           1024u
#define GK_NPU_MAX_OPS               1024u
#define GK_NPU_TENSOR_NONE           0xFFFFu

enum GaokunTensorLoc {
    GK_TLOC_EXT_BUF     = 0u, /* FastRPC/external buffer `ext_idx` + `byte_offset` */
    GK_TLOC_VTCM_ARENA  = 1u, /* On-chip VTCM scratchpad arena + `byte_offset` */
};

enum GaokunDataType {
    GK_DTYPE_FP16               = 0u,
    GK_DTYPE_FP32               = 1u,
    GK_DTYPE_INT8               = 2u,
    GK_DTYPE_UINT8              = 3u,
    GK_DTYPE_INT32              = 4u,
    GK_DTYPE_HMX_V68_S8_CROUTON = 5u, /* Block-32 FWHT S8 weights + scale + row_sum */
    GK_DTYPE_HMX_V68_W4_PACKED  = 6u, /* Blockwise INT4 weights */
};

enum GaokunGraphOpcode {
    GK_GOP_BPR64_IO        = 1u,  /* IOSurface 64B-aligned NCHW <-> compact NCHW */
    GK_GOP_BGRA8_TO_F16    = 2u,
    GK_GOP_GEMM_FWHT_W8A8  = 3u,  /* Online Block-32 FWHT + U8xS8 HMX/HVX + bias + act */
    GK_GOP_GEMM_QUANT_W4W8 = 4u,
    GK_GOP_GEMM_HVX_F16    = 5u,  /* Tier-HVX Vqf32 floating-point GEMM */
    GK_GOP_BMATMUL         = 6u,
    GK_GOP_SDPA            = 7u,
    GK_GOP_CONV2D_HMX      = 8u,  /* Implicit-GEMM Conv2D + Block-32 FWHT W8A8 */
    GK_GOP_CONV2D_HVX_F16  = 9u,  /* Tier-HVX Vqf32 Conv2D */
    GK_GOP_DWCONV2D_F16    = 10u, /* Depthwise Conv2D */
    GK_GOP_NORM            = 11u, /* LayerNorm / RMSNorm */
    GK_GOP_SOFTMAX         = 12u, /* Online Safe-Softmax */
    GK_GOP_UNARY_ACT       = 13u, /* ReLU / ReLU6 / SiLU / GELU / Sigmoid / Tanh / HardSwish */
    GK_GOP_BINARY_EW       = 14u, /* Broadcast Add/Sub/Mul/Div/Min/Max + fused act */
    GK_GOP_ROPE            = 15u,
    GK_GOP_POOL2D          = 16u, /* MaxPool2D / AvgPool2D / GlobalAvgPool2D */
    GK_GOP_RESIZE          = 17u,
    GK_GOP_REDUCE          = 18u,
    GK_GOP_CMP_SELECT      = 19u,
    GK_GOP_RESHAPE_CPY     = 20u, /* Copy / dtype convert across EXT_BUF <-> VTCM */
    GK_GOP_TRANSPOSE       = 21u,
    GK_GOP_CONCAT          = 22u,
    GK_GOP_SLICE           = 23u,
    GK_GOP_PAD             = 24u,
    GK_GOP_GATHER          = 25u,
};

enum GaokunActType {
    GK_ACT_NONE      = 0u,
    GK_ACT_RELU      = 1u,
    GK_ACT_RELU6     = 2u,
    GK_ACT_SILU      = 3u,
    GK_ACT_GELU      = 4u,
    GK_ACT_SIGMOID   = 5u,
    GK_ACT_TANH      = 6u,
    GK_ACT_HARDSWISH = 7u,
};

enum GaokunBinaryOp {
    GK_BIN_ADD = 0u,
    GK_BIN_SUB = 1u,
    GK_BIN_MUL = 2u,
    GK_BIN_DIV = 3u,
    GK_BIN_MIN = 4u,
    GK_BIN_MAX = 5u,
};

enum GaokunNormKind {
    GK_NORM_LAYER = 0u,
    GK_NORM_RMS   = 1u,
};

enum GaokunPoolKind {
    GK_POOL_MAX        = 0u,
    GK_POOL_AVG        = 1u,
    GK_POOL_GLOBAL_AVG = 2u,
};

/* OpNode flags */
#define GK_OP_FLAG_TRANS_B       (1u << 0)
#define GK_OP_FLAG_BPR64_PACK    (1u << 1) /* 0=unpack BPR64->packed, 1=pack packed->BPR64 */
#define GK_OP_FLAG_FWHT_BLOCK32  (1u << 2)

enum GaokunGraphErr {
    GK_GRAPH_OK           = 0,
    GK_GRAPH_ERR_NULL     = -1,
    GK_GRAPH_ERR_MAGIC    = -2,
    GK_GRAPH_ERR_VERSION  = -3,
    GK_GRAPH_ERR_BOUNDS   = -4,
    GK_GRAPH_ERR_DTYPE    = -5,
    GK_GRAPH_ERR_SHAPE    = -6,
    GK_GRAPH_ERR_OPCODE   = -7,
    GK_GRAPH_ERR_OVERFLOW = -8,
    GK_GRAPH_ERR_CYCLE    = -9,
    GK_GRAPH_ERR_VTCM     = -10,
    GK_GRAPH_ERR_BUF      = -11,
};

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;              /* GAOKUN_NPU_GRAPH_MAGIC ("GKGR") */
    uint32_t version;            /* GAOKUN_NPU_GRAPH_VERSION */
    uint32_t n_tensors;
    uint32_t n_ops;
    uint32_t vtcm_arena_bytes;   /* Total VTCM bytes required by liveness packer */
    uint32_t flags;              /* Bit 0: collect per-op pcycles */
    uint32_t prof_buf_offset;    /* Offset in EXT_BUF[0] for u64 pcycles[n_ops + 1] */
    uint32_t reserved;
} gaokun_npu_graph_hdr_t;

GK_NPU_STATIC_ASSERT(sizeof(gaokun_npu_graph_hdr_t) == 32u,
                     "gaokun_npu_graph_hdr_t must be 32 bytes");

typedef struct __attribute__((packed, aligned(4))) {
    uint16_t loc;                /* GaokunTensorLoc */
    uint16_t dtype;              /* GaokunDataType */
    uint32_t ext_idx;            /* FastRPC buffer index when loc == GK_TLOC_EXT_BUF */
    uint32_t byte_offset;        /* Byte offset inside EXT_BUF or VTCM_ARENA */
    uint32_t byte_size;          /* Total physical byte capacity */
    uint32_t dims[4];            /* Canonical 4D dims [N, C, H, W] */
} gaokun_npu_tensor_t;

GK_NPU_STATIC_ASSERT(sizeof(gaokun_npu_tensor_t) == 32u,
                     "gaokun_npu_tensor_t must be 32 bytes");

typedef struct __attribute__((packed, aligned(4))) {
    uint16_t opcode;             /* GaokunGraphOpcode */
    uint16_t flags;              /* GK_OP_FLAG_* */
    uint16_t fused_act;          /* GaokunActType */
    uint16_t n_inputs;           /* 1..4 */
    uint16_t in[4];              /* Input tensor IDs (GK_NPU_TENSOR_NONE = unused) */
    uint16_t out;                /* Output tensor ID */
    uint16_t cascade_tag;        /* 0xC001 head, 0xC002 tail, 0 standalone */
    uint32_t params[12];         /* Op-specific strides, pads, BPR64 row stride, etc. */
} gaokun_npu_op_t;

GK_NPU_STATIC_ASSERT(sizeof(gaokun_npu_op_t) == 68u,
                     "gaokun_npu_op_t must be 68 bytes");

typedef struct {
    uint8_t *data;
    uint32_t size;
} gaokun_npu_buf_view_t;

typedef struct {
    const gaokun_npu_buf_view_t *ext_bufs;
    uint32_t n_ext_bufs;
    uint8_t *vtcm;
    uint32_t vtcm_size;
} gaokun_npu_exec_ctx_t;

static inline uint32_t gk_npu_dtype_elem_bytes(uint16_t dtype) {
    switch (dtype) {
    case GK_DTYPE_FP16:  return 2u;
    case GK_DTYPE_FP32:  return 4u;
    case GK_DTYPE_INT8:  return 1u;
    case GK_DTYPE_UINT8: return 1u;
    case GK_DTYPE_INT32: return 4u;
    default:             return 0u;
    }
}

static inline int gk_npu_opcode_supported(uint16_t opcode) {
    switch (opcode) {
    case GK_GOP_BPR64_IO:
    case GK_GOP_GEMM_FWHT_W8A8:
    case GK_GOP_GEMM_HVX_F16:
    case GK_GOP_CONV2D_HMX:
    case GK_GOP_CONV2D_HVX_F16:
    case GK_GOP_DWCONV2D_F16:
    case GK_GOP_NORM:
    case GK_GOP_SOFTMAX:
    case GK_GOP_UNARY_ACT:
    case GK_GOP_BINARY_EW:
    case GK_GOP_POOL2D:
    case GK_GOP_RESHAPE_CPY:
        return 1;
    default:
        return 0;
    }
}

static inline int gk_npu_tensor_numel(const gaokun_npu_tensor_t *t, uint64_t *out) {
    uint64_t n = 1ULL;
    for (uint32_t i = 0u; i < 4u; ++i) {
        uint32_t d = t->dims[i];
        if (d == 0u) return 0;
        uint64_t next = n * (uint64_t)d;
        if (next > 0xFFFFFFFFULL) return 0;
        n = next;
    }
    *out = n;
    return 1;
}

static inline uint32_t gk_npu_fwht_s8_packed_bytes(uint32_t N, uint32_t K) {
    if (N == 0u || K == 0u || K > 0xFFFFFFE0u) return 0u;
    uint32_t K_pad = (K + 31u) & ~31u;
    uint64_t hdr = 16ULL;
    uint64_t meta = (uint64_t)N * 8ULL; /* float scale_w[N] + int32 row_sum[N] */
    uint64_t wq = (uint64_t)N * (uint64_t)K_pad;
    uint64_t total = hdr + meta + wq;
    if (total > 0xFFFFFFFFULL) return 0u;
    return (uint32_t)total;
}

static inline uint32_t gk_npu_dtype_align(uint16_t dtype) {
    switch (dtype) {
    case GK_DTYPE_FP32:
    case GK_DTYPE_INT32:
    case GK_DTYPE_HMX_V68_S8_CROUTON:
        return 4u;
    case GK_DTYPE_FP16:
        return 2u;
    case GK_DTYPE_INT8:
    case GK_DTYPE_UINT8:
        return 1u;
    default:
        return 0u;
    }
}

static inline int gk_npu_ranges_overlap(uint64_t a_off, uint64_t a_sz,
                                        uint64_t b_off, uint64_t b_sz) {
    uint64_t a_end = a_off + a_sz;
    uint64_t b_end = b_off + b_sz;
    return (a_off < b_end) && (b_off < a_end);
}

static inline uint64_t gk_npu_tensor_addr(const gaokun_npu_tensor_t *t,
                                          const gaokun_npu_exec_ctx_t *ctx) {
    if (t->loc == GK_TLOC_VTCM_ARENA)
        return (uint64_t)(uintptr_t)(ctx->vtcm + t->byte_offset);
    return (uint64_t)(uintptr_t)(ctx->ext_bufs[t->ext_idx].data + t->byte_offset);
}

static inline int gk_npu_validate_graph(const uint8_t *plan,
                                        uint32_t plan_bytes,
                                        const gaokun_npu_exec_ctx_t *ctx) {
    if (!plan || !ctx) return GK_GRAPH_ERR_NULL;
    if (((uintptr_t)plan & 3u) != 0u) return GK_GRAPH_ERR_BOUNDS;
    if (plan_bytes < sizeof(gaokun_npu_graph_hdr_t)) return GK_GRAPH_ERR_BOUNDS;

    const gaokun_npu_graph_hdr_t *hdr = (const gaokun_npu_graph_hdr_t *)plan;
    if (hdr->magic != GAOKUN_NPU_GRAPH_MAGIC) return GK_GRAPH_ERR_MAGIC;
    if (hdr->version != GAOKUN_NPU_GRAPH_VERSION) return GK_GRAPH_ERR_VERSION;
    if (hdr->flags & ~1u) return GK_GRAPH_ERR_BOUNDS;
    if (hdr->n_tensors == 0u || hdr->n_tensors > GK_NPU_MAX_TENSORS) return GK_GRAPH_ERR_BOUNDS;
    if (hdr->n_ops == 0u || hdr->n_ops > GK_NPU_MAX_OPS) return GK_GRAPH_ERR_BOUNDS;

    uint64_t need = (uint64_t)sizeof(gaokun_npu_graph_hdr_t) +
                    (uint64_t)hdr->n_tensors * sizeof(gaokun_npu_tensor_t) +
                    (uint64_t)hdr->n_ops * sizeof(gaokun_npu_op_t);
    if (need > (uint64_t)plan_bytes) return GK_GRAPH_ERR_BOUNDS;

    if (hdr->vtcm_arena_bytes > 0u) {
        if (!ctx->vtcm || hdr->vtcm_arena_bytes > ctx->vtcm_size) return GK_GRAPH_ERR_VTCM;
    }
    uint64_t prof_addr = 0ULL;
    uint64_t prof_bytes = 0ULL;
    if (hdr->flags & 1u) {
        prof_bytes = ((uint64_t)hdr->n_ops + 1ULL) * sizeof(uint64_t);
        if (!ctx->ext_bufs || ctx->n_ext_bufs == 0u || !ctx->ext_bufs[0].data) return GK_GRAPH_ERR_BUF;
        if ((((uintptr_t)ctx->ext_bufs[0].data | (uintptr_t)hdr->prof_buf_offset) & 7u) != 0u)
            return GK_GRAPH_ERR_BOUNDS;
        if ((uint64_t)hdr->prof_buf_offset > (uint64_t)ctx->ext_bufs[0].size ||
            prof_bytes > (uint64_t)ctx->ext_bufs[0].size - (uint64_t)hdr->prof_buf_offset)
            return GK_GRAPH_ERR_BOUNDS;
        prof_addr = (uint64_t)(uintptr_t)(ctx->ext_bufs[0].data + hdr->prof_buf_offset);
    }

    const gaokun_npu_tensor_t *tensors =
        (const gaokun_npu_tensor_t *)(plan + sizeof(gaokun_npu_graph_hdr_t));
    const gaokun_npu_op_t *ops =
        (const gaokun_npu_op_t *)(plan + sizeof(gaokun_npu_graph_hdr_t) +
                                  hdr->n_tensors * sizeof(gaokun_npu_tensor_t));

    for (uint32_t i = 0u; i < hdr->n_tensors; ++i) {
        const gaokun_npu_tensor_t *t = &tensors[i];
        if (t->byte_size == 0u) return GK_GRAPH_ERR_BOUNDS;
        const uint8_t *base = NULL;
        if (t->loc == GK_TLOC_EXT_BUF) {
            if (!ctx->ext_bufs || t->ext_idx >= ctx->n_ext_bufs) return GK_GRAPH_ERR_BUF;
            const gaokun_npu_buf_view_t *b = &ctx->ext_bufs[t->ext_idx];
            if (!b->data) return GK_GRAPH_ERR_BUF;
            if (t->byte_offset > b->size || t->byte_size > b->size - t->byte_offset)
                return GK_GRAPH_ERR_BOUNDS;
            base = b->data + t->byte_offset;
        } else if (t->loc == GK_TLOC_VTCM_ARENA) {
            if (!ctx->vtcm || t->byte_offset > hdr->vtcm_arena_bytes ||
                t->byte_size > hdr->vtcm_arena_bytes - t->byte_offset)
                return GK_GRAPH_ERR_VTCM;
            base = ctx->vtcm + t->byte_offset;
        } else {
            return GK_GRAPH_ERR_BOUNDS;
        }

        uint32_t align = gk_npu_dtype_align(t->dtype);
        if (align == 0u) return GK_GRAPH_ERR_DTYPE;
        if (((uintptr_t)base & (uintptr_t)(align - 1u)) != 0u) return GK_GRAPH_ERR_BOUNDS;

        if ((hdr->flags & 1u) &&
            gk_npu_ranges_overlap((uint64_t)(uintptr_t)base, (uint64_t)t->byte_size,
                                  prof_addr, prof_bytes)) {
            return GK_GRAPH_ERR_BOUNDS;
        }

        if (t->dtype == GK_DTYPE_HMX_V68_S8_CROUTON) {
            uint32_t N = t->dims[0];
            uint64_t k12 = (uint64_t)t->dims[1] * (uint64_t)t->dims[2];
            if (N == 0u || k12 == 0ULL || k12 > 0xFFFFFFE0ULL) return GK_GRAPH_ERR_SHAPE;
            uint64_t k64 = k12 * (uint64_t)t->dims[3];
            if (k64 == 0ULL || k64 > 0xFFFFFFE0ULL) return GK_GRAPH_ERR_SHAPE;
            uint32_t packed = gk_npu_fwht_s8_packed_bytes(N, (uint32_t)k64);
            if (packed == 0u || packed > t->byte_size) return GK_GRAPH_ERR_BOUNDS;
        } else {
            uint32_t eb = gk_npu_dtype_elem_bytes(t->dtype);
            if (eb == 0u) return GK_GRAPH_ERR_DTYPE;
            uint64_t numel = 0ULL;
            if (!gk_npu_tensor_numel(t, &numel)) return GK_GRAPH_ERR_OVERFLOW;
            if (numel * (uint64_t)eb > (uint64_t)t->byte_size) return GK_GRAPH_ERR_BOUNDS;
        }
    }

    /* Validate opcodes, operand indices, and strict topological / anti-cycle DAG order.
     * External buffers are pre-populated graph inputs/weights; VTCM tensors MUST be
     * written by an earlier op before being consumed, and no op may read its own output. */
    uint8_t ready[GK_NPU_MAX_TENSORS];
    for (uint32_t i = 0u; i < hdr->n_tensors; ++i) {
        ready[i] = (tensors[i].loc == GK_TLOC_EXT_BUF) ? 1u : 0u;
    }

    for (uint32_t i = 0u; i < hdr->n_ops; ++i) {
        const gaokun_npu_op_t *op = &ops[i];
        if (!gk_npu_opcode_supported(op->opcode)) return GK_GRAPH_ERR_OPCODE;
        if (op->fused_act > GK_ACT_HARDSWISH) return GK_GRAPH_ERR_OPCODE;
        if (op->n_inputs == 0u || op->n_inputs > 4u) return GK_GRAPH_ERR_BOUNDS;
        if (op->out >= hdr->n_tensors) return GK_GRAPH_ERR_BOUNDS;
        const gaokun_npu_tensor_t *tout = &tensors[op->out];
        uint64_t out_addr = gk_npu_tensor_addr(tout, ctx);
        for (uint32_t j = 0u; j < op->n_inputs; ++j) {
            uint16_t tid = op->in[j];
            if (tid >= hdr->n_tensors) return GK_GRAPH_ERR_BOUNDS;
            if (tid == op->out) return GK_GRAPH_ERR_CYCLE;
            if (!ready[tid]) return GK_GRAPH_ERR_CYCLE;
            /* Reject same-op physical byte-range overlap (allows cross-op VTCM reuse). */
            if (gk_npu_ranges_overlap(gk_npu_tensor_addr(&tensors[tid], ctx),
                                      (uint64_t)tensors[tid].byte_size,
                                      out_addr, (uint64_t)tout->byte_size)) {
                return GK_GRAPH_ERR_CYCLE;
            }
        }
        ready[op->out] = 1u;
    }
    return GK_GRAPH_OK;
}

/* Exposed skeleton entry points (implemented in npu_v68_skel.c). */
uint32_t gk_npu_v68_abi_version(void);
int32_t gk_npu_v68_exec_graph(const uint8_t *plan,
                              uint32_t plan_bytes,
                              const gaokun_npu_exec_ctx_t *ctx);

#ifdef __cplusplus
} /* extern "C" */
#endif

#undef GK_NPU_STATIC_ASSERT
#endif /* GAOKUN_NPU_GRAPH_H */
