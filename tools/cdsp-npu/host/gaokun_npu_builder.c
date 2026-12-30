/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* L2 Userspace Graph Compiler: GKGR Bytecode Emitter, Closed-Interval VTCM
 * Arena Liveness Allocator, and Offline Block-32 FWHT + S8 Weight Packer. */
#include "gaokun_npu_builder.h"
#include "npu_fwht_w8a8.h"

#include <string.h>

static int is_pow2_u32(uint32_t v) {
    return v != 0u && (v & (v - 1u)) == 0u;
}

static int align_up_u32(uint32_t val, uint32_t align, uint32_t *out) {
    uint64_t up = ((uint64_t)val + (uint64_t)(align - 1u)) & ~((uint64_t)(align - 1u));
    if (up > 0xFFFFFFFFULL) return 0;
    *out = (uint32_t)up;
    return 1;
}

int gk_npu_b_init(gk_npu_builder_t *b, uint32_t vtcm_align, uint32_t vtcm_budget) {
    if (!b) return GK_BUILD_ERR_NULL;
    if (vtcm_align == 0u) vtcm_align = GK_NPU_DEFAULT_VTCM_ALIGN;
    if (vtcm_budget == 0u) vtcm_budget = GK_NPU_DEFAULT_VTCM_BUDGET;
    if (!is_pow2_u32(vtcm_align) || vtcm_align < 64u || vtcm_align > 4096u)
        return GK_BUILD_ERR_ALIGN;

    memset(b, 0, sizeof(*b));
    b->vtcm_align = vtcm_align;
    b->vtcm_budget = vtcm_budget;
    for (uint32_t i = 0u; i < GK_NPU_MAX_TENSORS; ++i) {
        b->def_op[i] = -1;
        b->last_use_op[i] = -1;
    }
    return GK_BUILD_OK;
}

int gk_npu_b_enable_prof(gk_npu_builder_t *b, uint32_t prof_buf_offset) {
    if (!b) return GK_BUILD_ERR_NULL;
    if ((prof_buf_offset & 7u) != 0u) return GK_BUILD_ERR_ALIGN;
    b->enable_prof = 1u;
    b->prof_buf_offset = prof_buf_offset;
    return GK_BUILD_OK;
}

int32_t gk_npu_b_add_ext(gk_npu_builder_t *b,
                         uint16_t dtype,
                         uint32_t ext_idx,
                         uint32_t byte_offset,
                         uint32_t byte_size,
                         uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3) {
    if (!b) return GK_BUILD_ERR_NULL;
    if (b->n_tensors >= GK_NPU_MAX_TENSORS) return GK_BUILD_ERR_LIMIT;
    if (byte_size == 0u) return GK_BUILD_ERR_SHAPE;

    uint32_t align = gk_npu_dtype_align(dtype);
    if (align == 0u) return GK_BUILD_ERR_DTYPE;
    if ((byte_offset & (align - 1u)) != 0u) return GK_BUILD_ERR_ALIGN;
    if ((uint64_t)byte_offset + (uint64_t)byte_size > 0xFFFFFFFFULL)
        return GK_BUILD_ERR_OVERFLOW;

    gaokun_npu_tensor_t t;
    memset(&t, 0, sizeof(t));
    t.loc = GK_TLOC_EXT_BUF;
    t.dtype = dtype;
    t.ext_idx = ext_idx;
    t.byte_offset = byte_offset;
    t.byte_size = byte_size;
    t.dims[0] = d0; t.dims[1] = d1; t.dims[2] = d2; t.dims[3] = d3;

    if (dtype == GK_DTYPE_HMX_V68_S8_CROUTON) {
        uint64_t k12 = (uint64_t)d1 * (uint64_t)d2;
        if (d0 == 0u || k12 == 0ULL || k12 > 0xFFFFFFE0ULL) return GK_BUILD_ERR_SHAPE;
        uint64_t k64 = k12 * (uint64_t)d3;
        if (k64 == 0ULL || k64 > 0xFFFFFFE0ULL) return GK_BUILD_ERR_SHAPE;
        uint32_t need = gk_npu_fwht_s8_packed_bytes(d0, (uint32_t)k64);
        if (need == 0u || need > byte_size) return GK_BUILD_ERR_SHAPE;
    } else {
        uint32_t eb = gk_npu_dtype_elem_bytes(dtype);
        if (eb == 0u) return GK_BUILD_ERR_DTYPE;
        uint64_t numel = 0ULL;
        if (!gk_npu_tensor_numel(&t, &numel)) return GK_BUILD_ERR_OVERFLOW;
        if (numel * (uint64_t)eb > (uint64_t)byte_size) return GK_BUILD_ERR_SHAPE;
    }

    uint32_t id = b->n_tensors++;
    b->tensors[id] = t;
    b->is_vtcm[id] = 0u;
    b->def_op[id] = -1;
    b->last_use_op[id] = -1;
    return (int32_t)id;
}

