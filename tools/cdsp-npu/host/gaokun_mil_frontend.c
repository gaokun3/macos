/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* L2 CoreML MIL + BLOBFILE ('weight.bin') Parser & Fail-Closed GKGR Lowering.
 * Zero-OOB bounded lexer/parser -> gaokun_npu_builder -> Hexagon v68 GKGR. */
#include "gaokun_mil_frontend.h"
#include "npu_fwht_w8a8.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>

#define GK_MIL_MAX_SYMS       256u
#define GK_MIL_MAX_ARGS       16u
#define GK_MIL_MAX_INLINE_VEC 64u
#define GK_MIL_MAX_DEPTH      16u
#define GK_MIL_TOK_MAX        128u

/* -------------------------------------------------------------------------
 * 1. Bounds-Checked Apple CoreML BLOBFILE ('weight.bin') Reader
 * ------------------------------------------------------------------------- */
int gk_mil_blob_read(const uint8_t *blob,
                     uint32_t blob_bytes,
                     uint64_t meta_offset,
                     uint32_t expected_dtype,
                     uint32_t expected_bytes,
                     const uint8_t **data_out) {
    if (!blob || !data_out) return GK_MIL_ERR_NULL;
    *data_out = NULL;
    if (blob_bytes < sizeof(gk_blob_storage_hdr_t)) return GK_MIL_ERR_BLOB;

    gk_blob_storage_hdr_t hdr;
    memcpy(&hdr, blob, sizeof(hdr));
    if (hdr.version != GK_BLOB_STORAGE_VERSION) return GK_MIL_ERR_BLOB;

    if (meta_offset < (uint64_t)sizeof(gk_blob_storage_hdr_t) ||
        meta_offset > (uint64_t)blob_bytes ||
        (uint64_t)blob_bytes - meta_offset < (uint64_t)sizeof(gk_blob_metadata_t)) {
        return GK_MIL_ERR_BLOB;
    }

    gk_blob_metadata_t meta;
    memcpy(&meta, blob + (size_t)meta_offset, sizeof(meta));
    if (meta.sentinel != GK_BLOB_METADATA_SENTINEL) return GK_MIL_ERR_BLOB;
    if (expected_dtype != 0u && meta.mil_dtype != expected_dtype) return GK_MIL_ERR_BLOB;
    if (meta.size_in_bytes != (uint64_t)expected_bytes) return GK_MIL_ERR_BLOB;
    if (meta.data_offset > (uint64_t)blob_bytes ||
        meta.size_in_bytes > (uint64_t)blob_bytes - meta.data_offset) {
        return GK_MIL_ERR_BLOB;
    }

    *data_out = blob + (size_t)meta.data_offset;
    return GK_MIL_OK;
}

/* -------------------------------------------------------------------------
 * 2. Bounded Lexer (No NUL Assumption, Strict Length & Depth Caps)
 * ------------------------------------------------------------------------- */
typedef enum {
    TOK_EOF = 0,
    TOK_IDENT,
    TOK_INT,
    TOK_FLOAT,
    TOK_STRING,
    TOK_LPAREN,
    TOK_RPAREN,
    TOK_LBRACK,
    TOK_RBRACK,
    TOK_LBRACE,
    TOK_RBRACE,
    TOK_LT,
    TOK_GT,
    TOK_COMMA,
    TOK_SEMI,
    TOK_EQ,
    TOK_ARROW,
    TOK_COLON,
    TOK_ERR,
} tok_kind_t;

typedef struct {
    tok_kind_t kind;
    char       text[GK_MIL_TOK_MAX];
    int64_t    ival;
    float      fval;
} mil_tok_t;

typedef struct {
    const char *src;
    uint32_t    len;
    uint32_t    pos;
    mil_tok_t   cur;
    int         has_cur;
} mil_lex_t;

static int is_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '%';
}

static int is_ident_char(char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9') || c == '.' || c == '/';
}

static void skip_ws_and_comments(mil_lex_t *lx) {
    while (lx->pos < lx->len) {
        char c = lx->src[lx->pos];
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') {
            ++lx->pos;
        } else if (c == '/' && lx->pos + 1u < lx->len && lx->src[lx->pos + 1u] == '/') {
            lx->pos += 2u;
            while (lx->pos < lx->len && lx->src[lx->pos] != '\n') ++lx->pos;
        } else {
            break;
        }
    }
}

static mil_tok_t lex_scan(mil_lex_t *lx) {
    mil_tok_t t;
    memset(&t, 0, sizeof(t));
    skip_ws_and_comments(lx);
    if (lx->pos >= lx->len) {
        t.kind = TOK_EOF;
        return t;
    }

    char c = lx->src[lx->pos];
    if (c == '(') { ++lx->pos; t.kind = TOK_LPAREN; return t; }
    if (c == ')') { ++lx->pos; t.kind = TOK_RPAREN; return t; }
    if (c == '[') { ++lx->pos; t.kind = TOK_LBRACK; return t; }
    if (c == ']') { ++lx->pos; t.kind = TOK_RBRACK; return t; }
    if (c == '{') { ++lx->pos; t.kind = TOK_LBRACE; return t; }
    if (c == '}') { ++lx->pos; t.kind = TOK_RBRACE; return t; }
    if (c == '<') { ++lx->pos; t.kind = TOK_LT; return t; }
    if (c == '>') { ++lx->pos; t.kind = TOK_GT; return t; }
    if (c == ',') { ++lx->pos; t.kind = TOK_COMMA; return t; }
    if (c == ';') { ++lx->pos; t.kind = TOK_SEMI; return t; }
    if (c == '=') { ++lx->pos; t.kind = TOK_EQ; return t; }
    if (c == ':') { ++lx->pos; t.kind = TOK_COLON; return t; }
    if (c == '-' && lx->pos + 1u < lx->len && lx->src[lx->pos + 1u] == '>') {
        lx->pos += 2u;
        t.kind = TOK_ARROW;
        return t;
    }

    if (c == '"') {
        ++lx->pos;
        uint32_t n = 0u;
        while (lx->pos < lx->len && lx->src[lx->pos] != '"') {
            char sc = lx->src[lx->pos++];
            if (sc == '\\') {
                if (lx->pos >= lx->len) { t.kind = TOK_ERR; return t; }
                sc = lx->src[lx->pos++];
            }
            if (n + 1u >= GK_MIL_TOK_MAX) { t.kind = TOK_ERR; return t; }
            t.text[n++] = sc;
        }
        if (lx->pos >= lx->len || lx->src[lx->pos] != '"') {
            t.kind = TOK_ERR;
            return t;
        }
        ++lx->pos;
        t.text[n] = '\0';
        t.kind = TOK_STRING;
        return t;
    }

    if ((c >= '0' && c <= '9') ||
        ((c == '-' || c == '+') && lx->pos + 1u < lx->len &&
         ((lx->src[lx->pos + 1u] >= '0' && lx->src[lx->pos + 1u] <= '9') ||
          lx->src[lx->pos + 1u] == '.'))) {
        uint32_t n = 0u;
        int is_float = 0;
        if (c == '-' || c == '+') t.text[n++] = lx->src[lx->pos++];
        while (lx->pos < lx->len) {
            char nc = lx->src[lx->pos];
            if ((nc >= '0' && nc <= '9') || nc == '.' || nc == 'e' || nc == 'E' ||
                ((nc == '+' || nc == '-') && n > 0u && (t.text[n - 1u] == 'e' || t.text[n - 1u] == 'E'))) {
                if (nc == '.' || nc == 'e' || nc == 'E') is_float = 1;
                if (n + 1u >= GK_MIL_TOK_MAX) { t.kind = TOK_ERR; return t; }
                t.text[n++] = nc;
                ++lx->pos;
            } else {
                break;
            }
        }
        t.text[n] = '\0';
        char *endp = NULL;
        errno = 0;
        if (is_float) {
            float fv = strtof(t.text, &endp);
            if (!endp || *endp != '\0' || errno == ERANGE || !gk_isfinite_f32(fv)) {
                t.kind = TOK_ERR;
                return t;
            }
            t.fval = fv;
            t.kind = TOK_FLOAT;
        } else {
            long long iv = strtoll(t.text, &endp, 10);
            if (!endp || *endp != '\0' || errno == ERANGE) {
                t.kind = TOK_ERR;
                return t;
            }
            t.ival = (int64_t)iv;
            t.fval = (float)iv;
            t.kind = TOK_INT;
        }
        return t;
    }

    if (is_ident_start(c)) {
        uint32_t n = 0u;
        while (lx->pos < lx->len && is_ident_char(lx->src[lx->pos])) {
            if (n + 1u >= GK_MIL_TOK_MAX) { t.kind = TOK_ERR; return t; }
            t.text[n++] = lx->src[lx->pos++];
        }
        t.text[n] = '\0';
        t.kind = TOK_IDENT;
        return t;
    }

    /* Unexpected character (e.g., '?' for dynamic shape) */
    t.text[0] = c;
    t.text[1] = '\0';
    ++lx->pos;
    t.kind = TOK_ERR;
    return t;
}

static const mil_tok_t *lx_peek(mil_lex_t *lx) {
    if (!lx->has_cur) {
        lx->cur = lex_scan(lx);
        lx->has_cur = 1;
    }
    return &lx->cur;
}

static mil_tok_t lx_next(mil_lex_t *lx) {
    if (lx->has_cur) {
        lx->has_cur = 0;
        return lx->cur;
    }
    return lex_scan(lx);
}

static int lx_expect(mil_lex_t *lx, tok_kind_t k) {
    mil_tok_t t = lx_next(lx);
    return t.kind == k;
}

/* -------------------------------------------------------------------------
 * 3. Symbol Table & Value Representation
 * ------------------------------------------------------------------------- */
typedef enum {
    MIL_DT_FP16 = 1,
    MIL_DT_FP32 = 2,
    MIL_DT_INT32 = 3,
    MIL_DT_BOOL = 4,
    MIL_DT_STRING = 5,
    MIL_DT_UINT64 = 6,
} mil_dtype_t;

typedef struct {
    mil_dtype_t dtype;
    uint16_t    rank;      /* 0 for scalar, 1..4 for tensor */
    uint32_t    raw_dims[4];
    uint32_t    dims4[4];  /* Right-aligned canonical 4D dims */
} mil_type_t;

typedef enum {
    VAL_NONE = 0,
    VAL_SYM_REF,
    VAL_BLOB,
    VAL_INTS,
    VAL_FLOATS,
    VAL_BOOL,
    VAL_STRING,
} mil_val_kind_t;

typedef struct {
    mil_val_kind_t kind;
    mil_type_t     type;
    char           str[GK_MIL_MAX_NAME]; /* sym name or string literal */
    uint64_t       blob_offset;
    uint32_t       n_elems;
    int64_t        ints[GK_MIL_MAX_INLINE_VEC];
    float          floats[GK_MIL_MAX_INLINE_VEC];
    int            bval;
} mil_val_t;

typedef struct {
    char       name[GK_MIL_MAX_NAME];
    mil_type_t type;
    int        is_const;
    int        is_input;
    mil_val_t  cval;       /* Valid when is_const != 0 */
    int32_t    tid;        /* Builder tensor ID (-1 if lazy const not yet materialized) */
    uint32_t   ext_idx;    /* Valid for inputs */
} mil_sym_t;

