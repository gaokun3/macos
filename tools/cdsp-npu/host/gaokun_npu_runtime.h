/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Unified L2 NPU Runtime C ABI (`libgaokun_npu` core):
 *   - CoreML MIL + BLOBFILE dual-tier compilation (HMX FWHT+W8A8 + HVX/CPU ref)
 *   - Integrity-verified persistent `.gknpu` disk cache (SHA-256 + ABI version + O_NOFOLLOW)
 *   - Stateful 3-Pass DualProbe promotion/demotion gate driving any gk_frpc_invoke_fn
 *   - Zero-reboot kill-switch bypass (e.g. /private/var/db/gaokun-ane-disabled) */
#ifndef GAOKUN_NPU_RUNTIME_H
#define GAOKUN_NPU_RUNTIME_H

#include <stddef.h>
#include <stdint.h>
#include "gaokun_fastrpc_runner.h"
#include "gaokun_mil_frontend.h"
#include "npu_fwht_w8a8.h"

#ifdef __cplusplus
#define GK_RT_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
extern "C" {
#else
#define GK_RT_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define GK_NPU_CACHE_MAGIC       0x55504E47u /* "GNPU" */
#define GK_NPU_CACHE_ABI_VERSION 0x00010000u
#define GK_NPU_CACHE_MAX_BYTES   (64u * 1024u * 1024u)
#define GK_NPU_KILL_SWITCH_MAX   256u

enum GaokunRuntimeErr {
    GK_RT_OK                = 0,
    GK_RT_ERR_NULL          = -1,
    GK_RT_ERR_DISABLED      = -2, /* Emergency kill-switch file present */
    GK_RT_ERR_COMPILE       = -3, /* MIL/BLOBFILE compilation rejected (see mil_rc) */
    GK_RT_ERR_IO            = -4, /* Disk cache open/read/write/rename failure */
    GK_RT_ERR_CACHE_INVALID = -5, /* Magic/ABI/SHA-256/bounds/symlink validation failed */
    GK_RT_ERR_ARG           = -6, /* Invalid input/output views or overlapping buffers */
    GK_RT_ERR_EXEC          = -7, /* Execution failed on both NPU and CPU fallback */
    GK_RT_ERR_NOMEM         = -8,
};

/* Packed on-disk `.gknpu` cache file header (128 bytes).
 * `payload_sha256` covers bytes [76 .. file_size) (everything after payload_sha256). */
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;              /* +0x00: GK_NPU_CACHE_MAGIC */
    uint32_t cache_abi;          /* +0x04: GK_NPU_CACHE_ABI_VERSION */
    uint32_t graph_abi;          /* +0x08: GAOKUN_NPU_GRAPH_VERSION */
    uint8_t  model_sha256[32];   /* +0x0C: SHA-256(abi || mil || blob) */
    uint8_t  payload_sha256[32]; /* +0x2C: SHA-256(header[0x4C..0x80) || io_descs || plans || weights) */
    uint32_t probe_state;        /* +0x4C: GaokunDualProbeState */
    uint32_t probe_active_tier;  /* +0x50: GK_PROBE_HMX or GK_PROBE_HVX_F16 */
    uint32_t probe_pass_streak;  /* +0x54 */
    uint32_t probe_total_checks; /* +0x58 */
    uint32_t probe_demotions;    /* +0x5C */
    uint32_t n_inputs;           /* +0x60 */
    uint32_t n_outputs;          /* +0x64 */
    uint32_t hmx_plan_bytes;     /* +0x68 */
    uint32_t hmx_weight_bytes;   /* +0x6C */
    uint32_t hmx_vtcm_bytes;     /* +0x70 */
    uint32_t hvx_plan_bytes;     /* +0x74 */
    uint32_t hvx_weight_bytes;   /* +0x78 */
    uint32_t hvx_vtcm_bytes;     /* +0x7C */
} gk_npu_cache_hdr_t;