int32_t gk_npu_b_add_vtcm(gk_npu_builder_t *b,
                          uint16_t dtype,
                          uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3) {
    if (!b) return GK_BUILD_ERR_NULL;
    if (b->n_tensors >= GK_NPU_MAX_TENSORS) return GK_BUILD_ERR_LIMIT;

    uint32_t eb = gk_npu_dtype_elem_bytes(dtype);
    if (eb == 0u) return GK_BUILD_ERR_DTYPE;

    gaokun_npu_tensor_t t;
    memset(&t, 0, sizeof(t));
    t.loc = GK_TLOC_VTCM_ARENA;
    t.dtype = dtype;
    t.dims[0] = d0; t.dims[1] = d1; t.dims[2] = d2; t.dims[3] = d3;

    uint64_t numel = 0ULL;
    if (!gk_npu_tensor_numel(&t, &numel)) return GK_BUILD_ERR_OVERFLOW;
    uint64_t bytes64 = numel * (uint64_t)eb;
    if (bytes64 == 0ULL || bytes64 > 0xFFFFFFFFULL) return GK_BUILD_ERR_OVERFLOW;
    t.byte_size = (uint32_t)bytes64;

    uint32_t id = b->n_tensors++;
    b->tensors[id] = t;
    b->is_vtcm[id] = 1u;
    b->def_op[id] = -1;
    b->last_use_op[id] = -1;
    return (int32_t)id;
}

int32_t gk_npu_b_add_op(gk_npu_builder_t *b,
                        uint16_t opcode,
                        uint16_t flags,
                        uint16_t fused_act,
                        uint16_t out_id,
                        uint16_t n_inputs,
                        const uint16_t *in_ids,
                        const uint32_t params[12]) {
    if (!b || !in_ids) return GK_BUILD_ERR_NULL;
    if (b->n_ops >= GK_NPU_MAX_OPS) return GK_BUILD_ERR_LIMIT;
    if (!gk_npu_opcode_supported(opcode) || fused_act > GK_ACT_HARDSWISH)
        return GK_BUILD_ERR_OPCODE;
    if (n_inputs == 0u || n_inputs > 4u) return GK_BUILD_ERR_DAG;
    if (out_id >= b->n_tensors) return GK_BUILD_ERR_DAG;

    /* Single-definition SSA for VTCM scratch tensors guarantees clean liveness intervals. */
    if (b->is_vtcm[out_id] && b->def_op[out_id] >= 0) return GK_BUILD_ERR_DAG;

    const gaokun_npu_tensor_t *tout = &b->tensors[out_id];
    for (uint32_t j = 0u; j < n_inputs; ++j) {
        uint16_t tid = in_ids[j];
        if (tid >= b->n_tensors || tid == out_id) return GK_BUILD_ERR_DAG;
        if (b->is_vtcm[tid] && b->def_op[tid] < 0) return GK_BUILD_ERR_DAG;
        /* Reject obvious same-EXT_BUF physical overlap at build time too. */
        const gaokun_npu_tensor_t *tin = &b->tensors[tid];
        if (!b->is_vtcm[tid] && !b->is_vtcm[out_id] && tin->ext_idx == tout->ext_idx) {
            if (gk_npu_ranges_overlap((uint64_t)tin->byte_offset, (uint64_t)tin->byte_size,
                                      (uint64_t)tout->byte_offset, (uint64_t)tout->byte_size)) {
                return GK_BUILD_ERR_DAG;
            }
        }
    }

    uint32_t op_idx = b->n_ops++;
    gaokun_npu_op_t *op = &b->ops[op_idx];
    memset(op, 0, sizeof(*op));
    op->opcode = opcode;
    op->flags = flags;
    op->fused_act = fused_act;
    op->n_inputs = n_inputs;
    op->out = out_id;
    for (uint32_t j = 0u; j < 4u; ++j) {
        op->in[j] = (j < n_inputs) ? in_ids[j] : GK_NPU_TENSOR_NONE;
    }
    if (params) memcpy(op->params, params, sizeof(op->params));

    if (b->is_vtcm[out_id]) b->def_op[out_id] = (int32_t)op_idx;
    for (uint32_t j = 0u; j < n_inputs; ++j) {
        uint16_t tid = in_ids[j];
        if (b->is_vtcm[tid]) b->last_use_op[tid] = (int32_t)op_idx;
    }
    return (int32_t)op_idx;
}