typedef struct {
    char      key[GK_MIL_MAX_NAME];
    mil_val_t val;
} mil_arg_t;

typedef struct {
    mil_lex_t            lx;
    const uint8_t       *blob;
    uint32_t             blob_bytes;
    int                  use_hmx_fwht;
    uint8_t             *w_arena;
    uint32_t             w_cap;
    uint32_t             w_used;
    gk_npu_builder_t     builder;
    uint32_t             n_syms;
    mil_sym_t            syms[GK_MIL_MAX_SYMS];
    uint32_t             n_inputs;
    uint32_t             input_sym_idx[GK_MIL_MAX_IO];
    char                 err_detail[GK_MIL_MAX_NAME];
} mil_compiler_t;

static void set_err_detail(mil_compiler_t *mc, const char *s) {
    if (!mc || !s) return;
    size_t n = strlen(s);
    if (n >= GK_MIL_MAX_NAME) n = GK_MIL_MAX_NAME - 1u;
    memcpy(mc->err_detail, s, n);
    mc->err_detail[n] = '\0';
}

static uint16_t mil_to_gk_dtype(mil_dtype_t dt) {
    if (dt == MIL_DT_FP16) return GK_DTYPE_FP16;
    if (dt == MIL_DT_FP32) return GK_DTYPE_FP32;
    if (dt == MIL_DT_INT32) return GK_DTYPE_INT32;
    return 0xFFFFu;
}

static uint32_t mil_to_blob_dtype(mil_dtype_t dt) {
    if (dt == MIL_DT_FP16) return GK_BLOB_DTYPE_FP16;
    if (dt == MIL_DT_FP32) return GK_BLOB_DTYPE_FP32;
    if (dt == MIL_DT_INT32) return GK_BLOB_DTYPE_INT32;
    return 0u;
}

static int parse_dtype_name(const char *s, mil_dtype_t *out) {
    if (strcmp(s, "fp16") == 0) { *out = MIL_DT_FP16; return 1; }
    if (strcmp(s, "fp32") == 0) { *out = MIL_DT_FP32; return 1; }
    if (strcmp(s, "int32") == 0) { *out = MIL_DT_INT32; return 1; }
    if (strcmp(s, "bool") == 0) { *out = MIL_DT_BOOL; return 1; }
    if (strcmp(s, "string") == 0) { *out = MIL_DT_STRING; return 1; }
    if (strcmp(s, "uint64") == 0) { *out = MIL_DT_UINT64; return 1; }
    return 0;
}

static int canonicalize_dims4(mil_type_t *ty) {
    ty->dims4[0] = 1u; ty->dims4[1] = 1u; ty->dims4[2] = 1u; ty->dims4[3] = 1u;
    if (ty->rank == 0u) return 1;
    if (ty->rank > 4u) return 0;
    uint32_t shift = 4u - ty->rank;
    uint64_t numel = 1ULL;
    for (uint32_t i = 0u; i < ty->rank; ++i) {
        if (ty->raw_dims[i] == 0u) return 0;
        numel *= (uint64_t)ty->raw_dims[i];
        if (numel > 0xFFFFFFFFULL) return 0;
        ty->dims4[shift + i] = ty->raw_dims[i];
    }
    return 1;
}

static uint64_t type_numel(const mil_type_t *ty) {
    return (uint64_t)ty->dims4[0] * (uint64_t)ty->dims4[1] *
           (uint64_t)ty->dims4[2] * (uint64_t)ty->dims4[3];
}

static int sym_find(const mil_compiler_t *mc, const char *name) {
    for (uint32_t i = 0u; i < mc->n_syms; ++i) {
        if (strcmp(mc->syms[i].name, name) == 0) return (int)i;
    }
    return -1;
}

static int sym_add(mil_compiler_t *mc, const char *name, const mil_type_t *ty) {
    if (mc->n_syms >= GK_MIL_MAX_SYMS) return GK_MIL_ERR_LIMIT;
    if (strlen(name) >= GK_MIL_MAX_NAME) return GK_MIL_ERR_SYNTAX;
    if (sym_find(mc, name) >= 0) return GK_MIL_ERR_SYNTAX;
    uint32_t idx = mc->n_syms++;
    mil_sym_t *s = &mc->syms[idx];
    memset(s, 0, sizeof(*s));
    memcpy(s->name, name, strlen(name) + 1u);
    s->type = *ty;
    s->tid = -1;
    return (int)idx;
}

/* Allocate 64-byte aligned bytes in EXT_BUF[0] weight arena */
static int arena_alloc(mil_compiler_t *mc, uint32_t bytes, uint32_t *off_out) {
    uint64_t off = ((uint64_t)mc->w_used + 63ULL) & ~63ULL;
    if (off + (uint64_t)bytes > (uint64_t)mc->w_cap || off + (uint64_t)bytes > 0xFFFFFFFFULL)
        return GK_MIL_ERR_BUF_SMALL;
    *off_out = (uint32_t)off;
    mc->w_used = (uint32_t)(off + (uint64_t)bytes);
    return GK_MIL_OK;
}

/* Materialize a const symbol into EXT_BUF[0] as a regular FP32/FP16 tensor */
static int materialize_const_tensor(mil_compiler_t *mc, mil_sym_t *sym, int32_t *tid_out) {
    if (sym->tid >= 0) {
        *tid_out = sym->tid;
        return GK_MIL_OK;
    }
    if (!sym->is_const) return GK_MIL_ERR_SYNTAX;
    uint16_t gk_dt = mil_to_gk_dtype(sym->type.dtype);
    if (gk_dt != GK_DTYPE_FP16 && gk_dt != GK_DTYPE_FP32) return GK_MIL_ERR_UNSUPPORTED_DTYPE;
    uint32_t eb = gk_npu_dtype_elem_bytes(gk_dt);
    uint64_t numel = type_numel(&sym->type);
    if (numel == 0ULL || numel * (uint64_t)eb > 0xFFFFFFFFULL) return GK_MIL_ERR_SHAPE;
    uint32_t nbytes = (uint32_t)(numel * (uint64_t)eb);

    uint32_t off = 0u;
    int rc = arena_alloc(mc, nbytes, &off);
    if (rc != GK_MIL_OK) return rc;

    if (sym->cval.kind == VAL_BLOB) {
        const uint8_t *raw = NULL;
        rc = gk_mil_blob_read(mc->blob, mc->blob_bytes, sym->cval.blob_offset,
                              mil_to_blob_dtype(sym->type.dtype), nbytes, &raw);
        if (rc != GK_MIL_OK) return rc;
        if (gk_dt == GK_DTYPE_FP32) {
            for (uint64_t i = 0ULL; i < numel; ++i) {
                float v = 0.0f;
                memcpy(&v, raw + i * 4u, 4u);
                if (!gk_isfinite_f32(v)) return GK_MIL_ERR_BLOB;
            }
        } else {
            for (uint64_t i = 0ULL; i < numel; ++i) {
                uint16_t h = 0u;
                memcpy(&h, raw + i * 2u, 2u);
                if ((h & 0x7C00u) == 0x7C00u) return GK_MIL_ERR_BLOB;
            }
        }
        memcpy(mc->w_arena + off, raw, nbytes);
    } else if (sym->cval.kind == VAL_FLOATS || sym->cval.kind == VAL_INTS) {
        if ((uint64_t)sym->cval.n_elems != numel) return GK_MIL_ERR_SHAPE;
        for (uint32_t i = 0u; i < sym->cval.n_elems; ++i) {
            float v = (sym->cval.kind == VAL_FLOATS) ? sym->cval.floats[i] : (float)sym->cval.ints[i];
            if (!gk_isfinite_f32(v)) return GK_MIL_ERR_SYNTAX;
            if (gk_dt == GK_DTYPE_FP32) {
                memcpy(mc->w_arena + off + i * 4u, &v, 4u);
            } else {
                uint16_t h = gk_f32_to_f16(v);
                memcpy(mc->w_arena + off + i * 2u, &h, 2u);
            }
        }
    } else {
        return GK_MIL_ERR_SYNTAX;
    }

    int32_t tid = gk_npu_b_add_ext(&mc->builder, gk_dt, 0u, off, nbytes,
                                   sym->type.dims4[0], sym->type.dims4[1],
                                   sym->type.dims4[2], sym->type.dims4[3]);
    if (tid < 0) return GK_MIL_ERR_BUILD;
    sym->tid = tid;
    *tid_out = tid;
    return GK_MIL_OK;
}

/* Pack a static const FP32/FP16 weight into HMX_V68_S8_CROUTON inside EXT_BUF[0] */
static int materialize_crouton_weight(mil_compiler_t *mc,
                                      const mil_sym_t *sym,
                                      uint32_t N, uint32_t K,
                                      uint32_t d0, uint32_t d1, uint32_t d2, uint32_t d3,
                                      int32_t *tid_out) {
    if (!sym->is_const) return GK_MIL_ERR_SHAPE;
    uint16_t gk_dt = mil_to_gk_dtype(sym->type.dtype);
    if (gk_dt != GK_DTYPE_FP16 && gk_dt != GK_DTYPE_FP32) return GK_MIL_ERR_UNSUPPORTED_DTYPE;
    if (K == 0u || K > GK_NPU_MAX_PACK_K || N == 0u) return GK_MIL_ERR_SHAPE;

    uint32_t packed_sz = gk_npu_fwht_s8_packed_bytes(N, K);
    if (packed_sz == 0u) return GK_MIL_ERR_SHAPE;
    uint32_t off = 0u;
    int rc = arena_alloc(mc, packed_sz, &off);
    if (rc != GK_MIL_OK) return rc;

    uint32_t raw_eb = gk_npu_dtype_elem_bytes(gk_dt);
    uint64_t raw_bytes64 = (uint64_t)N * (uint64_t)K * (uint64_t)raw_eb;
    if (raw_bytes64 > 0xFFFFFFFFULL) return GK_MIL_ERR_SHAPE;

    if (sym->cval.kind == VAL_BLOB) {
        const uint8_t *raw = NULL;
        rc = gk_mil_blob_read(mc->blob, mc->blob_bytes, sym->cval.blob_offset,
                              mil_to_blob_dtype(sym->type.dtype), (uint32_t)raw_bytes64, &raw);
        if (rc != GK_MIL_OK) return rc;
        /* Copy into aligned temp only if raw is not naturally aligned for float/uint16 */
        if (gk_dt == GK_DTYPE_FP32) {
            if (((uintptr_t)raw & 3u) == 0u) {
                rc = gk_npu_pack_weights_f32((const float *)raw, N, K, 1, mc->w_arena + off, packed_sz);
            } else {
                float *tmp = (float *)malloc((size_t)raw_bytes64);
                if (!tmp) return GK_MIL_ERR_LIMIT;
                memcpy(tmp, raw, (size_t)raw_bytes64);
                rc = gk_npu_pack_weights_f32(tmp, N, K, 1, mc->w_arena + off, packed_sz);
                free(tmp);
            }
        } else {
            if (((uintptr_t)raw & 1u) == 0u) {
                rc = gk_npu_pack_weights_f16((const uint16_t *)raw, N, K, 1, mc->w_arena + off, packed_sz);
            } else {
                uint16_t *tmp = (uint16_t *)malloc((size_t)raw_bytes64);
                if (!tmp) return GK_MIL_ERR_LIMIT;
                memcpy(tmp, raw, (size_t)raw_bytes64);
                rc = gk_npu_pack_weights_f16(tmp, N, K, 1, mc->w_arena + off, packed_sz);
                free(tmp);
            }
        }
        if (rc != GK_BUILD_OK) return GK_MIL_ERR_BLOB;
    } else if (sym->cval.kind == VAL_FLOATS && (uint64_t)sym->cval.n_elems == (uint64_t)N * (uint64_t)K) {
        if (gk_npu_pack_weights_f32(sym->cval.floats, N, K, 1, mc->w_arena + off, packed_sz) != GK_BUILD_OK)
            return GK_MIL_ERR_BLOB;
    } else {
        return GK_MIL_ERR_SHAPE;
    }

    int32_t tid = gk_npu_b_add_ext(&mc->builder, GK_DTYPE_HMX_V68_S8_CROUTON, 0u,
                                   off, packed_sz, d0, d1, d2, d3);
    if (tid < 0) return GK_MIL_ERR_BUILD;
    *tid_out = tid;
    return GK_MIL_OK;
}

