/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* L2 CoreML MIL + BLOBFILE ('weight.bin') Offline Frontend -> GKGR Compiler.
 * Pure C11/C++17 host library implementing strict fail-closed MLComputePlan
 * segmentation (unsupported ops / dynamic shapes cleanly return explicit errors
 * so CoreML falls back to MPSGraph / BNNSGraph without silent corruption). */
#ifndef GAOKUN_MIL_FRONTEND_H
#define GAOKUN_MIL_FRONTEND_H

#include <stddef.h>
#include <stdint.h>
#include "gaokun_npu_builder.h"

#ifdef __cplusplus
#define GK_MIL_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
extern "C" {
#else
#define GK_MIL_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define GK_BLOB_STORAGE_VERSION  2u
#define GK_BLOB_METADATA_SENTINEL 0xDEADBEEFu
#define GK_MIL_MAX_IO            16u
#define GK_MIL_MAX_NAME          64u

/* Standard Apple CoreML MILBlob/Blob/BlobDataType.hpp data type IDs */
enum GaokunBlobDtype {
    GK_BLOB_DTYPE_FP16        = 1u,
    GK_BLOB_DTYPE_FP32        = 2u,
    GK_BLOB_DTYPE_UINT8       = 3u,
    GK_BLOB_DTYPE_INT8        = 4u,
    GK_BLOB_DTYPE_BF16        = 5u,
    GK_BLOB_DTYPE_INT16       = 6u,
    GK_BLOB_DTYPE_UINT16      = 7u,
    GK_BLOB_DTYPE_INT4        = 8u,
    GK_BLOB_DTYPE_UINT1       = 9u,
    GK_BLOB_DTYPE_UINT2       = 10u,
    GK_BLOB_DTYPE_UINT4       = 11u,
    GK_BLOB_DTYPE_UINT3       = 12u,
    GK_BLOB_DTYPE_UINT6       = 13u,
    GK_BLOB_DTYPE_INT32       = 14u,
    GK_BLOB_DTYPE_UINT32      = 15u,
    GK_BLOB_DTYPE_FP8_E4M3FN  = 16u,
    GK_BLOB_DTYPE_FP8_E5M2    = 17u,
};

/* Apple CoreML weight.bin 64-byte file header (offset 0) */
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t count;
    uint32_t version; /* Must equal GK_BLOB_STORAGE_VERSION (2) */
    uint8_t  reserved[56];
} gk_blob_storage_hdr_t;

GK_MIL_STATIC_ASSERT(sizeof(gk_blob_storage_hdr_t) == 64u,
                     "gk_blob_storage_hdr_t must be 64 bytes");

/* Apple CoreML weight.bin 64-byte per-tensor metadata entry */
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t sentinel;      /* Must equal GK_BLOB_METADATA_SENTINEL (0xDEADBEEF) */
    uint32_t mil_dtype;     /* GaokunBlobDtype */
    uint64_t size_in_bytes; /* Exact raw payload byte count */
    uint64_t data_offset;   /* Absolute byte offset into weight.bin */
    uint8_t  padding[40];
} gk_blob_metadata_t;

GK_MIL_STATIC_ASSERT(sizeof(gk_blob_metadata_t) == 64u,
                     "gk_blob_metadata_t must be 64 bytes");

enum GaokunMilErr {
    GK_MIL_OK                    = 0,
    GK_MIL_ERR_NULL              = -1,
    GK_MIL_ERR_SYNTAX            = -2,
    GK_MIL_ERR_BLOB              = -3,
    GK_MIL_ERR_UNSUPPORTED_OP    = -4, /* Fail-closed MLComputePlan fallback */
    GK_MIL_ERR_DYNAMIC_SHAPE     = -5, /* Fail-closed MLComputePlan fallback */
    GK_MIL_ERR_UNSUPPORTED_DTYPE = -6,
    GK_MIL_ERR_SHAPE             = -7,
    GK_MIL_ERR_LIMIT             = -8,
    GK_MIL_ERR_BUILD             = -9,
    GK_MIL_ERR_BUF_SMALL         = -10,
};

typedef struct {
    uint32_t vtcm_align;    /* 0 -> GK_NPU_DEFAULT_VTCM_ALIGN (128) */
    uint32_t vtcm_budget;   /* 0 -> GK_NPU_DEFAULT_VTCM_BUDGET (8 MiB) */
    int      use_hmx_fwht;  /* 1 = pack static GEMM/Conv2D weights via Block-32 FWHT W8A8 */
} gk_mil_compile_opts_t;

typedef struct {
    char     name[GK_MIL_MAX_NAME];
    uint16_t dtype;         /* GaokunDataType */
    uint16_t rank;          /* Original MIL rank (1..4) */
    uint32_t ext_idx;       /* EXT_BUF index in compiled GKGR plan */
    uint32_t dims[4];       /* Canonical 4D dims */
    uint32_t byte_size;     /* Packed tensor byte size */
} gk_mil_io_desc_t;

typedef struct {
    uint32_t             n_inputs;
    uint32_t             n_outputs;
    gk_mil_io_desc_t     inputs[GK_MIL_MAX_IO];
    gk_mil_io_desc_t     outputs[GK_MIL_MAX_IO];
    uint32_t             weight_bytes_used; /* Bytes populated in EXT_BUF[0] */
    uint32_t             plan_bytes;        /* Bytes written to plan_out */
    gk_npu_build_stats_t build_stats;
    char                 err_detail[GK_MIL_MAX_NAME];
} gk_mil_compile_result_t;

/* Bounds-checked Apple CoreML BLOBFILE ('weight.bin') entry reader.
 * Validates storage_header version==2, 64B metadata sentinel==0xDEADBEEF,
 * dtype match (when expected_dtype != 0), exact size_in_bytes, and payload bounds. */
int gk_mil_blob_read(const uint8_t *blob,
                     uint32_t blob_bytes,
                     uint64_t meta_offset,
                     uint32_t expected_dtype,
                     uint32_t expected_bytes,
                     const uint8_t **data_out);

/* Compile CoreML MIL text IR + optional BLOBFILE weights into an aligned GKGR plan.
 * EXT_BUF layout emitted by the compiler:
 *   EXT_BUF[0]                     : packed weights/constants (weight_arena_out)
 *   EXT_BUF[1 .. n_inputs]         : graph inputs in func parameter order
 *   EXT_BUF[1+n_in .. n_in+n_out]  : graph outputs in -> (...) return order */
int gk_mil_compile(const char *mil_src,
                   uint32_t mil_len,
                   const uint8_t *blob_data,
                   uint32_t blob_bytes,
                   const gk_mil_compile_opts_t *opts,
                   uint8_t *weight_arena_out,
                   uint32_t weight_arena_cap,
                   uint8_t *plan_out,
                   uint32_t plan_cap,
                   gk_mil_compile_result_t *res_out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#undef GK_MIL_STATIC_ASSERT
#endif /* GAOKUN_MIL_FRONTEND_H */