int32_t gk_npu_b_bpr64_io(gk_npu_builder_t *b, uint16_t in_id, uint16_t out_id,
                          uint32_t bpr_bytes, int pack) {
    if (bpr_bytes == 0u || (bpr_bytes & 63u) != 0u) return GK_BUILD_ERR_ALIGN;
    uint16_t ins[1] = {in_id};
    uint32_t params[12] = {0};
    params[0] = bpr_bytes;
    return gk_npu_b_add_op(b, GK_GOP_BPR64_IO,
                           pack ? GK_OP_FLAG_BPR64_PACK : 0u,
                           GK_ACT_NONE, out_id, 1u, ins, params);
}

int32_t gk_npu_b_gemm_fwht(gk_npu_builder_t *b, uint16_t x_id, uint16_t w_id,
                           uint16_t bias_or_none, uint16_t out_id, uint16_t fused_act) {
    uint16_t ins[3] = {x_id, w_id, bias_or_none};
    uint16_t n_in = (bias_or_none == GK_NPU_TENSOR_NONE) ? 2u : 3u;
    return gk_npu_b_add_op(b, GK_GOP_GEMM_FWHT_W8A8, GK_OP_FLAG_FWHT_BLOCK32,
                           fused_act, out_id, n_in, ins, NULL);
}

int32_t gk_npu_b_gemm_hvx(gk_npu_builder_t *b, uint16_t a_id, uint16_t b_id,
                          uint16_t bias_or_none, uint16_t out_id,
                          int trans_b, uint16_t fused_act) {
    uint16_t ins[3] = {a_id, b_id, bias_or_none};
    uint16_t n_in = (bias_or_none == GK_NPU_TENSOR_NONE) ? 2u : 3u;
    return gk_npu_b_add_op(b, GK_GOP_GEMM_HVX_F16,
                           trans_b ? GK_OP_FLAG_TRANS_B : 0u,
                           fused_act, out_id, n_in, ins, NULL);
}

int32_t gk_npu_b_conv2d(gk_npu_builder_t *b, uint16_t x_id, uint16_t w_id,
                        uint16_t bias_or_none, uint16_t out_id, int use_hmx,
                        uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw,
                        uint32_t dh, uint32_t dw, uint16_t fused_act) {
    uint16_t ins[3] = {x_id, w_id, bias_or_none};
    uint16_t n_in = (bias_or_none == GK_NPU_TENSOR_NONE) ? 2u : 3u;
    uint32_t params[12] = {0};
    params[0] = sh; params[1] = sw;
    params[2] = ph; params[3] = pw;
    params[4] = dh; params[5] = dw;
    return gk_npu_b_add_op(b, use_hmx ? GK_GOP_CONV2D_HMX : GK_GOP_CONV2D_HVX_F16,
                           use_hmx ? GK_OP_FLAG_FWHT_BLOCK32 : 0u,
                           fused_act, out_id, n_in, ins, params);
}

int32_t gk_npu_b_dwconv2d(gk_npu_builder_t *b, uint16_t x_id, uint16_t w_id,
                          uint16_t bias_or_none, uint16_t out_id,
                          uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw,
                          uint16_t fused_act) {
    uint16_t ins[3] = {x_id, w_id, bias_or_none};
    uint16_t n_in = (bias_or_none == GK_NPU_TENSOR_NONE) ? 2u : 3u;
    uint32_t params[12] = {0};
    params[0] = sh; params[1] = sw;
    params[2] = ph; params[3] = pw;
    return gk_npu_b_add_op(b, GK_GOP_DWCONV2D_F16, 0u, fused_act, out_id, n_in, ins, params);
}