/* -------------------------------------------------------------------------
 * 4. Recursive-Descent CoreML MIL Type & Expression Parsers (Depth-Bounded)
 * ------------------------------------------------------------------------- */
static int skip_balanced(mil_lex_t *lx, tok_kind_t open_k, tok_kind_t close_k, uint32_t depth) {
    if (depth > GK_MIL_MAX_DEPTH) return GK_MIL_ERR_SYNTAX;
    if (!lx_expect(lx, open_k)) return GK_MIL_ERR_SYNTAX;
    while (1) {
        const mil_tok_t *p = lx_peek(lx);
        if (p->kind == TOK_EOF || p->kind == TOK_ERR) return GK_MIL_ERR_SYNTAX;
        if (p->kind == close_k) { (void)lx_next(lx); return GK_MIL_OK; }
        if (p->kind == TOK_LPAREN) {
            int rc = skip_balanced(lx, TOK_LPAREN, TOK_RPAREN, depth + 1u);
            if (rc != GK_MIL_OK) return rc;
        } else if (p->kind == TOK_LBRACK) {
            int rc = skip_balanced(lx, TOK_LBRACK, TOK_RBRACK, depth + 1u);
            if (rc != GK_MIL_OK) return rc;
        } else if (p->kind == TOK_LBRACE) {
            int rc = skip_balanced(lx, TOK_LBRACE, TOK_RBRACE, depth + 1u);
            if (rc != GK_MIL_OK) return rc;
        } else {
            (void)lx_next(lx);
        }
    }
}

/* Parse MIL type: `tensor<fp16, [1, 3, 224, 224]>` or scalar `int32`/`fp16`/`fp32`/`bool`/`string` */
static int parse_mil_type(mil_compiler_t *mc, mil_type_t *out) {
    memset(out, 0, sizeof(*out));
    mil_tok_t t = lx_next(&mc->lx);
    if (t.kind != TOK_IDENT) return GK_MIL_ERR_SYNTAX;

    if (strcmp(t.text, "tensor") == 0) {
        if (!lx_expect(&mc->lx, TOK_LT)) return GK_MIL_ERR_SYNTAX;
        mil_tok_t dt = lx_next(&mc->lx);
        if (dt.kind != TOK_IDENT) return GK_MIL_ERR_SYNTAX;
        if (!parse_dtype_name(dt.text, &out->dtype)) {
            set_err_detail(mc, dt.text);
            return GK_MIL_ERR_UNSUPPORTED_DTYPE;
        }
        if (!lx_expect(&mc->lx, TOK_COMMA)) return GK_MIL_ERR_SYNTAX;
        if (!lx_expect(&mc->lx, TOK_LBRACK)) return GK_MIL_ERR_SYNTAX;
        uint32_t rank = 0u;
        if (lx_peek(&mc->lx)->kind != TOK_RBRACK) {
            while (1) {
                mil_tok_t d = lx_next(&mc->lx);
                if (d.kind == TOK_IDENT || (d.kind == TOK_ERR && d.text[0] == '?')) {
                    /* Symbolic/dynamic dimension like is0 or ? -> MLComputePlan fallback! */
                    set_err_detail(mc, d.text);
                    return GK_MIL_ERR_DYNAMIC_SHAPE;
                }
                if (d.kind != TOK_INT) return GK_MIL_ERR_SYNTAX;
                if (d.ival <= 0 || d.ival > 0x7FFFFFFFLL) {
                    set_err_detail(mc, "non_positive_dim");
                    return GK_MIL_ERR_DYNAMIC_SHAPE;
                }
                if (rank >= 4u) {
                    set_err_detail(mc, "rank_gt_4");
                    return GK_MIL_ERR_DYNAMIC_SHAPE;
                }
                out->raw_dims[rank++] = (uint32_t)d.ival;
                if (lx_peek(&mc->lx)->kind == TOK_COMMA) { (void)lx_next(&mc->lx); continue; }
                break;
            }
        }
        if (!lx_expect(&mc->lx, TOK_RBRACK)) return GK_MIL_ERR_SYNTAX;
        if (!lx_expect(&mc->lx, TOK_GT)) return GK_MIL_ERR_SYNTAX;
        out->rank = (uint16_t)rank;
        if (!canonicalize_dims4(out)) return GK_MIL_ERR_SHAPE;
        return GK_MIL_OK;
    }

    if (strcmp(t.text, "pixel_buffer") == 0) {
        set_err_detail(mc, "pixel_buffer");
        return GK_MIL_ERR_UNSUPPORTED_OP;
    }

    if (!parse_dtype_name(t.text, &out->dtype)) {
        set_err_detail(mc, t.text);
        return GK_MIL_ERR_UNSUPPORTED_DTYPE;
    }
    out->rank = 0u;
    (void)canonicalize_dims4(out);
    return GK_MIL_OK;
}

static int parse_val(mil_compiler_t *mc, mil_val_t *out, uint32_t depth);

static int parse_array_literal(mil_compiler_t *mc, mil_val_t *out, uint32_t depth) {
    if (depth > GK_MIL_MAX_DEPTH) return GK_MIL_ERR_SYNTAX;
    if (!lx_expect(&mc->lx, TOK_LBRACK)) return GK_MIL_ERR_SYNTAX;
    int saw_float = 0;
    while (lx_peek(&mc->lx)->kind != TOK_RBRACK) {
        if (lx_peek(&mc->lx)->kind == TOK_LBRACK) {
            /* Nested 2D/3D/4D inline literal array: flatten deterministically */
            int rc = parse_array_literal(mc, out, depth + 1u);
            if (rc != GK_MIL_OK) return rc;
            if (out->kind == VAL_FLOATS) saw_float = 1;
        } else {
            mil_tok_t v = lx_next(&mc->lx);
            if (out->n_elems >= GK_MIL_MAX_INLINE_VEC) return GK_MIL_ERR_LIMIT;
            if (v.kind == TOK_INT) {
                out->ints[out->n_elems] = v.ival;
                out->floats[out->n_elems] = (float)v.ival;
                ++out->n_elems;
            } else if (v.kind == TOK_FLOAT) {
                saw_float = 1;
                out->ints[out->n_elems] = 0;
                out->floats[out->n_elems] = v.fval;
                ++out->n_elems;
            } else {
                return GK_MIL_ERR_SYNTAX;
            }
        }
        if (lx_peek(&mc->lx)->kind == TOK_COMMA) (void)lx_next(&mc->lx);
        else break;
    }
    if (!lx_expect(&mc->lx, TOK_RBRACK)) return GK_MIL_ERR_SYNTAX;
    if (out->kind != VAL_FLOATS) out->kind = saw_float ? VAL_FLOATS : VAL_INTS;
    return GK_MIL_OK;
}

static int parse_blobfile_expr(mil_compiler_t *mc, mil_val_t *out, uint32_t depth) {
    if (depth > GK_MIL_MAX_DEPTH) return GK_MIL_ERR_SYNTAX;
    if (!lx_expect(&mc->lx, TOK_LPAREN)) return GK_MIL_ERR_SYNTAX;
    int got_offset = 0;
    while (lx_peek(&mc->lx)->kind != TOK_RPAREN) {
        mil_tok_t k = lx_next(&mc->lx);
        if (k.kind != TOK_IDENT || !lx_expect(&mc->lx, TOK_EQ)) return GK_MIL_ERR_SYNTAX;
        mil_val_t v;
        int rc = parse_val(mc, &v, depth + 1u);
        if (rc != GK_MIL_OK) return rc;
        if (strcmp(k.text, "offset") == 0) {
            if (v.kind != VAL_INTS || v.n_elems != 1u || v.ints[0] < 0)
                return GK_MIL_ERR_BLOB;
            out->blob_offset = (uint64_t)v.ints[0];
            got_offset = 1;
        }
        if (lx_peek(&mc->lx)->kind == TOK_COMMA) (void)lx_next(&mc->lx);
        else break;
    }
    if (!lx_expect(&mc->lx, TOK_RPAREN)) return GK_MIL_ERR_SYNTAX;
    if (!got_offset) return GK_MIL_ERR_BLOB;
    out->kind = VAL_BLOB;
    return GK_MIL_OK;
}

static int parse_val(mil_compiler_t *mc, mil_val_t *out, uint32_t depth) {
    memset(out, 0, sizeof(*out));
    if (depth > GK_MIL_MAX_DEPTH) return GK_MIL_ERR_SYNTAX;
    const mil_tok_t *p = lx_peek(&mc->lx);

    if (p->kind == TOK_INT) {
        mil_tok_t t = lx_next(&mc->lx);
        out->kind = VAL_INTS;
        out->n_elems = 1u;
        out->ints[0] = t.ival;
        out->floats[0] = (float)t.ival;
        return GK_MIL_OK;
    }
    if (p->kind == TOK_FLOAT) {
        mil_tok_t t = lx_next(&mc->lx);
        out->kind = VAL_FLOATS;
        out->n_elems = 1u;
        out->floats[0] = t.fval;
        return GK_MIL_OK;
    }
    if (p->kind == TOK_STRING) {
        mil_tok_t t = lx_next(&mc->lx);
        out->kind = VAL_STRING;
        if (strlen(t.text) >= GK_MIL_MAX_NAME) return GK_MIL_ERR_SYNTAX;
        memcpy(out->str, t.text, strlen(t.text) + 1u);
        return GK_MIL_OK;
    }
    if (p->kind == TOK_LBRACK) {
        return parse_array_literal(mc, out, depth + 1u);
    }
    if (p->kind != TOK_IDENT) return GK_MIL_ERR_SYNTAX;

    /* Typed tensor constructor: `tensor<fp16, [128, 64]>(BLOBFILE(...) | [...])` */
    if (strcmp(p->text, "tensor") == 0) {
        mil_type_t ty;
        int rc = parse_mil_type(mc, &ty);
        if (rc != GK_MIL_OK) return rc;
        if (!lx_expect(&mc->lx, TOK_LPAREN)) return GK_MIL_ERR_SYNTAX;
        if (lx_peek(&mc->lx)->kind == TOK_IDENT && strcmp(lx_peek(&mc->lx)->text, "BLOBFILE") == 0) {
            (void)lx_next(&mc->lx);
            rc = parse_blobfile_expr(mc, out, depth + 1u);
        } else {
            rc = parse_val(mc, out, depth + 1u);
        }
        if (rc != GK_MIL_OK) return rc;
        if (!lx_expect(&mc->lx, TOK_RPAREN)) return GK_MIL_ERR_SYNTAX;
        out->type = ty;
        if ((ty.dtype == MIL_DT_FP16 || ty.dtype == MIL_DT_FP32) && out->kind == VAL_INTS) {
            out->kind = VAL_FLOATS;
        }
        return GK_MIL_OK;
    }

    mil_tok_t id = lx_next(&mc->lx);
    if (strcmp(id.text, "true") == 0) { out->kind = VAL_BOOL; out->bval = 1; return GK_MIL_OK; }
    if (strcmp(id.text, "false") == 0) { out->kind = VAL_BOOL; out->bval = 0; return GK_MIL_OK; }

    /* Typed scalar constructors: string("..."), uint64(64), int32(1), fp16(1e-5), fp32(1e-5), bool(true) */
    mil_dtype_t sdt;
    if (parse_dtype_name(id.text, &sdt) && lx_peek(&mc->lx)->kind == TOK_LPAREN) {
        (void)lx_next(&mc->lx);
        int rc = parse_val(mc, out, depth + 1u);
        if (rc != GK_MIL_OK) return rc;
        if (!lx_expect(&mc->lx, TOK_RPAREN)) return GK_MIL_ERR_SYNTAX;
        out->type.dtype = sdt;
        if ((sdt == MIL_DT_FP16 || sdt == MIL_DT_FP32) && out->kind == VAL_INTS) {
            out->kind = VAL_FLOATS;
        }
        return GK_MIL_OK;
    }

    /* Symbol reference */
    if (strlen(id.text) >= GK_MIL_MAX_NAME) return GK_MIL_ERR_SYNTAX;
    out->kind = VAL_SYM_REF;
    memcpy(out->str, id.text, strlen(id.text) + 1u);
    return GK_MIL_OK;
}

