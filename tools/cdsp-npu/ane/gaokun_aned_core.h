/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Pure C11/C++17 host-testable core state machine for gaokun-aned:
 *  - Zero-reboot kill switch (/private/var/db/gaokun-ane-disabled)
 *  - Sanitized disk cache directory (/private/var/db/gaokun-ane)
 *  - Bounded 24-model resident LRU table & per-client programHandle ownership
 *  - 60-second idle memory reaper & CDSP power vote tracking
 *  - Fail-closed compile/load/eval hooks for CoreML MLComputePlan fallback
 *  - H11ANEIn sel 0..6 tunnel dispatcher with 64 B sync + 13-arg FrameDone async
 */
#ifndef GAOKUN_ANED_CORE_H
#define GAOKUN_ANED_CORE_H

#include "gaokun_ane_abi.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GAOKUN_ANED_MAX_CACHE_ID      128u
#define GAOKUN_ANED_MAX_PATH          512u
#define GAOKUN_ANED_MAX_DETAIL        128u
#define GAOKUN_ANED_CACHE_MAGIC       0x55504E4B47334B47ULL /* "GK3GKNPU" */
#define GAOKUN_ANED_CACHE_VERSION     1u

/* On-disk compiled artifact header stored in <cache_dir>/<cache_id>.gknpu */
typedef struct __attribute__((packed, aligned(8))) gaokun_aned_cache_hdr {
    uint64_t magic;
    uint32_t version;
    uint32_t num_inputs;
    uint32_t num_outputs;
    uint32_t plan_bytes;
    int8_t   queue_depth;
    uint8_t  reserved[7];
} gaokun_aned_cache_hdr_t;

#ifdef __cplusplus
static_assert(sizeof(gaokun_aned_cache_hdr_t) == 32u, "cache header must be 32 bytes");
#else
_Static_assert(sizeof(gaokun_aned_cache_hdr_t) == 32u, "cache header must be 32 bytes");
#endif

typedef enum gaokun_aned_model_format {
    GAOKUN_ANED_FMT_UNKNOWN   = 0,
    GAOKUN_ANED_FMT_MLPROGRAM = 1, /* model.mil (+ optional weights/weight.bin) */
    GAOKUN_ANED_FMT_ESPRESSO  = 2, /* model.espresso.net */
} gaokun_aned_model_format_t;

typedef struct gaokun_aned_compile_out {
    uint32_t num_inputs;
    uint32_t num_outputs;
    int8_t   queue_depth;
    uint8_t  pad[3];
    uint32_t plan_bytes;           /* optional serialized .gknpu payload length */
    const uint8_t *plan_data;      /* borrowed buffer valid during compile callback */
    int32_t  ane_err_code;         /* GAOKUN_ANE_ERR_* on failure */
    char     detail[GAOKUN_ANED_MAX_DETAIL];
} gaokun_aned_compile_out_t;

/* Optional backend callbacks (NULL = strictly fail-closed offline scaffold). */
typedef int (*gaokun_aned_compile_fn)(void *ctx,
                                      const char *model_dir,
                                      gaokun_aned_model_format_t fmt,
                                      uint32_t qos,
                                      gaokun_aned_compile_out_t *out);

typedef int (*gaokun_aned_eval_fn)(void *ctx,
                                   const gaokun_ane_parsed_send_req_t *req,
                                   uint32_t power_cap);

typedef void (*gaokun_aned_power_vote_fn)(void *ctx, uint32_t power_cap);

typedef struct gaokun_aned_config {
    const char *bypass_flag_path; /* NULL -> GAOKUN_ANE_BYPASS_FLAG_PATH */
    const char *cache_dir;        /* NULL -> GAOKUN_ANE_CACHE_DIR */
    uint64_t    idle_reap_ns;     /* 0    -> GAOKUN_ANE_IDLE_REAP_NS (60 s) */
    gaokun_aned_compile_fn    compile_fn;
    gaokun_aned_eval_fn       eval_fn;
    gaokun_aned_power_vote_fn power_vote_fn;
    void       *backend_ctx;
} gaokun_aned_config_t;

typedef struct gaokun_aned_resident_slot {
    int      in_use;
    int      pending_release;
    uint64_t program_handle;
    uint64_t client_id;
    uint64_t last_used_ns;
    uint32_t owner_pid;
    uint32_t num_inputs;
    uint32_t num_outputs;
    uint32_t inflight;
    int8_t   queue_depth;
    char     cache_id[GAOKUN_ANED_MAX_CACHE_ID + 1u];
} gaokun_aned_resident_slot_t;

typedef struct gaokun_aned_stats {
    uint64_t compile_ok;
    uint64_t compile_fail;
    uint64_t compile_bypassed;
    uint64_t load_ok;
    uint64_t load_fail;
    uint64_t unload_count;
    uint64_t client_disconnect_cleanups;
    uint64_t lru_evictions;
    uint64_t idle_reaps;
    uint64_t tunnel_requests;
    uint64_t tunnel_errors;
    uint64_t eval_ok;
    uint64_t eval_fail;
} gaokun_aned_stats_t;