int32_t gk_npu_b_norm(gk_npu_builder_t *b, uint16_t x_id,
                      uint16_t gamma_or_none, uint16_t beta_or_none,
                      uint16_t out_id, uint32_t kind, float eps) {
    if (!gk_isfinite_f32(eps) || eps < 0.0f) return GK_BUILD_ERR_SHAPE;
    uint16_t ins[3] = {x_id, GK_NPU_TENSOR_NONE, GK_NPU_TENSOR_NONE};
    uint16_t n_in = 1u;
    if (gamma_or_none != GK_NPU_TENSOR_NONE) {
        ins[n_in++] = gamma_or_none;
        if (beta_or_none != GK_NPU_TENSOR_NONE) ins[n_in++] = beta_or_none;
    } else if (beta_or_none != GK_NPU_TENSOR_NONE) {
        return GK_BUILD_ERR_DAG;
    }
    uint32_t params[12] = {0};
    params[0] = kind;
    params[1] = (eps == 0.0f) ? 0u : gk_f32_to_bits(eps);
    return gk_npu_b_add_op(b, GK_GOP_NORM, 0u, GK_ACT_NONE, out_id, n_in, ins, params);
}

int32_t gk_npu_b_softmax(gk_npu_builder_t *b, uint16_t x_id, uint16_t out_id) {
    uint16_t ins[1] = {x_id};
    return gk_npu_b_add_op(b, GK_GOP_SOFTMAX, 0u, GK_ACT_NONE, out_id, 1u, ins, NULL);
}

int32_t gk_npu_b_unary(gk_npu_builder_t *b, uint16_t x_id, uint16_t out_id, uint16_t act) {
    if (act > GK_ACT_HARDSWISH) return GK_BUILD_ERR_OPCODE;
    uint16_t ins[1] = {x_id};
    uint32_t params[12] = {0};
    params[0] = act;
    return gk_npu_b_add_op(b, GK_GOP_UNARY_ACT, 0u, GK_ACT_NONE, out_id, 1u, ins, params);
}

int32_t gk_npu_b_binary(gk_npu_builder_t *b, uint16_t a_id, uint16_t b_id,
                        uint16_t out_id, uint32_t bin_op, uint16_t fused_act) {
    if (bin_op > GK_BIN_MAX) return GK_BUILD_ERR_OPCODE;
    uint16_t ins[2] = {a_id, b_id};
    uint32_t params[12] = {0};
    params[0] = bin_op;
    return gk_npu_b_add_op(b, GK_GOP_BINARY_EW, 0u, fused_act, out_id, 2u, ins, params);
}

int32_t gk_npu_b_pool2d(gk_npu_builder_t *b, uint16_t x_id, uint16_t out_id,
                        uint32_t kind, uint32_t kh, uint32_t kw,
                        uint32_t sh, uint32_t sw, uint32_t ph, uint32_t pw) {
    if (kind > GK_POOL_GLOBAL_AVG) return GK_BUILD_ERR_OPCODE;
    uint16_t ins[1] = {x_id};
    uint32_t params[12] = {0};
    params[0] = kind; params[1] = kh; params[2] = kw;
    params[3] = sh;   params[4] = sw; params[5] = ph; params[6] = pw;
    return gk_npu_b_add_op(b, GK_GOP_POOL2D, 0u, GK_ACT_NONE, out_id, 1u, ins, params);
}

int32_t gk_npu_b_reshape_cpy(gk_npu_builder_t *b, uint16_t x_id, uint16_t out_id) {
    uint16_t ins[1] = {x_id};
    return gk_npu_b_add_op(b, GK_GOP_RESHAPE_CPY, 0u, GK_ACT_NONE, out_id, 1u, ins, NULL);
}

uint32_t gk_npu_b_plan_bytes(const gk_npu_builder_t *b) {
    if (!b || b->n_tensors == 0u || b->n_ops == 0u) return 0u;
    uint64_t total = (uint64_t)sizeof(gaokun_npu_graph_hdr_t) +
                     (uint64_t)b->n_tensors * sizeof(gaokun_npu_tensor_t) +
                     (uint64_t)b->n_ops * sizeof(gaokun_npu_op_t);
    return (total <= 0xFFFFFFFFULL) ? (uint32_t)total : 0u;
}