GK_RT_STATIC_ASSERT(sizeof(gk_npu_cache_hdr_t) == 128u,
                    "gk_npu_cache_hdr_t must be 128 bytes");

typedef struct {
    uint32_t    vtcm_align;       /* 0 -> 128 */
    uint32_t    vtcm_budget;      /* 0 -> 8 MiB */
    const char *kill_switch_path; /* Optional bypass file path (NULL = none) */
} gk_npu_runtime_opts_t;

typedef struct {
    uint8_t          model_sha256[32];
    uint32_t         n_inputs;
    uint32_t         n_outputs;
    gk_mil_io_desc_t inputs[GK_MIL_MAX_IO];
    gk_mil_io_desc_t outputs[GK_MIL_MAX_IO];
    uint8_t         *hmx_plan;
    uint32_t         hmx_plan_bytes;
    uint32_t         hmx_vtcm_bytes;
    uint8_t         *hmx_weights;
    uint32_t         hmx_weight_bytes;
    uint8_t         *hvx_plan;
    uint32_t         hvx_plan_bytes;
    uint32_t         hvx_vtcm_bytes;
    uint8_t         *hvx_weights;
    uint32_t         hvx_weight_bytes;
    gk_dual_probe_t  probe;
    uint64_t         npu_calls;
    uint64_t         ref_calls;
    uint64_t         npu_fast_calls;
    uint64_t         last_total_pcycles;
    char             kill_switch_path[GK_NPU_KILL_SWITCH_MAX];
} gk_npu_program_t;

typedef struct {
    uint32_t probe_state_after;
    uint32_t active_tier_after;
    int      used_npu;       /* 1 if caller outputs came from NPU, 0 if from CPU ref */
    int      ran_ref;        /* 1 if CPU reference ran during this invocation */
    int32_t  frpc_rc;        /* FastRPC status (0 = GK_AEE_SUCCESS) */
    int32_t  graph_rc;       /* GKGR execution status */
    uint64_t total_pcycles;  /* Hexagon c31:30 cycles if NPU ran */
} gk_npu_exec_info_t;

/* Self-contained FIPS 180-4 SHA-256 helpers (zero external crypto dependencies). */
void gk_npu_sha256(const uint8_t *data, size_t len, uint8_t out_hash[32]);
void gk_npu_sha256_model(const char *mil_src, uint32_t mil_len,
                         const uint8_t *blob_data, uint32_t blob_bytes,
                         uint8_t out_hash[32]);

/* Compile CoreML MIL + BLOBFILE into a dual-tier (HMX + HVX/CPU ref) program. */
int gk_npu_runtime_compile_mil(const char *mil_src,
                               uint32_t mil_len,
                               const uint8_t *blob_data,
                               uint32_t blob_bytes,
                               const gk_npu_runtime_opts_t *opts,
                               gk_npu_program_t **prog_out,
                               int *mil_rc_out,
                               char err_detail_out[GK_MIL_MAX_NAME]);

void gk_npu_program_destroy(gk_npu_program_t *prog);

/* Atomic integrity-verified persistent `.gknpu` disk cache save & load. */
int gk_npu_cache_save(const gk_npu_program_t *prog, const char *cache_path);
int gk_npu_cache_load(const char *cache_path,
                      const uint8_t expected_model_sha256[32],
                      const gk_npu_runtime_opts_t *opts,
                      gk_npu_program_t **prog_out);

/* Execute compiled program through stateful 3-Pass DualProbe gate & FastRPC client. */
int gk_npu_runtime_exec(gk_npu_program_t *prog,
                        const gk_frpc_client_t *client,
                        const gaokun_npu_buf_view_t *inputs, uint32_t n_inputs,
                        const gaokun_npu_buf_view_t *outputs, uint32_t n_outputs,
                        gk_npu_exec_info_t *info_out);

#ifdef __cplusplus
} /* extern "C" */
#endif

#undef GK_RT_STATIC_ASSERT
#endif /* GAOKUN_NPU_RUNTIME_H */