typedef struct gaokun_aned_core {
    char     bypass_flag_path[GAOKUN_ANED_MAX_PATH];
    char     cache_dir[GAOKUN_ANED_MAX_PATH];
    uint64_t idle_reap_ns;
    uint64_t next_program_handle;
    uint64_t next_client_id;
    uint64_t last_activity_ns;
    uint32_t current_power_cap;
    int      thermal_throttled;
    int      silent_running;
    int      self_routing_disabled;

    gaokun_aned_compile_fn    compile_fn;
    gaokun_aned_eval_fn       eval_fn;
    gaokun_aned_power_vote_fn power_vote_fn;
    void                     *backend_ctx;

    gaokun_aned_resident_slot_t slots[GAOKUN_ANE_MAX_RESIDENT_MODELS];
    gaokun_aned_stats_t         stats;
} gaokun_aned_core_t;

typedef struct gaokun_aned_result {
    int      ok;
    int32_t  ane_err_code; /* 0 on success, GAOKUN_ANE_ERR_* on failure */
    uint64_t program_handle;
    uint64_t intermediate_buffer_handle;
    uint32_t num_inputs;
    uint32_t num_outputs;
    int8_t   queue_depth;
    char     cache_id[GAOKUN_ANED_MAX_CACHE_ID + 1u];
    char     detail[GAOKUN_ANED_MAX_DETAIL];
} gaokun_aned_result_t;

/* Process-level recursion guard (Pitfall #8: prevent gaokun-aned from routing back to itself). */
void gaokun_aned_disable_self_ane_routing(gaokun_aned_core_t *core);

/* Initialize core state and ensure cache_dir exists (returns 1 on success, 0 on invalid config). */
int gaokun_aned_core_init(gaokun_aned_core_t *core, const gaokun_aned_config_t *cfg);

/* Allocate a globally unique non-zero client_id across all MachService listeners. */
uint64_t gaokun_aned_alloc_client_id(gaokun_aned_core_t *core);

/* Returns 1 if /private/var/db/gaokun-ane-disabled (or configured bypass path) exists. */
int gaokun_aned_is_bypassed(const gaokun_aned_core_t *core);

/* Strict cache_id validator: [A-Za-z0-9._-]{1,128}, no path separators or '..' or leading '.'. */
int gaokun_aned_valid_cache_id(const char *cache_id);

/* Build safe "<cache_dir>/<cache_id>.gknpu" path (returns 1 on success, 0 on invalid/overflow). */
int gaokun_aned_cache_file_path(const gaokun_aned_core_t *core,
                                const char *cache_id,
                                char *out_path,
                                size_t out_cap);

/* Inspect a model directory for model.mil or model.espresso.net. */
gaokun_aned_model_format_t gaokun_aned_detect_model_format(const char *model_dir);

/* Control-plane operations corresponding to _ANEDaemonProtocol selectors. */
void gaokun_aned_compile(gaokun_aned_core_t *core,
                         const char *model_dir,
                         const char *requested_cache_id,
                         uint32_t qos,
                         uint64_t now_ns,
                         gaokun_aned_result_t *out);

void gaokun_aned_load(gaokun_aned_core_t *core,
                      uint64_t client_id,
                      uint32_t owner_pid,
                      const char *model_dir,
                      const char *cache_id,
                      uint32_t qos,
                      uint64_t now_ns,
                      gaokun_aned_result_t *out);

void gaokun_aned_unload(gaokun_aned_core_t *core,
                        uint64_t client_id,
                        uint64_t program_handle,
                        gaokun_aned_result_t *out);

int gaokun_aned_compiled_exists(const gaokun_aned_core_t *core,
                                const char *cache_id);

int gaokun_aned_purge_cache_id(gaokun_aned_core_t *core,
                               const char *cache_id);

/* Release all resident programHandles belonging to a disconnected NSXPC client. */
uint32_t gaokun_aned_client_disconnected(gaokun_aned_core_t *core,
                                         uint64_t client_id);

/* Evict idle resident slots (>= idle_reap_ns, inflight == 0) and drop power vote to SLEEP. */
uint32_t gaokun_aned_reap_idle(gaokun_aned_core_t *core, uint64_t now_ns);

uint32_t gaokun_aned_resident_count(const gaokun_aned_core_t *core);

/* Dispatch a kernel H11ANEIn tunnel request (sel 0..6) and populate tunnel response. */
void gaokun_aned_handle_tunnel_req(gaokun_aned_core_t *core,
                                   const gaokun_ane_uc_tunnel_req_t *req,
                                   uint64_t now_ns,
                                   gaokun_ane_uc_tunnel_resp_t *resp);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GAOKUN_ANED_CORE_H */