typedef struct {
    uint16_t tid;
    int32_t  start;
    int32_t  end;
    uint32_t asize;
    uint32_t offset;
} vtcm_slot_t;

typedef struct {
    uint32_t lo;
    uint32_t hi;
} byte_span_t;

static int vtcm_interferes(const vtcm_slot_t *a, const vtcm_slot_t *b) {
    /* Closed-interval interference:
     * If op k consumes A (end==k) and produces B (start==k), k<=k && start[A]<=end[B]
     * is TRUE, so A and B NEVER share VTCM bytes. Any tensor dead at <= k-1 is free! */
    return (a->start <= b->end) && (b->start <= a->end);
}

int gk_npu_b_finalize(gk_npu_builder_t *b,
                      uint8_t *plan_out,
                      uint32_t plan_cap,
                      gk_npu_build_stats_t *stats_out) {
    if (!b || !plan_out) return GK_BUILD_ERR_NULL;
    if (((uintptr_t)plan_out & 3u) != 0u) return GK_BUILD_ERR_ALIGN;
    if (b->n_tensors == 0u || b->n_ops == 0u) return GK_BUILD_ERR_DAG;

    uint32_t need_bytes = gk_npu_b_plan_bytes(b);
    if (need_bytes == 0u || plan_cap < need_bytes) return GK_BUILD_ERR_BUF_SMALL;

    /* Validate prof_buf disjointness against EXT_BUF[0] tensors if profiling is enabled. */
    if (b->enable_prof) {
        uint64_t prof_bytes = ((uint64_t)b->n_ops + 1ULL) * sizeof(uint64_t);
        if ((uint64_t)b->prof_buf_offset + prof_bytes > 0xFFFFFFFFULL)
            return GK_BUILD_ERR_OVERFLOW;
        for (uint32_t i = 0u; i < b->n_tensors; ++i) {
            if (!b->is_vtcm[i] && b->tensors[i].ext_idx == 0u) {
                if (gk_npu_ranges_overlap((uint64_t)b->tensors[i].byte_offset,
                                          (uint64_t)b->tensors[i].byte_size,
                                          (uint64_t)b->prof_buf_offset, prof_bytes)) {
                    return GK_BUILD_ERR_DAG;
                }
            }
        }
    }

    /* Collect all VTCM tensors and verify every one was produced by an op. */
    vtcm_slot_t slots[GK_NPU_MAX_TENSORS];
    uint32_t n_vtcm = 0u;
    uint64_t naive64 = 0ULL;

    for (uint32_t i = 0u; i < b->n_tensors; ++i) {
        if (!b->is_vtcm[i]) continue;
        if (b->def_op[i] < 0) return GK_BUILD_ERR_DAG; /* unused/undefined VTCM tensor */
        uint32_t asz = 0u;
        if (!align_up_u32(b->tensors[i].byte_size, b->vtcm_align, &asz))
            return GK_BUILD_ERR_OVERFLOW;
        naive64 += (uint64_t)asz;
        slots[n_vtcm].tid = (uint16_t)i;
        slots[n_vtcm].start = b->def_op[i];
        slots[n_vtcm].end = (b->last_use_op[i] >= b->def_op[i]) ? b->last_use_op[i] : b->def_op[i];
        slots[n_vtcm].asize = asz;
        slots[n_vtcm].offset = 0u;
        ++n_vtcm;
    }

    /* Deterministic sort: largest aligned size first, tie-break by earlier start then tid.
     * Decreases fragmentation while guaranteeing reproducible binary plans. */
    for (uint32_t i = 1u; i < n_vtcm; ++i) {
        vtcm_slot_t key = slots[i];
        uint32_t j = i;
        while (j > 0u) {
            const vtcm_slot_t *prev = &slots[j - 1u];
            int before = (key.asize > prev->asize) ||
                         (key.asize == prev->asize && key.start < prev->start) ||
                         (key.asize == prev->asize && key.start == prev->start && key.tid < prev->tid);
            if (!before) break;
            slots[j] = *prev;
            --j;
        }
        slots[j] = key;
    }

    /* First-fit lowest-offset placement against live-interfering intervals. */
    byte_span_t conflicts[GK_NPU_MAX_TENSORS];
    uint32_t arena_peak = 0u;
    uint32_t reuse_count = 0u;

    for (uint32_t i = 0u; i < n_vtcm; ++i) {
        uint32_t nc = 0u;
        for (uint32_t p = 0u; p < i; ++p) {
            if (vtcm_interferes(&slots[i], &slots[p])) {
                conflicts[nc].lo = slots[p].offset;
                conflicts[nc].hi = slots[p].offset + slots[p].asize;
                ++nc;
            }
        }
        /* Insertion-sort conflicting byte spans by ascending lo */
        for (uint32_t c = 1u; c < nc; ++c) {
            byte_span_t key = conflicts[c];
            uint32_t j = c;
            while (j > 0u && key.lo < conflicts[j - 1u].lo) {
                conflicts[j] = conflicts[j - 1u];
                --j;
            }
            conflicts[j] = key;
        }
        uint64_t cand = 0ULL;
        for (uint32_t c = 0u; c < nc; ++c) {
            if (cand + (uint64_t)slots[i].asize <= (uint64_t)conflicts[c].lo) break;
            if ((uint64_t)conflicts[c].hi > cand) cand = (uint64_t)conflicts[c].hi;
        }
        uint64_t end_off = cand + (uint64_t)slots[i].asize;
        if (end_off > (uint64_t)b->vtcm_budget || end_off > 0xFFFFFFFFULL)
            return GK_BUILD_ERR_VTCM_BUDGET;

        slots[i].offset = (uint32_t)cand;
        if ((uint32_t)end_off > arena_peak) arena_peak = (uint32_t)end_off;

        /* Count true physical reuse against any non-interfering already-placed VTCM tensor */
        for (uint32_t p = 0u; p < i; ++p) {
            if (!vtcm_interferes(&slots[i], &slots[p]) &&
                gk_npu_ranges_overlap((uint64_t)slots[i].offset, (uint64_t)slots[i].asize,
                                      (uint64_t)slots[p].offset, (uint64_t)slots[p].asize)) {
                ++reuse_count;
                break;
            }
        }
    }

    /* Atomic commit of VTCM offsets only after ALL tensors fit inside vtcm_budget */
    for (uint32_t i = 0u; i < n_vtcm; ++i) {
        b->tensors[slots[i].tid].byte_offset = slots[i].offset;
    }

    /* Serialize aligned GKGR bytecode plan */
    gaokun_npu_graph_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = GAOKUN_NPU_GRAPH_MAGIC;
    hdr.version = GAOKUN_NPU_GRAPH_VERSION;
    hdr.n_tensors = b->n_tensors;
    hdr.n_ops = b->n_ops;
    hdr.vtcm_arena_bytes = arena_peak;
    hdr.flags = b->enable_prof ? 1u : 0u;
    hdr.prof_buf_offset = b->enable_prof ? b->prof_buf_offset : 0u;

    uint32_t off = 0u;
    memcpy(plan_out + off, &hdr, sizeof(hdr));
    off += (uint32_t)sizeof(hdr);
    memcpy(plan_out + off, b->tensors, b->n_tensors * sizeof(gaokun_npu_tensor_t));
    off += b->n_tensors * (uint32_t)sizeof(gaokun_npu_tensor_t);
    memcpy(plan_out + off, b->ops, b->n_ops * sizeof(gaokun_npu_op_t));
    off += b->n_ops * (uint32_t)sizeof(gaokun_npu_op_t);

    if (stats_out) {
        stats_out->vtcm_arena_bytes = arena_peak;
        stats_out->vtcm_naive_bytes = (naive64 <= 0xFFFFFFFFULL) ? (uint32_t)naive64 : 0xFFFFFFFFu;
        stats_out->vtcm_reuse_count = reuse_count;
        stats_out->plan_bytes = off;
    }
    return GK_BUILD_OK;
}