static int parse_kv_list(mil_compiler_t *mc,
                         tok_kind_t open_k, tok_kind_t close_k,
                         mil_arg_t *args, uint32_t *n_args) {
    *n_args = 0u;
    if (!lx_expect(&mc->lx, open_k)) return GK_MIL_ERR_SYNTAX;
    while (lx_peek(&mc->lx)->kind != close_k) {
        mil_tok_t k = lx_next(&mc->lx);
        if (k.kind != TOK_IDENT || !lx_expect(&mc->lx, TOK_EQ)) return GK_MIL_ERR_SYNTAX;
        if (*n_args >= GK_MIL_MAX_ARGS) return GK_MIL_ERR_LIMIT;
        if (strlen(k.text) >= GK_MIL_MAX_NAME) return GK_MIL_ERR_SYNTAX;
        mil_arg_t *a = &args[*n_args];
        memset(a, 0, sizeof(*a));
        memcpy(a->key, k.text, strlen(k.text) + 1u);
        int rc = parse_val(mc, &a->val, 0u);
        if (rc != GK_MIL_OK) return rc;
        ++(*n_args);
        if (lx_peek(&mc->lx)->kind == TOK_COMMA) (void)lx_next(&mc->lx);
        else break;
    }
    if (!lx_expect(&mc->lx, close_k)) return GK_MIL_ERR_SYNTAX;
    return GK_MIL_OK;
}

static const mil_val_t *find_arg(const mil_arg_t *args, uint32_t n_args, const char *key) {
    for (uint32_t i = 0u; i < n_args; ++i) {
        if (strcmp(args[i].key, key) == 0) return &args[i].val;
    }
    return NULL;
}

/* Resolve an argument value through const symbol reference if applicable */
static const mil_val_t *resolve_const_arg(const mil_compiler_t *mc, const mil_val_t *v) {
    if (!v) return NULL;
    if (v->kind == VAL_SYM_REF) {
        int idx = sym_find(mc, v->str);
        if (idx >= 0 && mc->syms[idx].is_const) return &mc->syms[idx].cval;
    }
    return v;
}

static int decode_int_vec_val(const mil_compiler_t *mc, const mil_val_t *v,
                              uint32_t max_len, int64_t *out, uint32_t *len_out) {
    if (!v) return GK_MIL_ERR_SHAPE;
    if (v->kind == VAL_INTS) {
        if (v->n_elems == 0u || v->n_elems > max_len) return GK_MIL_ERR_SHAPE;
        for (uint32_t i = 0u; i < v->n_elems; ++i) out[i] = v->ints[i];
        *len_out = v->n_elems;
        return GK_MIL_OK;
    }
    if (v->kind == VAL_BLOB) {
        if (v->type.dtype != MIL_DT_INT32) return GK_MIL_ERR_BLOB;
        uint64_t numel = type_numel(&v->type);
        if (numel == 0ULL || numel > (uint64_t)max_len) return GK_MIL_ERR_SHAPE;
        const uint8_t *raw = NULL;
        int rc = gk_mil_blob_read(mc->blob, mc->blob_bytes, v->blob_offset,
                                  GK_BLOB_DTYPE_INT32, (uint32_t)(numel * 4ULL), &raw);
        if (rc != GK_MIL_OK) return rc;
        for (uint32_t i = 0u; i < (uint32_t)numel; ++i) {
            int32_t iv = 0;
            memcpy(&iv, raw + (size_t)i * 4u, 4u);
            out[i] = (int64_t)iv;
        }
        *len_out = (uint32_t)numel;
        return GK_MIL_OK;
    }
    return GK_MIL_ERR_SHAPE;
}

static int resolve_int_arg(const mil_compiler_t *mc, const mil_arg_t *args, uint32_t n_args,
                           const char *key, int64_t def_val, int64_t *out) {
    const mil_val_t *v = resolve_const_arg(mc, find_arg(args, n_args, key));
    if (!v) { *out = def_val; return GK_MIL_OK; }
    int64_t tmp = 0;
    uint32_t n = 0u;
    int rc = decode_int_vec_val(mc, v, 1u, &tmp, &n);
    if (rc != GK_MIL_OK) return rc;
    if (n != 1u) return GK_MIL_ERR_SHAPE;
    *out = tmp;
    return GK_MIL_OK;
}

static int resolve_bool_arg(const mil_compiler_t *mc, const mil_arg_t *args, uint32_t n_args,
                            const char *key, int def_val, int *out) {
    const mil_val_t *v = resolve_const_arg(mc, find_arg(args, n_args, key));
    if (!v) { *out = def_val; return GK_MIL_OK; }
    if (v->kind == VAL_BOOL) { *out = v->bval; return GK_MIL_OK; }
    return GK_MIL_ERR_SHAPE;
}

static int resolve_float_arg(const mil_compiler_t *mc, const mil_arg_t *args, uint32_t n_args,
                             const char *key, float def_val, float *out) {
    const mil_val_t *v = resolve_const_arg(mc, find_arg(args, n_args, key));
    if (!v) { *out = def_val; return GK_MIL_OK; }
    if ((v->kind == VAL_FLOATS || v->kind == VAL_INTS) && v->n_elems == 1u) {
        float fv = (v->kind == VAL_FLOATS) ? v->floats[0] : (float)v->ints[0];
        if (!gk_isfinite_f32(fv)) return GK_MIL_ERR_SHAPE;
        *out = fv;
        return GK_MIL_OK;
    }
    return GK_MIL_ERR_SHAPE;
}

static int resolve_int_vec_arg(const mil_compiler_t *mc, const mil_arg_t *args, uint32_t n_args,
                               const char *key, uint32_t expected_len,
                               int64_t *out, int *found_out) {
    const mil_val_t *v = resolve_const_arg(mc, find_arg(args, n_args, key));
    if (!v) { *found_out = 0; return GK_MIL_OK; }
    uint32_t n = 0u;
    int rc = decode_int_vec_val(mc, v, expected_len, out, &n);
    if (rc != GK_MIL_OK) return rc;
    if (n != expected_len) return GK_MIL_ERR_SHAPE;
    *found_out = 1;
    return GK_MIL_OK;
}

/* Resolve a tensor argument by symbol name, materializing consts into EXT_BUF[0] on demand */
static int resolve_tensor_arg(mil_compiler_t *mc, const mil_arg_t *args, uint32_t n_args,
                              const char *key, int required,
                              mil_sym_t **sym_out, int32_t *tid_out) {
    *sym_out = NULL;
    *tid_out = (int32_t)GK_NPU_TENSOR_NONE;
    const mil_val_t *v = find_arg(args, n_args, key);
    if (!v) return required ? GK_MIL_ERR_SYNTAX : GK_MIL_OK;
    if (v->kind != VAL_SYM_REF) return GK_MIL_ERR_SYNTAX;
    int idx = sym_find(mc, v->str);
    if (idx < 0) return GK_MIL_ERR_SYNTAX;
    mil_sym_t *s = &mc->syms[idx];
    int32_t tid = s->tid;
    if (tid < 0) {
        int rc = materialize_const_tensor(mc, s, &tid);
        if (rc != GK_MIL_OK) return rc;
    }
    *sym_out = s;
    *tid_out = tid;
    return GK_MIL_OK;
}

/* -------------------------------------------------------------------------
 * 5. MIL Op Lowering -> gaokun_npu_builder (Strict Fail-Closed)
 * ------------------------------------------------------------------------- */
static int alloc_vtcm_out(mil_compiler_t *mc, mil_sym_t *out_sym, uint16_t *tid_out) {
    uint16_t dt = mil_to_gk_dtype(out_sym->type.dtype);
    if (dt != GK_DTYPE_FP16 && dt != GK_DTYPE_FP32) return GK_MIL_ERR_UNSUPPORTED_DTYPE;
    int32_t tid = gk_npu_b_add_vtcm(&mc->builder, dt,
                                    out_sym->type.dims4[0], out_sym->type.dims4[1],
                                    out_sym->type.dims4[2], out_sym->type.dims4[3]);
    if (tid < 0) return GK_MIL_ERR_BUILD;
    out_sym->tid = tid;
    *tid_out = (uint16_t)tid;
    return GK_MIL_OK;
}

