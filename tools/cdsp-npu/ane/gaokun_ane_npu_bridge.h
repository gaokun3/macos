/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Layers 1-4 End-to-End ANE -> NPU Bridge Adapter:
 *   gaokun_aned_core (compile/eval/power_vote + H11ANEIn sel 0..6 tunnel)
 *     -> gaokun_npu_runtime (CoreML MIL + BLOBFILE dual-tier compiler,
 *                            SHA-256 .gknpu cache, stateful 3-pass DualProbe)
 *     -> libgaokun_cdsprpc  (gk_remote_handle64_invoke + zero-copy IOSurface
 *                            + resident RO weight/plan DMA + dynamic DMA bounce
 *                            + sandboxed apps_std reverse-RPC + PR #135 quarantine)
 *     -> npu_v68_skel       (Hexagon v68 GKGR graph VM + Block-32 FWHT+W8A8)
 *
 * Pure C11/C++17 header — zero private Apple frameworks or kernel dependencies.
 */
#ifndef GAOKUN_ANE_NPU_BRIDGE_H
#define GAOKUN_ANE_NPU_BRIDGE_H

#include "gaokun_aned_core.h"
#include "gaokun_npu_runtime.h"
#include "libgaokun_cdsprpc.h"

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GK_ANE_BRIDGE_MAX_MIL_BYTES    (16u * 1024u * 1024u)
#define GK_ANE_BRIDGE_MAX_BLOB_BYTES   (64u * 1024u * 1024u)
#define GK_ANE_BRIDGE_DEFAULT_TIMEOUT  5000u

/* Safe inline FastRPC payload ceiling well below GaokunCdsp.h kFrpcFwdBytes (61440 B),
 * leaving >= 12 KiB headroom for FastRPC headers, arg descriptors, and alignment. */
#define GK_ANE_BRIDGE_MAX_INLINE_BYTES 49152u
#define GK_ANE_BRIDGE_SINGLE_BOUNCE_TH 16384u
#define GK_ANE_BRIDGE_PLAN_DMA_THRESH  4096u

/* Acquired backing view for an ANEProgramRequestArgs IOSurfaceID. */
typedef struct gaokun_ane_surface_map {
    uint32_t surface_id;
    uint32_t seed;
    void    *cpu_ptr;
    size_t   byte_size;
    int      read_only;
    uint32_t cdsp_buf_handle; /* 0 = inline user pointer; >0 = pre-imported CDSP handle */
    uint32_t cdsp_offset;
    void    *opaque;          /* resolver-owned token passed back to release_surface */
} gaokun_ane_surface_map_t;

typedef struct gaokun_ane_surface_ops {
    void *ctx;
    int  (*acquire_surface)(void *ctx,
                            uint32_t surface_id,
                            size_t min_bytes,
                            int read_only,
                            gaokun_ane_surface_map_t *out_map);
    void (*release_surface)(void *ctx, gaokun_ane_surface_map_t *map);
} gaokun_ane_surface_ops_t;

/* Per-invocation zero-copy FastRPC transport adapter (gk_frpc_invoke_fn -> libgaokun_cdsprpc). */
typedef struct gaokun_ane_cdsprpc_ctx {
    gk_cdsp_session_t *sess;
    uint64_t           skel_handle;
    uint32_t           timeout_ms;
    int (*lookup_buf)(void *lookup_ctx,
                      const void *pv,
                      size_t len,
                      int is_out,
                      uint32_t *out_buf_handle,
                      uint32_t *out_offset);
    void              *lookup_ctx;
    uint64_t          *zero_copy_hits; /* optional counter incremented per pre-mapped handle hit */
    uint64_t          *dma_bounces;    /* optional counter incremented per dynamic DMA bounce */
} gaokun_ane_cdsprpc_ctx_t;

/* gk_frpc_invoke_fn adapter forwarding GKGR FastRPC calls through libgaokun_cdsprpc,
 * automatically DMA bounce-staging any non-handle args exceeding inline FastRPC budget. */
int32_t gaokun_ane_cdsprpc_invoke(void *transport_ctx, uint32_t sc, gk_remote_arg_t *pra);

typedef struct gaokun_ane_bridge_config {
    gaokun_aned_core_t       *core;               /* required: gaokun_aned_core instance */
    gk_cdsp_session_t        *cdsp_sess;          /* required unless custom_client != NULL */
    uint64_t                  skel_handle;        /* opened libgaokun_htp_v68_skel.so handle */
    uint32_t                  rpc_timeout_ms;     /* 0 -> GK_ANE_BRIDGE_DEFAULT_TIMEOUT */
    uint32_t                  vtcm_budget;        /* 0 -> GK_NPU_DEFAULT_VTCM_BUDGET */
    const gk_frpc_client_t   *custom_client;      /* optional override for fault-injection tests */
    gaokun_ane_surface_ops_t  surface_ops;        /* required: IOSurface acquire/release vtable */
    int                       persist_probe_state;/* 1 -> atomically persist DualProbe transitions */
} gaokun_ane_bridge_config_t;

typedef struct gaokun_ane_bridge_entry {
    int               in_use;
    int               pending_destroy;
    uint32_t          in_exec;
    uint64_t          program_handle;
    char              cache_id[GAOKUN_ANED_MAX_CACHE_ID + 1u];
    gk_npu_program_t *prog;
    /* Lazily staged resident RO DMA buffers for immutable weights & large plans. */
    gk_cdsp_buf_t     hmx_weights_dma;
    gk_cdsp_buf_t     hvx_weights_dma;
    gk_cdsp_buf_t     hmx_plan_dma;
    gk_cdsp_buf_t     hvx_plan_dma;
    pthread_mutex_t   prog_lock;
} gaokun_ane_bridge_entry_t;

typedef struct gaokun_ane_bridge_stats {
    uint64_t           compile_ok;
    uint64_t           compile_rejected;
    uint64_t           cache_loads;
    uint64_t           cache_persists;
    uint64_t           cache_errors;
    uint64_t           eval_ok;
    uint64_t           eval_fail;
    uint64_t           eval_promoted_fast_calls;
    uint64_t           eval_ref_calls;
    uint64_t           zero_copy_buf_hits;
    uint64_t           dma_resident_stages;
    uint64_t           dma_dynamic_bounces;
    uint64_t           power_votes;
    uint32_t           last_power_cap;
    gk_npu_exec_info_t last_exec_info;
} gaokun_ane_bridge_stats_t;

typedef struct gaokun_ane_bridge_prog_status {
    int      resident;
    uint32_t probe_state;
    uint32_t active_tier;
    uint32_t pass_streak;
    uint32_t demotions;
    uint64_t npu_calls;
    uint64_t ref_calls;
    uint64_t npu_fast_calls;
    uint64_t last_total_pcycles;
    uint32_t n_inputs;
    uint32_t n_outputs;
} gaokun_ane_bridge_prog_status_t;

typedef struct gaokun_ane_npu_bridge {
    int                         initialized;
    gaokun_aned_core_t         *core;
    gk_cdsp_session_t          *cdsp_sess;
    uint64_t                    skel_handle;
    uint32_t                    rpc_timeout_ms;
    uint32_t                    vtcm_budget;
    int                         has_custom_client;
    gk_frpc_client_t            custom_client;
    gaokun_ane_surface_ops_t    surface_ops;
    int                         persist_probe_state;

    pthread_mutex_t             lock;
    uint8_t                    *compile_stage_buf;
    size_t                      compile_stage_len;
    gaokun_ane_bridge_entry_t   entries[GAOKUN_ANE_MAX_RESIDENT_MODELS];
    gaokun_ane_bridge_stats_t   stats;
} gaokun_ane_npu_bridge_t;

/* Initialize/destroy bridge state (zero leaks; frees all resident gk_npu_program_t & DMA). */
int  gaokun_ane_bridge_init(gaokun_ane_npu_bridge_t *bridge,
                            const gaokun_ane_bridge_config_t *cfg);
void gaokun_ane_bridge_destroy(gaokun_ane_npu_bridge_t *bridge);

/* Wire bridge callbacks (compile/eval/power_vote) into a gaokun_aned_core_t. */
void gaokun_ane_bridge_attach_core(gaokun_ane_npu_bridge_t *bridge,
                                   gaokun_aned_core_t *core);

/* Populate gaokun_aned_config_t backend hooks before gaokun_aned_core_init(). */
void gaokun_ane_bridge_fill_aned_config(gaokun_ane_npu_bridge_t *bridge,
                                        gaokun_aned_config_t *cfg);

/* Reap bridge-side resident gk_npu_program_t & DMA entries no longer active in core->slots. */
void gaokun_ane_bridge_sync_slots(gaokun_ane_npu_bridge_t *bridge);

/* Thread-safe telemetry queries. */
int  gaokun_ane_bridge_query_program(gaokun_ane_npu_bridge_t *bridge,
                                     uint64_t program_handle,
                                     gaokun_ane_bridge_prog_status_t *out_status);
void gaokun_ane_bridge_get_stats(gaokun_ane_npu_bridge_t *bridge,
                                 gaokun_ane_bridge_stats_t *out_stats);

/* Backend callbacks wired into gaokun_aned_core_t. */
int  gaokun_ane_bridge_compile_cb(void *ctx,
                                  const char *model_dir,
                                  gaokun_aned_model_format_t fmt,
                                  uint32_t qos,
                                  gaokun_aned_compile_out_t *out);
int  gaokun_ane_bridge_eval_cb(void *ctx,
                               const gaokun_ane_parsed_send_req_t *req,
                               uint32_t power_cap);
void gaokun_ane_bridge_power_vote_cb(void *ctx, uint32_t power_cap);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GAOKUN_ANE_NPU_BRIDGE_H */