int gk_npu_pack_weights_f32(const float *W, uint32_t N, uint32_t K, int apply_fwht,
                            uint8_t *dst, uint32_t dst_bytes) {
    if (!W || !dst) return GK_BUILD_ERR_NULL;
    if (((uintptr_t)dst & 3u) != 0u) return GK_BUILD_ERR_ALIGN;
    if (N == 0u || K == 0u || K > GK_NPU_MAX_PACK_K) return GK_BUILD_ERR_SHAPE;
    uint32_t need = gk_npu_fwht_s8_packed_bytes(N, K);
    if (need == 0u) return GK_BUILD_ERR_OVERFLOW;
    if (dst_bytes < need) return GK_BUILD_ERR_BUF_SMALL;

    uint64_t total = (uint64_t)N * (uint64_t)K;
    for (uint64_t i = 0ULL; i < total; ++i) {
        if (!gk_isfinite_f32(W[i])) return GK_BUILD_ERR_WEIGHT;
    }
    return gk_pack_fwht_s8_weights(W, N, K, apply_fwht, dst, dst_bytes)
        ? GK_BUILD_OK : GK_BUILD_ERR_WEIGHT;
}

int gk_npu_pack_weights_f16(const uint16_t *W_f16, uint32_t N, uint32_t K, int apply_fwht,
                            uint8_t *dst, uint32_t dst_bytes) {
    if (!W_f16 || !dst) return GK_BUILD_ERR_NULL;
    if (((uintptr_t)dst & 3u) != 0u) return GK_BUILD_ERR_ALIGN;
    if (N == 0u || K == 0u || K > GK_NPU_MAX_PACK_K) return GK_BUILD_ERR_SHAPE;
    uint32_t need = gk_npu_fwht_s8_packed_bytes(N, K);
    if (need == 0u) return GK_BUILD_ERR_OVERFLOW;
    if (dst_bytes < need) return GK_BUILD_ERR_BUF_SMALL;

    /* Fail-closed pre-scan: reject any binary16 Inf/NaN (exp == 31) before mutating dst. */
    uint64_t total = (uint64_t)N * (uint64_t)K;
    for (uint64_t i = 0ULL; i < total; ++i) {
        if ((W_f16[i] & 0x7C00u) == 0x7C00u) return GK_BUILD_ERR_WEIGHT;
    }

    const uint32_t K_pad = (K + 31u) & ~31u;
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
        const uint16_t *wrow = W_f16 + (size_t)j * (size_t)K;
        float amax = 0.0f;
        for (uint32_t k0 = 0u; k0 < K_pad; k0 += 32u) {
            for (uint32_t c = 0u; c < 32u; ++c) {
                float v = (k0 + c < K) ? gk_f16_to_f32(wrow[k0 + c]) : 0.0f;
                if (!gk_isfinite_f32(v)) return GK_BUILD_ERR_WEIGHT;
                blk[c] = v;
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

        int32_t sum = 0;
        int8_t *qrow = wq + (size_t)j * (size_t)K_pad;
        for (uint32_t k0 = 0u; k0 < K_pad; k0 += 32u) {
            for (uint32_t c = 0u; c < 32u; ++c) {
                blk[c] = (k0 + c < K) ? gk_f16_to_f32(wrow[k0 + c]) : 0.0f;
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
    return GK_BUILD_OK;
}

int gk_npu_pack_conv2d_weights_f32(const float *W_oihw,
                                   uint32_t Cout, uint32_t Cin, uint32_t KH, uint32_t KW,
                                   int apply_fwht, uint8_t *dst, uint32_t dst_bytes) {
    uint64_t k12 = (uint64_t)Cin * (uint64_t)KH;
    if (Cout == 0u || k12 == 0ULL || k12 > GK_NPU_MAX_PACK_K) return GK_BUILD_ERR_SHAPE;
    uint64_t k64 = k12 * (uint64_t)KW;
    if (k64 == 0ULL || k64 > GK_NPU_MAX_PACK_K) return GK_BUILD_ERR_SHAPE;
    return gk_npu_pack_weights_f32(W_oihw, Cout, (uint32_t)k64, apply_fwht, dst, dst_bytes);
}

int gk_npu_pack_conv2d_weights_f16(const uint16_t *W_oihw_f16,
                                   uint32_t Cout, uint32_t Cin, uint32_t KH, uint32_t KW,
                                   int apply_fwht, uint8_t *dst, uint32_t dst_bytes) {
    uint64_t k12 = (uint64_t)Cin * (uint64_t)KH;
    if (Cout == 0u || k12 == 0ULL || k12 > GK_NPU_MAX_PACK_K) return GK_BUILD_ERR_SHAPE;
    uint64_t k64 = k12 * (uint64_t)KW;
    if (k64 == 0ULL || k64 > GK_NPU_MAX_PACK_K) return GK_BUILD_ERR_SHAPE;
    return gk_npu_pack_weights_f16(W_oihw_f16, Cout, (uint32_t)k64, apply_fwht, dst, dst_bytes);
}