static int lower_op(mil_compiler_t *mc,
                    const char *op_name,
                    mil_sym_t *out_sym,
                    const mil_arg_t *args, uint32_t n_args,
                    const mil_arg_t *attrs, uint32_t n_attrs) {
    /* 1. const() — stored lazily; weights packed directly on consumption */
    if (strcmp(op_name, "const") == 0) {
        const mil_val_t *val = find_arg(attrs, n_attrs, "val");
        if (!val) val = find_arg(args, n_args, "val");
        if (!val) return GK_MIL_ERR_SYNTAX;
        if (val->kind == VAL_BLOB) {
            if (val->type.dtype != out_sym->type.dtype ||
                val->type.rank != out_sym->type.rank ||
                memcmp(val->type.dims4, out_sym->type.dims4, sizeof(val->type.dims4)) != 0)
                return GK_MIL_ERR_SHAPE;
        }
        out_sym->is_const = 1;
        out_sym->cval = *val;
        return GK_MIL_OK;
    }

    /* Explicit fail-closed rejection for control flow */
    if (strcmp(op_name, "cond") == 0 || strcmp(op_name, "while_loop") == 0) {
        set_err_detail(mc, op_name);
        return GK_MIL_ERR_UNSUPPORTED_OP;
    }

    /* 2. linear(x, weight, [bias]) */
    if (strcmp(op_name, "linear") == 0) {
        mil_sym_t *sx = NULL, *sb = NULL;
        int32_t tx = -1, tb = (int32_t)GK_NPU_TENSOR_NONE;
        int rc = resolve_tensor_arg(mc, args, n_args, "x", 1, &sx, &tx);
        if (rc != GK_MIL_OK) return rc;
        rc = resolve_tensor_arg(mc, args, n_args, "bias", 0, &sb, &tb);
        if (rc != GK_MIL_OK) return rc;

        const mil_val_t *wv = find_arg(args, n_args, "weight");
        if (!wv || wv->kind != VAL_SYM_REF) return GK_MIL_ERR_SYNTAX;
        int widx = sym_find(mc, wv->str);
        if (widx < 0) return GK_MIL_ERR_SYNTAX;
        mil_sym_t *sw = &mc->syms[widx];
        if (sx->type.rank == 0u || out_sym->type.rank == 0u || sw->type.rank != 2u)
            return GK_MIL_ERR_SHAPE;
        const uint32_t N = sw->type.raw_dims[0], K = sw->type.raw_dims[1];
        if (sx->type.dims4[3] != K || out_sym->type.dims4[3] != N) return GK_MIL_ERR_SHAPE;
        if (sx->type.dims4[0] * sx->type.dims4[1] * sx->type.dims4[2] !=
            out_sym->type.dims4[0] * out_sym->type.dims4[1] * out_sym->type.dims4[2])
            return GK_MIL_ERR_SHAPE;
        if (sb && type_numel(&sb->type) != (uint64_t)N) return GK_MIL_ERR_SHAPE;

        uint16_t ty = 0u;
        rc = alloc_vtcm_out(mc, out_sym, &ty);
        if (rc != GK_MIL_OK) return rc;

        if (mc->use_hmx_fwht && sw->is_const && K <= GK_NPU_MAX_PACK_K) {
            int32_t tw = -1;
            rc = materialize_crouton_weight(mc, sw, N, K, N, K, 1u, 1u, &tw);
            if (rc != GK_MIL_OK) return rc;
            if (gk_npu_b_gemm_fwht(&mc->builder, (uint16_t)tx, (uint16_t)tw,
                                   (uint16_t)tb, ty, GK_ACT_NONE) < 0)
                return GK_MIL_ERR_BUILD;
        } else {
            int32_t tw = -1;
            if (sw->tid >= 0) tw = sw->tid;
            else {
                rc = materialize_const_tensor(mc, sw, &tw);
                if (rc != GK_MIL_OK) return rc;
            }
            if (gk_npu_b_gemm_hvx(&mc->builder, (uint16_t)tx, (uint16_t)tw,
                                  (uint16_t)tb, ty, /*trans_b=*/1, GK_ACT_NONE) < 0)
                return GK_MIL_ERR_BUILD;
        }
        return GK_MIL_OK;
    }

    /* 3. matmul(x, y, [transpose_x=false], [transpose_y=false]) */
    if (strcmp(op_name, "matmul") == 0) {
        int tx_flag = 0, ty_flag = 0;
        int rc = resolve_bool_arg(mc, args, n_args, "transpose_x", 0, &tx_flag);
        if (rc != GK_MIL_OK) return rc;
        rc = resolve_bool_arg(mc, args, n_args, "transpose_y", 0, &ty_flag);
        if (rc != GK_MIL_OK) return rc;
        if (tx_flag) {
            set_err_detail(mc, "matmul_transpose_x");
            return GK_MIL_ERR_UNSUPPORTED_OP;
        }
        mil_sym_t *sx = NULL;
        int32_t tid_x = -1;
        rc = resolve_tensor_arg(mc, args, n_args, "x", 1, &sx, &tid_x);
        if (rc != GK_MIL_OK) return rc;

        const mil_val_t *yv = find_arg(args, n_args, "y");
        if (!yv || yv->kind != VAL_SYM_REF) return GK_MIL_ERR_SYNTAX;
        int yidx = sym_find(mc, yv->str);
        if (yidx < 0) return GK_MIL_ERR_SYNTAX;
        mil_sym_t *sy = &mc->syms[yidx];
        if (sx->type.rank == 0u || out_sym->type.rank == 0u) return GK_MIL_ERR_SHAPE;
        if (sy->type.rank != 2u) {
            set_err_detail(mc, "batched_matmul");
            return GK_MIL_ERR_UNSUPPORTED_OP;
        }
        const uint32_t mat_k = ty_flag ? sy->type.raw_dims[1] : sy->type.raw_dims[0];
        const uint32_t mat_n = ty_flag ? sy->type.raw_dims[0] : sy->type.raw_dims[1];
        if (sx->type.dims4[3] != mat_k || out_sym->type.dims4[3] != mat_n) return GK_MIL_ERR_SHAPE;
        if (sx->type.dims4[0] * sx->type.dims4[1] * sx->type.dims4[2] !=
            out_sym->type.dims4[0] * out_sym->type.dims4[1] * out_sym->type.dims4[2])
            return GK_MIL_ERR_SHAPE;
        uint16_t tout = 0u;
        rc = alloc_vtcm_out(mc, out_sym, &tout);
        if (rc != GK_MIL_OK) return rc;

        if (ty_flag && mc->use_hmx_fwht && sy->is_const && sy->type.raw_dims[1] <= GK_NPU_MAX_PACK_K) {
            uint32_t N = sy->type.raw_dims[0], K = sy->type.raw_dims[1];
            int32_t tw = -1;
            rc = materialize_crouton_weight(mc, sy, N, K, N, K, 1u, 1u, &tw);
            if (rc != GK_MIL_OK) return rc;
            if (gk_npu_b_gemm_fwht(&mc->builder, (uint16_t)tid_x, (uint16_t)tw,
                                   GK_NPU_TENSOR_NONE, tout, GK_ACT_NONE) < 0)
                return GK_MIL_ERR_BUILD;
        } else {
            int32_t tid_y = sy->tid;
            if (tid_y < 0) {
                rc = materialize_const_tensor(mc, sy, &tid_y);
                if (rc != GK_MIL_OK) return rc;
            }
            if (gk_npu_b_gemm_hvx(&mc->builder, (uint16_t)tid_x, (uint16_t)tid_y,
                                  GK_NPU_TENSOR_NONE, tout, ty_flag, GK_ACT_NONE) < 0)
                return GK_MIL_ERR_BUILD;
        }
        return GK_MIL_OK;
    }

    /* 4. conv(x, weight, [bias], [strides], [pad_type], [pad], [dilations], [groups]) */
    if (strcmp(op_name, "conv") == 0) {
        mil_sym_t *sx = NULL, *sb = NULL;
        int32_t tx = -1, tb = (int32_t)GK_NPU_TENSOR_NONE;
        int rc = resolve_tensor_arg(mc, args, n_args, "x", 1, &sx, &tx);
        if (rc != GK_MIL_OK) return rc;
        rc = resolve_tensor_arg(mc, args, n_args, "bias", 0, &sb, &tb);
        if (rc != GK_MIL_OK) return rc;

        const mil_val_t *wv = find_arg(args, n_args, "weight");
        if (!wv || wv->kind != VAL_SYM_REF) return GK_MIL_ERR_SYNTAX;
        int widx = sym_find(mc, wv->str);
        if (widx < 0) return GK_MIL_ERR_SYNTAX;
        mil_sym_t *sw = &mc->syms[widx];
        if (sx->type.rank != 4u || sw->type.rank != 4u || out_sym->type.rank != 4u)
            return GK_MIL_ERR_SHAPE;

        int64_t strides[2] = {1, 1}, dil[2] = {1, 1}, pad4[4] = {0, 0, 0, 0}, groups = 1;
        int has_s = 0, has_d = 0, has_p = 0;
        rc = resolve_int_vec_arg(mc, args, n_args, "strides", 2u, strides, &has_s);
        if (rc != GK_MIL_OK) return rc;
        rc = resolve_int_vec_arg(mc, args, n_args, "dilations", 2u, dil, &has_d);
        if (rc != GK_MIL_OK) return rc;
        rc = resolve_int_vec_arg(mc, args, n_args, "pad", 4u, pad4, &has_p);
        if (rc != GK_MIL_OK) return rc;
        rc = resolve_int_arg(mc, args, n_args, "groups", 1, &groups);
        if (rc != GK_MIL_OK) return rc;

        const mil_val_t *ptv = resolve_const_arg(mc, find_arg(args, n_args, "pad_type"));
        uint32_t ph = 0u, pw = 0u;
        if (strides[0] <= 0 || strides[0] > 0xFFFF || strides[1] <= 0 || strides[1] > 0xFFFF ||
            dil[0] <= 0 || dil[0] > 0xFFFF || dil[1] <= 0 || dil[1] > 0xFFFF ||
            groups <= 0 || groups > 0xFFFFFFFFLL) {
            return GK_MIL_ERR_SHAPE;
        }
        const uint32_t Hin = sx->type.dims4[2], Win = sx->type.dims4[3];
        const uint32_t Cin = sx->type.dims4[1];
        const uint32_t Cout = sw->type.dims4[0], KH = sw->type.dims4[2], KW = sw->type.dims4[3];
        const uint64_t ekh = (uint64_t)(KH - 1u) * (uint64_t)dil[0] + 1ULL;
        const uint64_t ekw = (uint64_t)(KW - 1u) * (uint64_t)dil[1] + 1ULL;

        if (ptv) {
            if (ptv->kind != VAL_STRING) return GK_MIL_ERR_SHAPE;
            if (strcmp(ptv->str, "same") == 0) {
                uint64_t out_h = ((uint64_t)Hin + (uint64_t)strides[0] - 1ULL) / (uint64_t)strides[0];
                uint64_t out_w = ((uint64_t)Win + (uint64_t)strides[1] - 1ULL) / (uint64_t)strides[1];
                uint64_t req_h = (out_h - 1ULL) * (uint64_t)strides[0] + ekh;
                uint64_t req_w = (out_w - 1ULL) * (uint64_t)strides[1] + ekw;
                uint64_t tot_ph = (req_h > (uint64_t)Hin) ? (req_h - (uint64_t)Hin) : 0ULL;
                uint64_t tot_pw = (req_w > (uint64_t)Win) ? (req_w - (uint64_t)Win) : 0ULL;
                if ((tot_ph & 1ULL) != 0ULL || (tot_pw & 1ULL) != 0ULL ||
                    tot_ph > 0x1FFFEULL || tot_pw > 0x1FFFEULL) {
                    set_err_detail(mc, "asymmetric_same_pad");
                    return GK_MIL_ERR_UNSUPPORTED_OP;
                }
                ph = (uint32_t)(tot_ph / 2ULL);
                pw = (uint32_t)(tot_pw / 2ULL);
            } else if (strcmp(ptv->str, "custom") == 0) {
                if (has_p) {
                    if (pad4[0] < 0 || pad4[0] > 0xFFFF || pad4[2] < 0 || pad4[2] > 0xFFFF ||
                        pad4[0] != pad4[1] || pad4[2] != pad4[3]) {
                        set_err_detail(mc, "asymmetric_pad");
                        return GK_MIL_ERR_UNSUPPORTED_OP;
                    }
                    ph = (uint32_t)pad4[0];
                    pw = (uint32_t)pad4[2];
                }
            } else if (strcmp(ptv->str, "valid") != 0) {
                set_err_detail(mc, ptv->str);
                return GK_MIL_ERR_UNSUPPORTED_OP;
            }
        } else if (has_p) {
            if (pad4[0] < 0 || pad4[0] > 0xFFFF || pad4[2] < 0 || pad4[2] > 0xFFFF ||
                pad4[0] != pad4[1] || pad4[2] != pad4[3]) {
                set_err_detail(mc, "asymmetric_pad");
                return GK_MIL_ERR_UNSUPPORTED_OP;
            }
            ph = (uint32_t)pad4[0];
            pw = (uint32_t)pad4[2];
        }

        if ((uint64_t)Hin + 2ULL * (uint64_t)ph < ekh || (uint64_t)Win + 2ULL * (uint64_t)pw < ekw)
            return GK_MIL_ERR_SHAPE;
        uint64_t exp_ho = ((uint64_t)Hin + 2ULL * (uint64_t)ph - ekh) / (uint64_t)strides[0] + 1ULL;
        uint64_t exp_wo = ((uint64_t)Win + 2ULL * (uint64_t)pw - ekw) / (uint64_t)strides[1] + 1ULL;
        if (out_sym->type.dims4[0] != sx->type.dims4[0] || out_sym->type.dims4[1] != Cout ||
            (uint64_t)out_sym->type.dims4[2] != exp_ho || (uint64_t)out_sym->type.dims4[3] != exp_wo)
            return GK_MIL_ERR_SHAPE;
        if (sb && type_numel(&sb->type) != (uint64_t)Cout) return GK_MIL_ERR_SHAPE;

        uint16_t ty = 0u;
        rc = alloc_vtcm_out(mc, out_sym, &ty);
        if (rc != GK_MIL_OK) return rc;

        if ((uint32_t)groups == Cin && Cout == Cin && sw->type.dims4[1] == 1u &&
            dil[0] == 1 && dil[1] == 1) {
            int32_t tw = sw->tid;
            if (tw < 0) {
                rc = materialize_const_tensor(mc, sw, &tw);
                if (rc != GK_MIL_OK) return rc;
            }
            if (gk_npu_b_dwconv2d(&mc->builder, (uint16_t)tx, (uint16_t)tw, (uint16_t)tb, ty,
                                  (uint32_t)strides[0], (uint32_t)strides[1], ph, pw,
                                  GK_ACT_NONE) < 0)
                return GK_MIL_ERR_BUILD;
            return GK_MIL_OK;
        }
        if (groups != 1 || sw->type.dims4[1] != Cin) {
            set_err_detail(mc, "grouped_conv");
            return GK_MIL_ERR_UNSUPPORTED_OP;
        }

        uint64_t K64 = (uint64_t)Cin * (uint64_t)KH * (uint64_t)KW;
        if (mc->use_hmx_fwht && sw->is_const && K64 <= GK_NPU_MAX_PACK_K) {
            int32_t tw = -1;
            rc = materialize_crouton_weight(mc, sw, Cout, (uint32_t)K64, Cout, Cin, KH, KW, &tw);
            if (rc != GK_MIL_OK) return rc;
            if (gk_npu_b_conv2d(&mc->builder, (uint16_t)tx, (uint16_t)tw, (uint16_t)tb, ty,
                                /*use_hmx=*/1, (uint32_t)strides[0], (uint32_t)strides[1],
                                ph, pw, (uint32_t)dil[0], (uint32_t)dil[1], GK_ACT_NONE) < 0)
                return GK_MIL_ERR_BUILD;
        } else {
            int32_t tw = sw->tid;
            if (tw < 0) {
                rc = materialize_const_tensor(mc, sw, &tw);
                if (rc != GK_MIL_OK) return rc;
            }
            if (gk_npu_b_conv2d(&mc->builder, (uint16_t)tx, (uint16_t)tw, (uint16_t)tb, ty,
                                /*use_hmx=*/0, (uint32_t)strides[0], (uint32_t)strides[1],
                                ph, pw, (uint32_t)dil[0], (uint32_t)dil[1], GK_ACT_NONE) < 0)
                return GK_MIL_ERR_BUILD;
        }
        return GK_MIL_OK;
    }

    /* 5. layer_norm / rms_norm along last axis */
    if (strcmp(op_name, "layer_norm") == 0 || strcmp(op_name, "rms_norm") == 0) {
        mil_sym_t *sx = NULL, *sg = NULL, *sb = NULL;
        int32_t tx = -1, tg = (int32_t)GK_NPU_TENSOR_NONE, tb = (int32_t)GK_NPU_TENSOR_NONE;
        int rc = resolve_tensor_arg(mc, args, n_args, "x", 1, &sx, &tx);
        if (rc != GK_MIL_OK) return rc;
        rc = resolve_tensor_arg(mc, args, n_args, "gamma", 0, &sg, &tg);
        if (rc != GK_MIL_OK) return rc;
        rc = resolve_tensor_arg(mc, args, n_args, "beta", 0, &sb, &tb);
        if (rc != GK_MIL_OK) return rc;
        if (sx->type.rank == 0u ||
            memcmp(sx->type.dims4, out_sym->type.dims4, sizeof(sx->type.dims4)) != 0)
            return GK_MIL_ERR_SHAPE;
        if (sg && type_numel(&sg->type) != (uint64_t)sx->type.dims4[3]) return GK_MIL_ERR_SHAPE;
        if (sb && type_numel(&sb->type) != (uint64_t)sx->type.dims4[3]) return GK_MIL_ERR_SHAPE;

        int64_t axis = -1;
        int has_axes = 0;
        rc = resolve_int_vec_arg(mc, args, n_args, "axes", 1u, &axis, &has_axes);
        if (rc != GK_MIL_OK) {
            set_err_detail(mc, "norm_multi_axis");
            return GK_MIL_ERR_UNSUPPORTED_OP;
        }
        if (has_axes && axis != -1 && axis != (int64_t)sx->type.rank - 1) {
            set_err_detail(mc, "norm_non_last_axis");
            return GK_MIL_ERR_UNSUPPORTED_OP;
        }
        float eps = 1e-5f;
        rc = resolve_float_arg(mc, args, n_args, "epsilon", 1e-5f, &eps);
        if (rc != GK_MIL_OK || eps < 0.0f) return GK_MIL_ERR_SHAPE;

        uint16_t ty = 0u;
        rc = alloc_vtcm_out(mc, out_sym, &ty);
        if (rc != GK_MIL_OK) return rc;
        uint32_t kind = (strcmp(op_name, "rms_norm") == 0) ? GK_NORM_RMS : GK_NORM_LAYER;
        if (gk_npu_b_norm(&mc->builder, (uint16_t)tx, (uint16_t)tg, (uint16_t)tb, ty, kind, eps) < 0)
            return GK_MIL_ERR_BUILD;
        return GK_MIL_OK;
    }

    /* 6. softmax along last axis */
    if (strcmp(op_name, "softmax") == 0) {
        mil_sym_t *sx = NULL;
        int32_t tx = -1;
        int rc = resolve_tensor_arg(mc, args, n_args, "x", 1, &sx, &tx);
        if (rc != GK_MIL_OK) return rc;
        if (sx->type.rank == 0u ||
            memcmp(sx->type.dims4, out_sym->type.dims4, sizeof(sx->type.dims4)) != 0)
            return GK_MIL_ERR_SHAPE;
        int64_t axis = -1;
        rc = resolve_int_arg(mc, args, n_args, "axis", -1, &axis);
        if (rc != GK_MIL_OK) return rc;
        if (axis != -1 && axis != (int64_t)sx->type.rank - 1) {
            set_err_detail(mc, "softmax_non_last_axis");
            return GK_MIL_ERR_UNSUPPORTED_OP;
        }
        uint16_t ty = 0u;
        rc = alloc_vtcm_out(mc, out_sym, &ty);
        if (rc != GK_MIL_OK) return rc;
        if (gk_npu_b_softmax(&mc->builder, (uint16_t)tx, ty) < 0) return GK_MIL_ERR_BUILD;
        return GK_MIL_OK;
    }

    /* 7. Unary activations */
    {
        uint16_t act = 0xFFFFu;
        if (strcmp(op_name, "relu") == 0) act = GK_ACT_RELU;
        else if (strcmp(op_name, "relu6") == 0) act = GK_ACT_RELU6;
        else if (strcmp(op_name, "silu") == 0) act = GK_ACT_SILU;
        else if (strcmp(op_name, "gelu") == 0) act = GK_ACT_GELU;
        else if (strcmp(op_name, "sigmoid") == 0) act = GK_ACT_SIGMOID;
        else if (strcmp(op_name, "tanh") == 0) act = GK_ACT_TANH;
        else if (strcmp(op_name, "hard_swish") == 0) act = GK_ACT_HARDSWISH;
        if (act != 0xFFFFu) {
            mil_sym_t *sx = NULL;
            int32_t tx = -1;
            int rc = resolve_tensor_arg(mc, args, n_args, "x", 1, &sx, &tx);
            if (rc != GK_MIL_OK) return rc;
            if (sx->type.rank != out_sym->type.rank ||
                memcmp(sx->type.dims4, out_sym->type.dims4, sizeof(sx->type.dims4)) != 0)
                return GK_MIL_ERR_SHAPE;
            uint16_t ty = 0u;
            rc = alloc_vtcm_out(mc, out_sym, &ty);
            if (rc != GK_MIL_OK) return rc;
            if (gk_npu_b_unary(&mc->builder, (uint16_t)tx, ty, act) < 0) return GK_MIL_ERR_BUILD;
            return GK_MIL_OK;
        }
    }

    /* 8. Elementwise binary ops */
    {
        uint32_t bin = 0xFFFFFFFFu;
        if (strcmp(op_name, "add") == 0) bin = GK_BIN_ADD;
        else if (strcmp(op_name, "sub") == 0) bin = GK_BIN_SUB;
        else if (strcmp(op_name, "mul") == 0) bin = GK_BIN_MUL;
        else if (strcmp(op_name, "real_div") == 0) bin = GK_BIN_DIV;
        else if (strcmp(op_name, "minimum") == 0) bin = GK_BIN_MIN;
        else if (strcmp(op_name, "maximum") == 0) bin = GK_BIN_MAX;
        if (bin != 0xFFFFFFFFu) {
            mil_sym_t *sx = NULL, *sy = NULL;
            int32_t tx = -1, ty_in = -1;
            int rc = resolve_tensor_arg(mc, args, n_args, "x", 1, &sx, &tx);
            if (rc != GK_MIL_OK) return rc;
            rc = resolve_tensor_arg(mc, args, n_args, "y", 1, &sy, &ty_in);
            if (rc != GK_MIL_OK) return rc;
            for (uint32_t d = 0u; d < 4u; ++d) {
                uint32_t da = sx->type.dims4[d], db = sy->type.dims4[d], dy = out_sym->type.dims4[d];
                if ((da != dy && da != 1u) || (db != dy && db != 1u)) return GK_MIL_ERR_SHAPE;
            }
            uint16_t tout = 0u;
            rc = alloc_vtcm_out(mc, out_sym, &tout);
            if (rc != GK_MIL_OK) return rc;
            if (gk_npu_b_binary(&mc->builder, (uint16_t)tx, (uint16_t)ty_in, tout, bin, GK_ACT_NONE) < 0)
                return GK_MIL_ERR_BUILD;
            return GK_MIL_OK;
        }
    }

    /* 9. avg_pool / max_pool */
    if (strcmp(op_name, "avg_pool") == 0 || strcmp(op_name, "max_pool") == 0) {
        mil_sym_t *sx = NULL;
        int32_t tx = -1;
        int rc = resolve_tensor_arg(mc, args, n_args, "x", 1, &sx, &tx);
        if (rc != GK_MIL_OK) return rc;
        if (sx->type.rank != 4u || out_sym->type.rank != 4u) return GK_MIL_ERR_SHAPE;
        int ceil_mode = 0, exclude_pad = 0;
        rc = resolve_bool_arg(mc, args, n_args, "ceil_mode", 0, &ceil_mode);
        if (rc != GK_MIL_OK) return rc;
        if (ceil_mode) {
            set_err_detail(mc, "pool_ceil_mode");
            return GK_MIL_ERR_UNSUPPORTED_OP;
        }
        rc = resolve_bool_arg(mc, args, n_args, "exclude_padding_from_average", 0, &exclude_pad);
        if (rc != GK_MIL_OK) return rc;

        int64_t ks[2] = {0, 0}, st[2] = {1, 1}, pad4[4] = {0, 0, 0, 0};
        int has_k = 0, has_s = 0, has_p = 0;
        rc = resolve_int_vec_arg(mc, args, n_args, "kernel_sizes", 2u, ks, &has_k);
        if (rc != GK_MIL_OK || !has_k || ks[0] <= 0 || ks[0] > 0xFFFF || ks[1] <= 0 || ks[1] > 0xFFFF)
            return GK_MIL_ERR_SHAPE;
        rc = resolve_int_vec_arg(mc, args, n_args, "strides", 2u, st, &has_s);
        if (rc != GK_MIL_OK) return rc;
        if (!has_s) { st[0] = ks[0]; st[1] = ks[1]; }
        if (st[0] <= 0 || st[0] > 0xFFFF || st[1] <= 0 || st[1] > 0xFFFF) return GK_MIL_ERR_SHAPE;
        rc = resolve_int_vec_arg(mc, args, n_args, "pad", 4u, pad4, &has_p);
        if (rc != GK_MIL_OK) return rc;

        const uint32_t Hin = sx->type.dims4[2], Win = sx->type.dims4[3];
        const mil_val_t *ptv = resolve_const_arg(mc, find_arg(args, n_args, "pad_type"));
        uint32_t ph = 0u, pw = 0u;
        if (ptv) {
            if (ptv->kind != VAL_STRING) return GK_MIL_ERR_SHAPE;
            if (strcmp(ptv->str, "same") == 0) {
                uint64_t out_h = ((uint64_t)Hin + (uint64_t)st[0] - 1ULL) / (uint64_t)st[0];
                uint64_t out_w = ((uint64_t)Win + (uint64_t)st[1] - 1ULL) / (uint64_t)st[1];
                uint64_t req_h = (out_h - 1ULL) * (uint64_t)st[0] + (uint64_t)ks[0];
                uint64_t req_w = (out_w - 1ULL) * (uint64_t)st[1] + (uint64_t)ks[1];
                uint64_t tot_ph = (req_h > (uint64_t)Hin) ? (req_h - (uint64_t)Hin) : 0ULL;
                uint64_t tot_pw = (req_w > (uint64_t)Win) ? (req_w - (uint64_t)Win) : 0ULL;
                if ((tot_ph & 1ULL) != 0ULL || (tot_pw & 1ULL) != 0ULL ||
                    tot_ph > 0x1FFFEULL || tot_pw > 0x1FFFEULL) {
                    set_err_detail(mc, "asymmetric_pool_pad");
                    return GK_MIL_ERR_UNSUPPORTED_OP;
                }
                ph = (uint32_t)(tot_ph / 2ULL);
                pw = (uint32_t)(tot_pw / 2ULL);
            } else if (strcmp(ptv->str, "custom") == 0) {
                if (has_p) {
                    if (pad4[0] < 0 || pad4[0] > 0xFFFF || pad4[2] < 0 || pad4[2] > 0xFFFF ||
                        pad4[0] != pad4[1] || pad4[2] != pad4[3]) {
                        set_err_detail(mc, "asymmetric_pool_pad");
                        return GK_MIL_ERR_UNSUPPORTED_OP;
                    }
                    ph = (uint32_t)pad4[0];
                    pw = (uint32_t)pad4[2];
                }
            } else if (strcmp(ptv->str, "valid") != 0) {
                set_err_detail(mc, ptv->str);
                return GK_MIL_ERR_UNSUPPORTED_OP;
            }
        } else if (has_p) {
            if (pad4[0] < 0 || pad4[0] > 0xFFFF || pad4[2] < 0 || pad4[2] > 0xFFFF ||
                pad4[0] != pad4[1] || pad4[2] != pad4[3]) {
                set_err_detail(mc, "asymmetric_pool_pad");
                return GK_MIL_ERR_UNSUPPORTED_OP;
            }
            ph = (uint32_t)pad4[0];
            pw = (uint32_t)pad4[2];
        }

        uint32_t kind = (strcmp(op_name, "max_pool") == 0) ? GK_POOL_MAX : GK_POOL_AVG;
        if (kind == GK_POOL_AVG && (ph > 0u || pw > 0u) && !exclude_pad) {
            set_err_detail(mc, "avg_pool_include_pad");
            return GK_MIL_ERR_UNSUPPORTED_OP;
        }
        if ((uint64_t)Hin + 2ULL * (uint64_t)ph < (uint64_t)ks[0] ||
            (uint64_t)Win + 2ULL * (uint64_t)pw < (uint64_t)ks[1])
            return GK_MIL_ERR_SHAPE;
        uint64_t exp_ho = ((uint64_t)Hin + 2ULL * (uint64_t)ph - (uint64_t)ks[0]) / (uint64_t)st[0] + 1ULL;
        uint64_t exp_wo = ((uint64_t)Win + 2ULL * (uint64_t)pw - (uint64_t)ks[1]) / (uint64_t)st[1] + 1ULL;
        if (out_sym->type.dims4[0] != sx->type.dims4[0] || out_sym->type.dims4[1] != sx->type.dims4[1] ||
            (uint64_t)out_sym->type.dims4[2] != exp_ho || (uint64_t)out_sym->type.dims4[3] != exp_wo)
            return GK_MIL_ERR_SHAPE;

        uint16_t ty = 0u;
        rc = alloc_vtcm_out(mc, out_sym, &ty);
        if (rc != GK_MIL_OK) return rc;
        if (gk_npu_b_pool2d(&mc->builder, (uint16_t)tx, ty, kind,
                            (uint32_t)ks[0], (uint32_t)ks[1],
                            (uint32_t)st[0], (uint32_t)st[1], ph, pw) < 0)
            return GK_MIL_ERR_BUILD;
        return GK_MIL_OK;
    }

    /* 10. reshape(x, shape) — requires static constant shape vector (inline or BLOBFILE int32) */
    if (strcmp(op_name, "reshape") == 0) {
        mil_sym_t *sx = NULL;
        int32_t tx = -1;
        int rc = resolve_tensor_arg(mc, args, n_args, "x", 1, &sx, &tx);
        if (rc != GK_MIL_OK) return rc;
        const mil_val_t *sv = resolve_const_arg(mc, find_arg(args, n_args, "shape"));
        if (!sv || (sv->kind != VAL_INTS && sv->kind != VAL_BLOB)) {
            set_err_detail(mc, "dynamic_reshape");
            return GK_MIL_ERR_DYNAMIC_SHAPE;
        }
        int64_t sdims[4] = {0, 0, 0, 0};
        uint32_t srank = 0u;
        rc = decode_int_vec_val(mc, sv, 4u, sdims, &srank);
        if (rc != GK_MIL_OK) return rc;
        if (srank != (uint32_t)out_sym->type.rank) return GK_MIL_ERR_SHAPE;
        uint32_t neg_cnt = 0u;
        for (uint32_t i = 0u; i < srank; ++i) {
            if (sdims[i] == -1) {
                ++neg_cnt;
            } else if (sdims[i] <= 0 || (uint64_t)sdims[i] != (uint64_t)out_sym->type.raw_dims[i]) {
                return GK_MIL_ERR_SHAPE;
            }
        }
        if (neg_cnt > 1u) return GK_MIL_ERR_SHAPE;
        if (type_numel(&sx->type) != type_numel(&out_sym->type)) return GK_MIL_ERR_SHAPE;
        uint16_t ty = 0u;
        rc = alloc_vtcm_out(mc, out_sym, &ty);
        if (rc != GK_MIL_OK) return rc;
        if (gk_npu_b_reshape_cpy(&mc->builder, (uint16_t)tx, ty) < 0) return GK_MIL_ERR_BUILD;
        return GK_MIL_OK;
    }

    /* Anything else -> strict fail-closed MLComputePlan fallback! */
    set_err_detail(mc, op_name);
    return GK_MIL_ERR_UNSUPPORTED_OP;
}

/* -------------------------------------------------------------------------
 * 6. Top-Level CoreML MIL Program Parser & Compiler Driver
 * ------------------------------------------------------------------------- */
int gk_mil_compile(const char *mil_src,
                   uint32_t mil_len,
                   const uint8_t *blob_data,
                   uint32_t blob_bytes,
                   const gk_mil_compile_opts_t *opts,
                   uint8_t *weight_arena_out,
                   uint32_t weight_arena_cap,
                   uint8_t *plan_out,
                   uint32_t plan_cap,
                   gk_mil_compile_result_t *res_out) {
    if (!mil_src || !weight_arena_out || !plan_out || !res_out) return GK_MIL_ERR_NULL;
    memset(res_out, 0, sizeof(*res_out));
    if (mil_len == 0u) return GK_MIL_ERR_SYNTAX;
    if (((uintptr_t)weight_arena_out & 3u) != 0u || ((uintptr_t)plan_out & 3u) != 0u)
        return GK_MIL_ERR_BUILD;

    mil_compiler_t *mc = (mil_compiler_t *)calloc(1u, sizeof(*mc));
    if (!mc) return GK_MIL_ERR_LIMIT;

    mc->lx.src = mil_src;
    mc->lx.len = mil_len;
    mc->blob = blob_data;
    mc->blob_bytes = blob_bytes;
    mc->use_hmx_fwht = opts ? opts->use_hmx_fwht : 1;
    mc->w_arena = weight_arena_out;
    mc->w_cap = weight_arena_cap;

    uint32_t vtcm_align = opts ? opts->vtcm_align : 0u;
    uint32_t vtcm_budget = opts ? opts->vtcm_budget : 0u;
    int rc = gk_npu_b_init(&mc->builder, vtcm_align, vtcm_budget);
    if (rc != GK_BUILD_OK) { rc = GK_MIL_ERR_BUILD; goto done; }

    /* Parse optional `program(1.3) [buildInfo = ...] {` wrapper */
    int has_program_brace = 0;
    if (lx_peek(&mc->lx)->kind == TOK_IDENT && strcmp(lx_peek(&mc->lx)->text, "program") == 0) {
        (void)lx_next(&mc->lx);
        rc = skip_balanced(&mc->lx, TOK_LPAREN, TOK_RPAREN, 0u);
        if (rc != GK_MIL_OK) goto done;
        if (lx_peek(&mc->lx)->kind == TOK_LBRACK) {
            rc = skip_balanced(&mc->lx, TOK_LBRACK, TOK_RBRACK, 0u);
            if (rc != GK_MIL_OK) goto done;
        }
        if (!lx_expect(&mc->lx, TOK_LBRACE)) { rc = GK_MIL_ERR_SYNTAX; goto done; }
        has_program_brace = 1;
    }

    /* Parse `func <name>[<opset>](param0, param1, ...) {` */
    mil_tok_t kw = lx_next(&mc->lx);
    if (kw.kind != TOK_IDENT || strcmp(kw.text, "func") != 0) { rc = GK_MIL_ERR_SYNTAX; goto done; }
    mil_tok_t fn = lx_next(&mc->lx);
    if (fn.kind != TOK_IDENT) { rc = GK_MIL_ERR_SYNTAX; goto done; }
    if (lx_peek(&mc->lx)->kind == TOK_LT) {
        rc = skip_balanced(&mc->lx, TOK_LT, TOK_GT, 0u);
        if (rc != GK_MIL_OK) goto done;
    }
    if (!lx_expect(&mc->lx, TOK_LPAREN)) { rc = GK_MIL_ERR_SYNTAX; goto done; }

    /* Parse function inputs -> EXT_BUF[1 .. n_inputs] */
    while (lx_peek(&mc->lx)->kind != TOK_RPAREN) {
        if (mc->n_inputs >= GK_MIL_MAX_IO) { rc = GK_MIL_ERR_LIMIT; goto done; }
        mil_type_t pty;
        rc = parse_mil_type(mc, &pty);
        if (rc != GK_MIL_OK) goto done;
        mil_tok_t pname = lx_next(&mc->lx);
        if (pname.kind != TOK_IDENT) { rc = GK_MIL_ERR_SYNTAX; goto done; }

        uint16_t gk_dt = mil_to_gk_dtype(pty.dtype);
        if (gk_dt != GK_DTYPE_FP16 && gk_dt != GK_DTYPE_FP32) {
            rc = GK_MIL_ERR_UNSUPPORTED_DTYPE;
            goto done;
        }
        uint32_t eb = gk_npu_dtype_elem_bytes(gk_dt);
        uint64_t bsz = type_numel(&pty) * (uint64_t)eb;
        if (bsz == 0ULL || bsz > 0xFFFFFFFFULL) { rc = GK_MIL_ERR_SHAPE; goto done; }

        int sidx = sym_add(mc, pname.text, &pty);
        if (sidx < 0) { rc = sidx; goto done; }
        uint32_t ext_idx = 1u + mc->n_inputs;
        int32_t tid = gk_npu_b_add_ext(&mc->builder, gk_dt, ext_idx, 0u, (uint32_t)bsz,
                                       pty.dims4[0], pty.dims4[1], pty.dims4[2], pty.dims4[3]);
        if (tid < 0) { rc = GK_MIL_ERR_BUILD; goto done; }
        mc->syms[sidx].is_input = 1;
        mc->syms[sidx].tid = tid;
        mc->syms[sidx].ext_idx = ext_idx;
        mc->input_sym_idx[mc->n_inputs++] = (uint32_t)sidx;

        if (lx_peek(&mc->lx)->kind == TOK_COMMA) (void)lx_next(&mc->lx);
        else break;
    }
    if (!lx_expect(&mc->lx, TOK_RPAREN)) { rc = GK_MIL_ERR_SYNTAX; goto done; }
    if (!lx_expect(&mc->lx, TOK_LBRACE)) { rc = GK_MIL_ERR_SYNTAX; goto done; }

    /* Parse body statements until `}` */
    while (lx_peek(&mc->lx)->kind != TOK_RBRACE) {
        if (lx_peek(&mc->lx)->kind == TOK_EOF || lx_peek(&mc->lx)->kind == TOK_ERR) {
            rc = GK_MIL_ERR_SYNTAX;
            goto done;
        }
        mil_type_t out_ty;
        rc = parse_mil_type(mc, &out_ty);
        if (rc != GK_MIL_OK) goto done;

        mil_tok_t out_name = lx_next(&mc->lx);
        if (out_name.kind != TOK_IDENT) { rc = GK_MIL_ERR_SYNTAX; goto done; }

        /* Multi-output statements (e.g. sparse constexpr) fail closed */
        if (lx_peek(&mc->lx)->kind == TOK_COMMA) {
            set_err_detail(mc, "multi_output_op");
            rc = GK_MIL_ERR_UNSUPPORTED_OP;
            goto done;
        }
        if (!lx_expect(&mc->lx, TOK_EQ)) { rc = GK_MIL_ERR_SYNTAX; goto done; }

        mil_tok_t op_tok = lx_next(&mc->lx);
        if (op_tok.kind != TOK_IDENT) { rc = GK_MIL_ERR_SYNTAX; goto done; }

        mil_arg_t args[GK_MIL_MAX_ARGS];
        mil_arg_t attrs[GK_MIL_MAX_ARGS];
        uint32_t n_args = 0u, n_attrs = 0u;
        rc = parse_kv_list(mc, TOK_LPAREN, TOK_RPAREN, args, &n_args);
        if (rc != GK_MIL_OK) goto done;
        if (lx_peek(&mc->lx)->kind == TOK_LBRACK) {
            rc = parse_kv_list(mc, TOK_LBRACK, TOK_RBRACK, attrs, &n_attrs);
            if (rc != GK_MIL_OK) goto done;
        }
        if (!lx_expect(&mc->lx, TOK_SEMI)) { rc = GK_MIL_ERR_SYNTAX; goto done; }

        int sidx = sym_add(mc, out_name.text, &out_ty);
        if (sidx < 0) { rc = sidx; goto done; }
        rc = lower_op(mc, op_tok.text, &mc->syms[sidx], args, n_args, attrs, n_attrs);
        if (rc != GK_MIL_OK) goto done;
    }
    (void)lx_next(&mc->lx); /* consume `}` */

    /* Parse `-> (out0, out1, ...);` return tuple and emit VTCM -> EXT_BUF drain copies */
    if (!lx_expect(&mc->lx, TOK_ARROW) || !lx_expect(&mc->lx, TOK_LPAREN)) {
        rc = GK_MIL_ERR_SYNTAX;
        goto done;
    }
    uint32_t n_outputs = 0u;
    while (lx_peek(&mc->lx)->kind != TOK_RPAREN) {
        if (n_outputs >= GK_MIL_MAX_IO) { rc = GK_MIL_ERR_LIMIT; goto done; }
        mil_tok_t rname = lx_next(&mc->lx);
        if (rname.kind != TOK_IDENT) { rc = GK_MIL_ERR_SYNTAX; goto done; }
        int ridx = sym_find(mc, rname.text);
        if (ridx < 0) { rc = GK_MIL_ERR_SYNTAX; goto done; }
        mil_sym_t *rsym = &mc->syms[ridx];
        int32_t src_tid = rsym->tid;
        if (src_tid < 0) {
            rc = materialize_const_tensor(mc, rsym, &src_tid);
            if (rc != GK_MIL_OK) goto done;
        }
        uint16_t gk_dt = mil_to_gk_dtype(rsym->type.dtype);
        if (gk_dt != GK_DTYPE_FP16 && gk_dt != GK_DTYPE_FP32) {
            rc = GK_MIL_ERR_UNSUPPORTED_DTYPE;
            goto done;
        }
        uint32_t eb = gk_npu_dtype_elem_bytes(gk_dt);
        uint64_t bsz64 = type_numel(&rsym->type) * (uint64_t)eb;
        if (bsz64 == 0ULL || bsz64 > 0xFFFFFFFFULL) { rc = GK_MIL_ERR_SHAPE; goto done; }
        uint32_t bsz = (uint32_t)bsz64;
        uint32_t ext_idx = 1u + mc->n_inputs + n_outputs;
        int32_t out_tid = gk_npu_b_add_ext(&mc->builder, gk_dt, ext_idx, 0u, bsz,
                                           rsym->type.dims4[0], rsym->type.dims4[1],
                                           rsym->type.dims4[2], rsym->type.dims4[3]);
        if (out_tid < 0) { rc = GK_MIL_ERR_BUILD; goto done; }
        if (gk_npu_b_reshape_cpy(&mc->builder, (uint16_t)src_tid, (uint16_t)out_tid) < 0) {
            rc = GK_MIL_ERR_BUILD;
            goto done;
        }
        gk_mil_io_desc_t *od = &res_out->outputs[n_outputs];
        memcpy(od->name, rsym->name, strlen(rsym->name) + 1u);
        od->dtype = gk_dt;
        od->rank = rsym->type.rank;
        od->ext_idx = ext_idx;
        memcpy(od->dims, rsym->type.dims4, sizeof(od->dims));
        od->byte_size = bsz;
        ++n_outputs;

        if (lx_peek(&mc->lx)->kind == TOK_COMMA) (void)lx_next(&mc->lx);
        else break;
    }
    if (!lx_expect(&mc->lx, TOK_RPAREN) || !lx_expect(&mc->lx, TOK_SEMI)) {
        rc = GK_MIL_ERR_SYNTAX;
        goto done;
    }
    if (n_outputs == 0u) { rc = GK_MIL_ERR_SYNTAX; goto done; }
    if (has_program_brace && !lx_expect(&mc->lx, TOK_RBRACE)) {
        rc = GK_MIL_ERR_SYNTAX;
        goto done;
    }
    if (lx_peek(&mc->lx)->kind != TOK_EOF) {
        rc = GK_MIL_ERR_SYNTAX;
        goto done;
    }

    /* Finalize VTCM liveness packing & serialize GKGR bytecode */
    int brc = gk_npu_b_finalize(&mc->builder, plan_out, plan_cap, &res_out->build_stats);
    if (brc == GK_BUILD_ERR_BUF_SMALL) { rc = GK_MIL_ERR_BUF_SMALL; goto done; }
    if (brc != GK_BUILD_OK) { rc = GK_MIL_ERR_BUILD; goto done; }

    res_out->n_inputs = mc->n_inputs;
    res_out->n_outputs = n_outputs;
    for (uint32_t i = 0u; i < mc->n_inputs; ++i) {
        const mil_sym_t *isym = &mc->syms[mc->input_sym_idx[i]];
        gk_mil_io_desc_t *id = &res_out->inputs[i];
        memcpy(id->name, isym->name, strlen(isym->name) + 1u);
        id->dtype = mil_to_gk_dtype(isym->type.dtype);
        id->rank = isym->type.rank;
        id->ext_idx = isym->ext_idx;
        memcpy(id->dims, isym->type.dims4, sizeof(id->dims));
        id->byte_size = (uint32_t)(type_numel(&isym->type) *
                                   (uint64_t)gk_npu_dtype_elem_bytes(id->dtype));
    }
    res_out->weight_bytes_used = mc->w_used;
    res_out->plan_bytes = res_out->build_stats.plan_bytes;
    rc = GK_MIL_OK;

done:
    if (rc != GK_MIL_OK && mc->err_detail[0] != '\0') {
        memcpy(res_out->err_detail, mc->err_detail, GK_MIL_MAX_NAME);
    }
    free(mc);
    return rc;
}
