/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Layers 1-4 End-to-End ANE -> NPU Bridge Adapter implementation.
 */
#include "gaokun_ane_npu_bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static _Atomic uint64_t g_bridge_tmp_seq = 0ULL;

typedef struct detached_entry_res {
    gk_npu_program_t *prog;
    gk_cdsp_buf_t     dma_bufs[4];
} detached_entry_res_t;

static void detach_entry_locked(gaokun_ane_bridge_entry_t *e, detached_entry_res_t *out) {
    memset(out, 0, sizeof(*out));
    out->prog = e->prog;
    out->dma_bufs[0] = e->hmx_weights_dma;
    out->dma_bufs[1] = e->hvx_weights_dma;
    out->dma_bufs[2] = e->hmx_plan_dma;
    out->dma_bufs[3] = e->hvx_plan_dma;

    e->prog = NULL;
    memset(&e->hmx_weights_dma, 0, sizeof(e->hmx_weights_dma));
    memset(&e->hvx_weights_dma, 0, sizeof(e->hvx_weights_dma));
    memset(&e->hmx_plan_dma, 0, sizeof(e->hmx_plan_dma));
    memset(&e->hvx_plan_dma, 0, sizeof(e->hvx_plan_dma));
    e->in_use = 0;
    e->pending_destroy = 0;
    e->program_handle = 0ULL;
    e->cache_id[0] = '\0';
}

/* Release detached entry DMA buffers (honoring PR #135 quarantine inside gk_cdsp_unmap_buf)
 * and destroy the compiled runtime program outside bridge->lock. */
static void free_detached_entry(gk_cdsp_session_t *sess, detached_entry_res_t *res) {
    if (sess) {
        for (uint32_t k = 0u; k < 4u; ++k) {
            if (res->dma_bufs[k].buf_handle != 0u) {
                (void)gk_cdsp_unmap_buf(sess, &res->dma_bufs[k]);
                memset(&res->dma_bufs[k], 0, sizeof(res->dma_bufs[k]));
            }
        }
    }
    if (res->prog) {
        gk_npu_program_destroy(res->prog);
        res->prog = NULL;
    }
}

static void set_compile_err(gaokun_aned_compile_out_t *out, int32_t code, const char *detail) {
    if (!out) return;
    out->ane_err_code = code;
    if (detail && detail[0] != '\0') {
        snprintf(out->detail, sizeof(out->detail), "%s", detail);
    } else {
        out->detail[0] = '\0';
    }
}

static int read_fd_exact(int fd, uint8_t *dst, size_t len) {
    size_t got = 0u;
    while (got < len) {
        ssize_t r = read(fd, dst + got, len - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (r == 0) return 0;
        got += (size_t)r;
    }
    return 1;
}

static int write_fd_all(int fd, const uint8_t *src, size_t len) {
    size_t done = 0u;
    while (done < len) {
        ssize_t w = write(fd, src + done, len - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        done += (size_t)w;
    }
    return 1;
}

/* Safely read a regular file inside an already-opened directory FD (no symlink traversal). */
static int read_regular_at(int dir_fd,
                           const char *name,
                           size_t min_bytes,
                           size_t max_bytes,
                           int nul_terminate,
                           uint8_t **out_buf,
                           uint32_t *out_len,
                           int *out_enoent) {
    *out_buf = NULL;
    *out_len = 0u;
    if (out_enoent) *out_enoent = 0;

    int fd = openat(dir_fd, name, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        if (errno == ENOENT && out_enoent) *out_enoent = 1;
        return 0;
    }
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size < (uint64_t)min_bytes ||
        (uint64_t)st.st_size > (uint64_t)max_bytes ||
        (uint64_t)st.st_size > 0xffffffffULL) {
        (void)close(fd);
        return 0;
    }
    const size_t sz = (size_t)st.st_size;
    const size_t alloc_sz = sz + (nul_terminate ? 1u : 0u);
    uint8_t *buf = (uint8_t *)malloc(alloc_sz > 0u ? alloc_sz : 1u);
    if (!buf) {
        (void)close(fd);
        return 0;
    }
    if (sz > 0u && !read_fd_exact(fd, buf, sz)) {
        free(buf);
        (void)close(fd);
        return 0;
    }
    if (nul_terminate) buf[sz] = '\0';
    (void)close(fd);
    *out_buf = buf;
    *out_len = (uint32_t)sz;
    return 1;
}

static int make_stage_path(const char *cache_dir, const char *tag, char *out, size_t cap) {
    if (!cache_dir || cache_dir[0] == '\0') return 0;
    struct stat st;
    if (stat(cache_dir, &st) != 0) {
        if (mkdir(cache_dir, 0750) != 0 && errno != EEXIST) return 0;
    } else if (!S_ISDIR(st.st_mode)) {
        return 0;
    }
    uint64_t seq = atomic_fetch_add_explicit(&g_bridge_tmp_seq, 1ULL, memory_order_relaxed) + 1ULL;
    int n = snprintf(out, cap, "%s/.%s.%ld.%llu.gknpu",
                     cache_dir, tag, (long)getpid(), (unsigned long long)seq);
    return (n > 0 && (size_t)n < cap) ? 1 : 0;
}

static uint32_t program_max_fastrpc_args(const gk_npu_program_t *prog) {
    const uint32_t hmx_vtcm_arg = (prog->hmx_vtcm_bytes > GK_FRPC_STATIC_VTCM_BYTES) ? 1u : 0u;
    const uint32_t hvx_vtcm_arg = (prog->hvx_vtcm_bytes > GK_FRPC_STATIC_VTCM_BYTES) ? 1u : 0u;
    const uint32_t extra_vtcm = (hmx_vtcm_arg > hvx_vtcm_arg) ? hmx_vtcm_arg : hvx_vtcm_arg;
    /* FastRPC EXEC_GRAPH args: [req, plan, weights, in_0..n_in-1] + [resp, out_0..n_out-1, opt_vtcm] */
    return 4u + prog->n_inputs + prog->n_outputs + extra_vtcm;
}

static int32_t map_mil_rc_to_ane_err(int rt_rc, int mil_rc) {
    if (rt_rc == GK_RT_ERR_DISABLED) return GAOKUN_ANE_ERR_NOT_SUPPORTED;
    if (rt_rc == GK_RT_ERR_NOMEM) return GAOKUN_ANE_ERR_PROGRAM_TOO_LARGE;
    switch (mil_rc) {
    case GK_MIL_ERR_UNSUPPORTED_OP:
    case GK_MIL_ERR_DYNAMIC_SHAPE:
    case GK_MIL_ERR_UNSUPPORTED_DTYPE:
        return GAOKUN_ANE_ERR_NOT_SUPPORTED;
    case GK_MIL_ERR_LIMIT:
    case GK_MIL_ERR_BUF_SMALL:
        return GAOKUN_ANE_ERR_PROGRAM_TOO_LARGE;
    case GK_MIL_ERR_SYNTAX:
    case GK_MIL_ERR_BLOB:
    case GK_MIL_ERR_SHAPE:
        return GAOKUN_ANE_ERR_INVALID_MODEL;
    default:
        return GAOKUN_ANE_ERR_PROGRAM_CREATION;
    }
}

/* Serialize gk_npu_program_t into a freshly allocated buffer via gk_npu_cache_save(). */
static int serialize_runtime_program(const char *cache_dir,
                                     const gk_npu_program_t *prog,
                                     uint8_t **out_bytes,
                                     uint32_t *out_len) {
    *out_bytes = NULL;
    *out_len = 0u;
    char tmp_path[GAOKUN_ANED_MAX_PATH + 64u];
    if (!make_stage_path(cache_dir, "rt_ser", tmp_path, sizeof(tmp_path))) return 0;

    if (gk_npu_cache_save(prog, tmp_path) != GK_RT_OK) {
        (void)unlink(tmp_path);
        return 0;
    }

    int fd = open(tmp_path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) {
        (void)unlink(tmp_path);
        return 0;
    }
    struct stat st;
    int ok = 0;
    if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode) &&
        st.st_size >= (off_t)sizeof(gk_npu_cache_hdr_t) &&
        (uint64_t)st.st_size <= (uint64_t)GK_NPU_CACHE_MAX_BYTES) {
        size_t sz = (size_t)st.st_size;
        uint8_t *buf = (uint8_t *)malloc(sz);
        if (buf) {
            if (read_fd_exact(fd, buf, sz)) {
                *out_bytes = buf;
                *out_len = (uint32_t)sz;
                ok = 1;
            } else {
                free(buf);
            }
        }
    }
    (void)close(fd);
    (void)unlink(tmp_path);
    return ok;
}

/* Load and integrity-verify a gk_npu_program_t embedded in <cache_dir>/<cache_id>.gknpu. */
static int load_runtime_from_aned_cache(const gaokun_ane_npu_bridge_t *bridge,
                                        const char *cache_id,
                                        uint32_t expected_in,
                                        uint32_t expected_out,
                                        gk_npu_program_t **prog_out) {
    *prog_out = NULL;
    char cache_path[GAOKUN_ANED_MAX_PATH];
    if (!gaokun_aned_cache_file_path(bridge->core, cache_id, cache_path, sizeof(cache_path))) {
        return 0;
    }

    int fd = open(cache_path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;

    struct stat st;
    const uint64_t min_sz = (uint64_t)sizeof(gaokun_aned_cache_hdr_t) +
                            (uint64_t)sizeof(gk_npu_cache_hdr_t);
    const uint64_t max_sz = (uint64_t)sizeof(gaokun_aned_cache_hdr_t) +
                            (uint64_t)GK_NPU_CACHE_MAX_BYTES;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
        (uint64_t)st.st_size < min_sz || (uint64_t)st.st_size > max_sz) {
        (void)close(fd);
        return 0;
    }

    gaokun_aned_cache_hdr_t outer;
    if (!read_fd_exact(fd, (uint8_t *)&outer, sizeof(outer))) {
        (void)close(fd);
        return 0;
    }
    if (outer.magic != GAOKUN_ANED_CACHE_MAGIC ||
        outer.version != GAOKUN_ANED_CACHE_VERSION ||
        outer.num_inputs != expected_in ||
        outer.num_outputs != expected_out ||
        outer.plan_bytes < sizeof(gk_npu_cache_hdr_t) ||
        (uint64_t)sizeof(outer) + (uint64_t)outer.plan_bytes != (uint64_t)st.st_size) {
        (void)close(fd);
        return 0;
    }

    uint8_t *payload = (uint8_t *)malloc(outer.plan_bytes);
    if (!payload) {
        (void)close(fd);
        return 0;
    }
    if (!read_fd_exact(fd, payload, outer.plan_bytes)) {
        free(payload);
        (void)close(fd);
        return 0;
    }
    (void)close(fd);

    gk_npu_cache_hdr_t rt_hdr;
    memcpy(&rt_hdr, payload, sizeof(rt_hdr));
    if (rt_hdr.magic != GK_NPU_CACHE_MAGIC ||
        rt_hdr.cache_abi != GK_NPU_CACHE_ABI_VERSION ||
        rt_hdr.n_inputs != expected_in ||
        rt_hdr.n_outputs != expected_out) {
        free(payload);
        return 0;
    }

    char tmp_path[GAOKUN_ANED_MAX_PATH + 64u];
    if (!make_stage_path(bridge->core->cache_dir, "rt_load", tmp_path, sizeof(tmp_path))) {
        free(payload);
        return 0;
    }
    int tfd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (tfd < 0) {
        free(payload);
        return 0;
    }
    int wok = write_fd_all(tfd, payload, outer.plan_bytes);
    if (close(tfd) != 0) wok = 0;
    free(payload);
    if (!wok) {
        (void)unlink(tmp_path);
        return 0;
    }

    gk_npu_runtime_opts_t rt_opts;
    memset(&rt_opts, 0, sizeof(rt_opts));
    rt_opts.vtcm_budget = bridge->vtcm_budget;
    rt_opts.kill_switch_path = bridge->core->bypass_flag_path;

    gk_npu_program_t *prog = NULL;
    int rc = gk_npu_cache_load(tmp_path, rt_hdr.model_sha256, &rt_opts, &prog);
    (void)unlink(tmp_path);
    if (rc != GK_RT_OK || !prog) return 0;

    if (prog->n_inputs != expected_in || prog->n_outputs != expected_out ||
        program_max_fastrpc_args(prog) > GAOKUN_CDSP_MAX_INVOKE_ARGS) {
        gk_npu_program_destroy(prog);
        return 0;
    }
    *prog_out = prog;
    return 1;
}

/* Atomically persist updated DualProbe state back into <cache_dir>/<cache_id>.gknpu. */
static int persist_runtime_to_aned_cache(const gaokun_ane_npu_bridge_t *bridge,
                                         const char *cache_id,
                                         int8_t queue_depth,
                                         const gk_npu_program_t *prog) {
    char dst_path[GAOKUN_ANED_MAX_PATH];
    if (!gaokun_aned_cache_file_path(bridge->core, cache_id, dst_path, sizeof(dst_path))) {
        return 0;
    }

    uint8_t *rt_bytes = NULL;
    uint32_t rt_len = 0u;
    if (!serialize_runtime_program(bridge->core->cache_dir, prog, &rt_bytes, &rt_len)) {
        return 0;
    }

    gaokun_aned_cache_hdr_t outer;
    memset(&outer, 0, sizeof(outer));
    outer.magic = GAOKUN_ANED_CACHE_MAGIC;
    outer.version = GAOKUN_ANED_CACHE_VERSION;
    outer.num_inputs = prog->n_inputs;
    outer.num_outputs = prog->n_outputs;
    outer.plan_bytes = rt_len;
    outer.queue_depth = (queue_depth > 0) ? queue_depth : 1;

    char tmp_path[GAOKUN_ANED_MAX_PATH + 64u];
    if (!make_stage_path(bridge->core->cache_dir, "rt_persist", tmp_path, sizeof(tmp_path))) {
        free(rt_bytes);
        return 0;
    }
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0640);
    if (fd < 0) {
        free(rt_bytes);
        return 0;
    }
    int ok = write_fd_all(fd, (const uint8_t *)&outer, sizeof(outer)) &&
             write_fd_all(fd, rt_bytes, rt_len);
    free(rt_bytes);
    if (close(fd) != 0) ok = 0;
    if (!ok || rename(tmp_path, dst_path) != 0) {
        (void)unlink(tmp_path);
        return 0;
    }
    return 1;
}

/* =========================================================================
 * FastRPC Transport Adapter: gk_frpc_invoke_fn -> libgaokun_cdsprpc
 *   - Uses pre-mapped zero-copy IOSurfaces & resident RO weight/plan DMA
 *   - Automatically DMA bounce-stages any remaining non-handle args that would
 *     exceed GK_ANE_BRIDGE_MAX_INLINE_BYTES (well below 61440 B kFrpcFwdBytes)
 * ========================================================================= */
static int32_t map_errno_to_aee(int rc) {
    if (rc == 0) return GK_AEE_SUCCESS;
    if (rc == -EINVAL) return GK_AEE_EBADPARM;
    if (rc == -ENOMEM) return GK_AEE_ENOMEMORY;
    if (rc == -EBUSY) return GK_AEE_EBADSTATE;
    return GK_AEE_EFAILED;
}

int32_t gaokun_ane_cdsprpc_invoke(void *transport_ctx, uint32_t sc, gk_remote_arg_t *pra) {
    gaokun_ane_cdsprpc_ctx_t *ctx = (gaokun_ane_cdsprpc_ctx_t *)transport_ctx;
    if (!ctx || !ctx->sess || ctx->skel_handle == 0ULL ||
        ctx->skel_handle > 0xffffffffULL ||
        (uint32_t)ctx->skel_handle == GK_FASTRPC_HANDLE_INIT) {
        return GK_AEE_EBADPARM;
    }

    const uint32_t n_in = GK_SC_INBUFS(sc);
    const uint32_t n_out = GK_SC_OUTBUFS(sc);
    const uint32_t n_inh = GK_SC_INHANDLES(sc);
    const uint32_t n_outh = GK_SC_OUTHANDLES(sc);
    if (n_inh != 0u || n_outh != 0u) return GK_AEE_EBADPARM;
    const uint32_t n_args = n_in + n_out;
    if (n_args > GAOKUN_CDSP_MAX_INVOKE_ARGS) return GK_AEE_EBADPARM;
    if (n_args > 0u && !pra) return GK_AEE_EBADPARM;

    for (uint32_t i = 0u; i < n_args; ++i) {
        if (pra[i].buf.nLen > 0u && !pra[i].buf.pv) return GK_AEE_EBADPARM;
    }

    gk_cdsp_rpc_arg_t rpc_args[GAOKUN_CDSP_MAX_INVOKE_ARGS];
    gk_cdsp_buf_t bounce[GAOKUN_CDSP_MAX_INVOKE_ARGS];
    memset(rpc_args, 0, sizeof(rpc_args));
    memset(bounce, 0, sizeof(bounce));

    uint32_t inline_used = 0u;
    for (uint32_t i = 0u; i < n_args; ++i) {
        const size_t len = pra[i].buf.nLen;
        rpc_args[i].pv = pra[i].buf.pv;
        rpc_args[i].nLen = len;
        if (len == 0u) continue;

        if (ctx->lookup_buf) {
            uint32_t bh = 0u;
            uint32_t off = 0u;
            if (ctx->lookup_buf(ctx->lookup_ctx, pra[i].buf.pv, len,
                                (i >= n_in) ? 1 : 0, &bh, &off) && bh != 0u) {
                rpc_args[i].buf_handle = bh;
                rpc_args[i].offset = off;
                if (ctx->zero_copy_hits) (*ctx->zero_copy_hits)++;
                continue;
            }
        }

        /* Enforce GaokunCdsp kFrpcFwdBytes (61440 B) by dynamically DMA bounce-staging
         * any large non-handle arg (DualProbe cand_views[], caller_vtcm > 256 KiB, etc.). */
        const int need_bounce =
            (len > (size_t)GK_ANE_BRIDGE_SINGLE_BOUNCE_TH) ||
            (len > (size_t)(GK_ANE_BRIDGE_MAX_INLINE_BYTES - inline_used));
        if (need_bounce) {
            const int ro = (i < n_in) ? 1 : 0;
            const int arc = gk_cdsp_alloc_dma(ctx->sess, len, ro, &bounce[i]);
            if (arc != 0) {
                for (uint32_t k = 0u; k < i; ++k) {
                    if (bounce[k].buf_handle != 0u) {
                        (void)gk_cdsp_unmap_buf(ctx->sess, &bounce[k]);
                    }
                }
                return map_errno_to_aee(arc);
            }
            if (ro) {
                memcpy(bounce[i].cpu_ptr, pra[i].buf.pv, len);
            }
            rpc_args[i].pv = bounce[i].cpu_ptr;
            rpc_args[i].buf_handle = bounce[i].buf_handle;
            rpc_args[i].offset = 0u;
            if (ctx->dma_bounces) (*ctx->dma_bounces)++;
        } else {
            inline_used += (uint32_t)len;
        }
    }

    const uint32_t timeout = (ctx->timeout_ms != 0u) ? ctx->timeout_ms : GK_ANE_BRIDGE_DEFAULT_TIMEOUT;
    int32_t dsp_rv = GK_AEE_EFAILED;
    const int rc = gk_remote_handle64_invoke(ctx->sess, ctx->skel_handle, sc,
                                             rpc_args, timeout, &dsp_rv);
    if (rc == 0) {
        for (uint32_t i = n_in; i < n_args; ++i) {
            if (bounce[i].buf_handle != 0u && bounce[i].cpu_ptr && pra[i].buf.nLen > 0u) {
                memcpy(pra[i].buf.pv, bounce[i].cpu_ptr, pra[i].buf.nLen);
            }
        }
    }
    /* Unmap bounce buffers (gk_cdsp_unmap_buf honors PR #135 quarantine automatically). */
    for (uint32_t i = 0u; i < n_args; ++i) {
        if (bounce[i].buf_handle != 0u) {
            (void)gk_cdsp_unmap_buf(ctx->sess, &bounce[i]);
        }
    }

    if (rc == 0) return GK_AEE_SUCCESS;
    if (rc == -EIO && dsp_rv != 0) return dsp_rv;
    return map_errno_to_aee(rc);
}

/* =========================================================================
 * Bridge Lifecycle & Resident Slot Synchronization
 * ========================================================================= */
int gaokun_ane_bridge_init(gaokun_ane_npu_bridge_t *bridge,
                           const gaokun_ane_bridge_config_t *cfg) {
    if (!bridge || !cfg || !cfg->core) return 0;
    if (!cfg->surface_ops.acquire_surface || !cfg->surface_ops.release_surface) return 0;
    if (!cfg->custom_client && (!cfg->cdsp_sess || cfg->skel_handle == 0ULL ||
                                cfg->skel_handle > 0xffffffffULL ||
                                (uint32_t)cfg->skel_handle == GK_FASTRPC_HANDLE_INIT)) {
        return 0;
    }

    memset(bridge, 0, sizeof(*bridge));
    if (pthread_mutex_init(&bridge->lock, NULL) != 0) return 0;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (pthread_mutex_init(&bridge->entries[i].prog_lock, NULL) != 0) {
            for (uint32_t j = 0u; j < i; ++j) {
                pthread_mutex_destroy(&bridge->entries[j].prog_lock);
            }
            pthread_mutex_destroy(&bridge->lock);
            return 0;
        }
    }

    bridge->core = cfg->core;
    bridge->cdsp_sess = cfg->cdsp_sess;
    bridge->skel_handle = cfg->skel_handle;
    bridge->rpc_timeout_ms = cfg->rpc_timeout_ms ? cfg->rpc_timeout_ms : GK_ANE_BRIDGE_DEFAULT_TIMEOUT;
    bridge->vtcm_budget = cfg->vtcm_budget;
    if (cfg->custom_client) {
        bridge->has_custom_client = 1;
        bridge->custom_client = *cfg->custom_client;
    }
    bridge->surface_ops = cfg->surface_ops;
    bridge->persist_probe_state = cfg->persist_probe_state ? 1 : 0;
    bridge->initialized = 1;
    return 1;
}

void gaokun_ane_bridge_destroy(gaokun_ane_npu_bridge_t *bridge) {
    if (!bridge || !bridge->initialized) return;
    if (bridge->core && bridge->core->backend_ctx == bridge) {
        bridge->core->compile_fn = NULL;
        bridge->core->eval_fn = NULL;
        bridge->core->power_vote_fn = NULL;
        bridge->core->backend_ctx = NULL;
    }

    detached_entry_res_t detached[GAOKUN_ANE_MAX_RESIDENT_MODELS];
    uint32_t n_detached = 0u;
    gk_cdsp_session_t *sess = bridge->cdsp_sess;

    pthread_mutex_lock(&bridge->lock);
    free(bridge->compile_stage_buf);
    bridge->compile_stage_buf = NULL;
    bridge->compile_stage_len = 0u;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (bridge->entries[i].in_use || bridge->entries[i].prog != NULL) {
            detach_entry_locked(&bridge->entries[i], &detached[n_detached++]);
        }
        bridge->entries[i].in_exec = 0u;
    }
    pthread_mutex_unlock(&bridge->lock);

    for (uint32_t i = 0u; i < n_detached; ++i) {
        free_detached_entry(sess, &detached[i]);
    }
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        pthread_mutex_destroy(&bridge->entries[i].prog_lock);
    }
    pthread_mutex_destroy(&bridge->lock);
    bridge->initialized = 0;
}

void gaokun_ane_bridge_attach_core(gaokun_ane_npu_bridge_t *bridge,
                                   gaokun_aned_core_t *core) {
    if (!bridge || !core) return;
    bridge->core = core;
    core->compile_fn = gaokun_ane_bridge_compile_cb;
    core->eval_fn = gaokun_ane_bridge_eval_cb;
    core->power_vote_fn = gaokun_ane_bridge_power_vote_cb;
    core->backend_ctx = bridge;
}

void gaokun_ane_bridge_fill_aned_config(gaokun_ane_npu_bridge_t *bridge,
                                        gaokun_aned_config_t *cfg) {
    if (!bridge || !cfg) return;
    cfg->compile_fn = gaokun_ane_bridge_compile_cb;
    cfg->eval_fn = gaokun_ane_bridge_eval_cb;
    cfg->power_vote_fn = gaokun_ane_bridge_power_vote_cb;
    cfg->backend_ctx = bridge;
}

static const gaokun_aned_resident_slot_t *find_core_slot(const gaokun_aned_core_t *core,
                                                         uint64_t program_handle) {
    if (!core || program_handle == 0ULL) return NULL;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        const gaokun_aned_resident_slot_t *s = &core->slots[i];
        if (s->in_use && !s->pending_release && s->program_handle == program_handle) {
            return s;
        }
    }
    return NULL;
}

static uint32_t sync_slots_detach_locked(gaokun_ane_npu_bridge_t *bridge,
                                         detached_entry_res_t out[GAOKUN_ANE_MAX_RESIDENT_MODELS]) {
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        gaokun_ane_bridge_entry_t *e = &bridge->entries[i];
        if (!e->in_use) continue;
        const gaokun_aned_resident_slot_t *s = find_core_slot(bridge->core, e->program_handle);
        if (!s || strcmp(s->cache_id, e->cache_id) != 0) {
            if (e->in_exec == 0u) {
                detach_entry_locked(e, &out[n++]);
            } else {
                e->pending_destroy = 1;
            }
        }
    }
    return n;
}

void gaokun_ane_bridge_sync_slots(gaokun_ane_npu_bridge_t *bridge) {
    if (!bridge || !bridge->initialized) return;
    detached_entry_res_t detached[GAOKUN_ANE_MAX_RESIDENT_MODELS];
    pthread_mutex_lock(&bridge->lock);
    uint32_t n = sync_slots_detach_locked(bridge, detached);
    pthread_mutex_unlock(&bridge->lock);
    for (uint32_t i = 0u; i < n; ++i) {
        free_detached_entry(bridge->cdsp_sess, &detached[i]);
    }
}

int gaokun_ane_bridge_query_program(gaokun_ane_npu_bridge_t *bridge,
                                    uint64_t program_handle,
                                    gaokun_ane_bridge_prog_status_t *out_status) {
    if (!bridge || !bridge->initialized || !out_status || program_handle == 0ULL) return 0;
    memset(out_status, 0, sizeof(*out_status));

    pthread_mutex_lock(&bridge->lock);
    gaokun_ane_bridge_entry_t *found = NULL;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        gaokun_ane_bridge_entry_t *e = &bridge->entries[i];
        if (e->in_use && !e->pending_destroy && e->program_handle == program_handle && e->prog) {
            found = e;
            e->in_exec++;
            break;
        }
    }
    pthread_mutex_unlock(&bridge->lock);
    if (!found) return 0;

    pthread_mutex_lock(&found->prog_lock);
    const gk_npu_program_t *p = found->prog;
    if (p) {
        out_status->resident = 1;
        out_status->probe_state = p->probe.state;
        out_status->active_tier = p->probe.active_tier;
        out_status->pass_streak = p->probe.pass_streak;
        out_status->demotions = p->probe.demotions;
        out_status->npu_calls = p->npu_calls;
        out_status->ref_calls = p->ref_calls;
        out_status->npu_fast_calls = p->npu_fast_calls;
        out_status->last_total_pcycles = p->last_total_pcycles;
        out_status->n_inputs = p->n_inputs;
        out_status->n_outputs = p->n_outputs;
    }
    pthread_mutex_unlock(&found->prog_lock);

    detached_entry_res_t detached;
    int do_free = 0;
    pthread_mutex_lock(&bridge->lock);
    found->in_exec--;
    if (found->pending_destroy && found->in_exec == 0u) {
        detach_entry_locked(found, &detached);
        do_free = 1;
    }
    pthread_mutex_unlock(&bridge->lock);
    if (do_free) {
        free_detached_entry(bridge->cdsp_sess, &detached);
    }
    return out_status->resident;
}

void gaokun_ane_bridge_get_stats(gaokun_ane_npu_bridge_t *bridge,
                                 gaokun_ane_bridge_stats_t *out_stats) {
    if (!bridge || !bridge->initialized || !out_stats) return;
    pthread_mutex_lock(&bridge->lock);
    *out_stats = bridge->stats;
    pthread_mutex_unlock(&bridge->lock);
}

/* =========================================================================
 * Compile Callback: model_dir/model.mil (+ weights/weight.bin) -> .gknpu
 * ========================================================================= */
int gaokun_ane_bridge_compile_cb(void *ctx,
                                 const char *model_dir,
                                 gaokun_aned_model_format_t fmt,
                                 uint32_t qos,
                                 gaokun_aned_compile_out_t *out) {
    (void)qos;
    gaokun_ane_npu_bridge_t *bridge = (gaokun_ane_npu_bridge_t *)ctx;
    if (!bridge || !bridge->initialized || !model_dir || !out) return 0;
    memset(out, 0, sizeof(*out));

    if (fmt != GAOKUN_ANED_FMT_MLPROGRAM) {
        set_compile_err(out, GAOKUN_ANE_ERR_NOT_SUPPORTED,
                        "only CoreML MIL mlprogram supported (fallback to MPS/BNNS)");
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.compile_rejected++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }

    int dir_fd = open(model_dir, O_RDONLY | O_DIRECTORY);
    if (dir_fd < 0) {
        set_compile_err(out, GAOKUN_ANE_ERR_FILE_ACCESS, "cannot open model bundle directory");
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.compile_rejected++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }

    uint8_t *mil_buf = NULL;
    uint32_t mil_len = 0u;
    int mil_enoent = 0;
    if (!read_regular_at(dir_fd, "model.mil", 1u, GK_ANE_BRIDGE_MAX_MIL_BYTES,
                         1, &mil_buf, &mil_len, &mil_enoent)) {
        (void)close(dir_fd);
        set_compile_err(out, mil_enoent ? GAOKUN_ANE_ERR_FILE_NOT_FOUND : GAOKUN_ANE_ERR_FILE_ACCESS,
                        "failed reading model.mil");
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.compile_rejected++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }

    /* Optional weights/weight.bin (reject symlinks or corrupted non-regular files). */
    uint8_t *blob_buf = NULL;
    uint32_t blob_len = 0u;
    int wdir_fd = openat(dir_fd, "weights", O_RDONLY | O_DIRECTORY | O_NOFOLLOW);
    if (wdir_fd >= 0) {
        int blob_enoent = 0;
        int ok = read_regular_at(wdir_fd, "weight.bin", 0u, GK_ANE_BRIDGE_MAX_BLOB_BYTES,
                                 0, &blob_buf, &blob_len, &blob_enoent);
        (void)close(wdir_fd);
        if (!ok && !blob_enoent) {
            free(mil_buf);
            (void)close(dir_fd);
            set_compile_err(out, GAOKUN_ANE_ERR_FILE_ACCESS, "failed reading weights/weight.bin");
            pthread_mutex_lock(&bridge->lock);
            bridge->stats.compile_rejected++;
            pthread_mutex_unlock(&bridge->lock);
            return 0;
        }
    } else if (errno != ENOENT) {
        free(mil_buf);
        (void)close(dir_fd);
        set_compile_err(out, GAOKUN_ANE_ERR_FILE_ACCESS, "invalid weights directory");
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.compile_rejected++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }
    (void)close(dir_fd);

    gk_npu_runtime_opts_t rt_opts;
    memset(&rt_opts, 0, sizeof(rt_opts));
    rt_opts.vtcm_budget = bridge->vtcm_budget;
    rt_opts.kill_switch_path = bridge->core->bypass_flag_path;

    gk_npu_program_t *prog = NULL;
    int mil_rc = GK_MIL_OK;
    char detail[GK_MIL_MAX_NAME];
    memset(detail, 0, sizeof(detail));
    int rc = gk_npu_runtime_compile_mil((const char *)mil_buf, mil_len,
                                        blob_buf, blob_len,
                                        &rt_opts, &prog, &mil_rc, detail);
    free(mil_buf);
    free(blob_buf);

    if (rc != GK_RT_OK || !prog) {
        set_compile_err(out, map_mil_rc_to_ane_err(rc, mil_rc),
                        detail[0] ? detail : "MIL model unsupported on Hexagon v68 NPU");
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.compile_rejected++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }

    if (prog->n_inputs == 0u || prog->n_outputs == 0u) {
        gk_npu_program_destroy(prog);
        set_compile_err(out, GAOKUN_ANE_ERR_INVALID_MODEL, "model requires >=1 input and >=1 output");
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.compile_rejected++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }

    if (program_max_fastrpc_args(prog) > GAOKUN_CDSP_MAX_INVOKE_ARGS) {
        gk_npu_program_destroy(prog);
        set_compile_err(out, GAOKUN_ANE_ERR_PROGRAM_TOO_LARGE, "fastrpc_arg_limit");
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.compile_rejected++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }

    uint8_t *stage_bytes = NULL;
    uint32_t stage_len = 0u;
    if (!serialize_runtime_program(bridge->core->cache_dir, prog, &stage_bytes, &stage_len)) {
        gk_npu_program_destroy(prog);
        set_compile_err(out, GAOKUN_ANE_ERR_FILE_ACCESS, "failed serializing .gknpu artifact");
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.compile_rejected++;
        bridge->stats.cache_errors++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }

    const uint32_t n_in = prog->n_inputs;
    const uint32_t n_out = prog->n_outputs;
    gk_npu_program_destroy(prog);

    pthread_mutex_lock(&bridge->lock);
    free(bridge->compile_stage_buf);
    bridge->compile_stage_buf = stage_bytes;
    bridge->compile_stage_len = stage_len;
    bridge->stats.compile_ok++;
    pthread_mutex_unlock(&bridge->lock);

    out->num_inputs = n_in;
    out->num_outputs = n_out;
    out->queue_depth = 2;
    out->plan_data = stage_bytes;
    out->plan_bytes = stage_len;
    out->ane_err_code = 0;
    out->detail[0] = '\0';
    return 1;
}

/* =========================================================================
 * Eval Callback: ANEProgramRequestArgs -> Unique IOSurfaces -> Resident DMA
 *                -> DualProbe -> FastRPC (+ Dynamic DMA Bounce)
 * ========================================================================= */
typedef struct resident_ro_map {
    const void    *host_ptr;
    uint32_t       byte_size;
    uint32_t       buf_handle;
} resident_ro_map_t;

typedef struct local_surface_lookup {
    const gaokun_ane_surface_map_t *in_maps;
    uint32_t                        n_in;
    const gaokun_ane_surface_map_t *out_maps;
    uint32_t                        n_out;
    resident_ro_map_t               ro_dma[4];
    uint32_t                        n_ro_dma;
} local_surface_lookup_t;

static int lookup_eval_surface_buf(void *vctx,
                                   const void *pv,
                                   size_t len,
                                   int is_out,
                                   uint32_t *out_buf_handle,
                                   uint32_t *out_offset) {
    const local_surface_lookup_t *lk = (const local_surface_lookup_t *)vctx;
    if (!lk || !pv || len == 0u) return 0;

    if (!is_out) {
        for (uint32_t i = 0u; i < lk->n_ro_dma; ++i) {
            const resident_ro_map_t *r = &lk->ro_dma[i];
            if (r->buf_handle != 0u && r->host_ptr == pv && len <= (size_t)r->byte_size) {
                *out_buf_handle = r->buf_handle;
                *out_offset = 0u;
                return 1;
            }
        }
        for (uint32_t i = 0u; i < lk->n_in; ++i) {
            const gaokun_ane_surface_map_t *m = &lk->in_maps[i];
            if (m->cdsp_buf_handle != 0u && m->cpu_ptr == pv && len <= m->byte_size) {
                *out_buf_handle = m->cdsp_buf_handle;
                *out_offset = m->cdsp_offset;
                return 1;
            }
        }
    } else {
        for (uint32_t j = 0u; j < lk->n_out; ++j) {
            const gaokun_ane_surface_map_t *m = &lk->out_maps[j];
            if (m->cdsp_buf_handle != 0u && !m->read_only &&
                m->cpu_ptr == pv && len <= m->byte_size) {
                *out_buf_handle = m->cdsp_buf_handle;
                *out_offset = m->cdsp_offset;
                return 1;
            }
        }
    }
    return 0;
}

static uint64_t ensure_resident_ro_dma(gk_cdsp_session_t *sess,
                                       const void *src,
                                       uint32_t bytes,
                                       gk_cdsp_buf_t *slot) {
    if (!sess || !src || bytes == 0u || slot->buf_handle != 0u) return 0ULL;
    gk_cdsp_buf_t b;
    if (gk_cdsp_alloc_dma(sess, bytes, 1 /* read_only */, &b) != 0) return 0ULL;
    memcpy(b.cpu_ptr, src, bytes);
    *slot = b;
    return 1ULL;
}

static int resolve_symbol_order(const gaokun_ane_parsed_send_req_t *req,
                                uint32_t n_in,
                                uint32_t n_out,
                                uint32_t out_in_sids[GK_MIL_MAX_IO],
                                uint32_t out_out_sids[GK_MIL_MAX_IO]) {
    if (n_in == 0u || n_out == 0u || n_in > GK_MIL_MAX_IO || n_out > GK_MIL_MAX_IO) return 0;
    if (req->num_inputs != n_in || req->num_outputs != n_out) return 0;

    /* Inputs MUST form a bijection onto [0, n_in) with non-zero surface IDs. */
    uint32_t seen_in = 0u;
    for (uint32_t i = 0u; i < n_in; ++i) {
        const uint32_t sid = req->surface_ids[i];
        const uint32_t sym = req->symbol_indices[i];
        if (sid == 0u || sym >= n_in || (seen_in & (1u << sym)) != 0u) return 0;
        seen_in |= (1u << sym);
        out_in_sids[sym] = sid;
    }

    /* Outputs MUST form a bijection onto either [0, n_out) (output-local)
     * OR [n_in, n_in + n_out) (flat combined index space). */
    int all_local = 1;
    int all_flat = 1;
    for (uint32_t j = 0u; j < n_out; ++j) {
        const uint32_t sym = req->symbol_indices[n_in + j];
        if (sym >= n_out) all_local = 0;
        if (sym < n_in || sym >= n_in + n_out) all_flat = 0;
    }
    if (!all_local && !all_flat) return 0;

    const uint32_t base = all_local ? 0u : n_in;
    uint32_t seen_out = 0u;
    for (uint32_t j = 0u; j < n_out; ++j) {
        const uint32_t sid = req->surface_ids[n_in + j];
        const uint32_t sym = req->symbol_indices[n_in + j] - base;
        if (sid == 0u || sym >= n_out || (seen_out & (1u << sym)) != 0u) return 0;
        seen_out |= (1u << sym);
        out_out_sids[sym] = sid;
    }

    /* Reject output aliasing any input or any other output BEFORE acquiring surfaces. */
    for (uint32_t j = 0u; j < n_out; ++j) {
        for (uint32_t i = 0u; i < n_in; ++i) {
            if (out_out_sids[j] == out_in_sids[i]) return 0;
        }
        for (uint32_t k = j + 1u; k < n_out; ++k) {
            if (out_out_sids[j] == out_out_sids[k]) return 0;
        }
    }
    return 1;
}

static gaokun_ane_bridge_entry_t *acquire_program_entry(gaokun_ane_npu_bridge_t *bridge,
                                                        const gaokun_aned_resident_slot_t *slot) {
    char cid[GAOKUN_ANED_MAX_CACHE_ID + 1u];
    snprintf(cid, sizeof(cid), "%s", slot->cache_id);
    const uint64_t ph = slot->program_handle;
    const uint32_t n_in = slot->num_inputs;
    const uint32_t n_out = slot->num_outputs;

    detached_entry_res_t detached[GAOKUN_ANE_MAX_RESIDENT_MODELS];
    uint32_t n_det = 0u;

    pthread_mutex_lock(&bridge->lock);
    n_det = sync_slots_detach_locked(bridge, detached);
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        gaokun_ane_bridge_entry_t *e = &bridge->entries[i];
        if (e->in_use && !e->pending_destroy && e->program_handle == ph &&
            strcmp(e->cache_id, cid) == 0 && e->prog != NULL) {
            e->in_exec++;
            pthread_mutex_unlock(&bridge->lock);
            for (uint32_t d = 0u; d < n_det; ++d) free_detached_entry(bridge->cdsp_sess, &detached[d]);
            return e;
        }
    }
    pthread_mutex_unlock(&bridge->lock);
    for (uint32_t d = 0u; d < n_det; ++d) free_detached_entry(bridge->cdsp_sess, &detached[d]);

    /* Cold load from verified .gknpu cache outside bridge->lock. */
    gk_npu_program_t *loaded = NULL;
    if (!load_runtime_from_aned_cache(bridge, cid, n_in, n_out, &loaded)) {
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.cache_errors++;
        pthread_mutex_unlock(&bridge->lock);
        return NULL;
    }

    pthread_mutex_lock(&bridge->lock);
    n_det = sync_slots_detach_locked(bridge, detached);
    /* Re-check in case another caller populated the same handle concurrently. */
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        gaokun_ane_bridge_entry_t *e = &bridge->entries[i];
        if (e->in_use && !e->pending_destroy && e->program_handle == ph &&
            strcmp(e->cache_id, cid) == 0 && e->prog != NULL) {
            e->in_exec++;
            pthread_mutex_unlock(&bridge->lock);
            for (uint32_t d = 0u; d < n_det; ++d) free_detached_entry(bridge->cdsp_sess, &detached[d]);
            gk_npu_program_destroy(loaded);
            return e;
        }
    }
    gaokun_ane_bridge_entry_t *free_slot = NULL;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (!bridge->entries[i].in_use) {
            free_slot = &bridge->entries[i];
            break;
        }
    }
    if (!free_slot) {
        bridge->stats.cache_errors++;
        pthread_mutex_unlock(&bridge->lock);
        for (uint32_t d = 0u; d < n_det; ++d) free_detached_entry(bridge->cdsp_sess, &detached[d]);
        gk_npu_program_destroy(loaded);
        return NULL;
    }
    free_slot->in_use = 1;
    free_slot->pending_destroy = 0;
    free_slot->in_exec = 1u;
    free_slot->program_handle = ph;
    snprintf(free_slot->cache_id, sizeof(free_slot->cache_id), "%s", cid);
    free_slot->prog = loaded;
    memset(&free_slot->hmx_weights_dma, 0, sizeof(free_slot->hmx_weights_dma));
    memset(&free_slot->hvx_weights_dma, 0, sizeof(free_slot->hvx_weights_dma));
    memset(&free_slot->hmx_plan_dma, 0, sizeof(free_slot->hmx_plan_dma));
    memset(&free_slot->hvx_plan_dma, 0, sizeof(free_slot->hvx_plan_dma));
    bridge->stats.cache_loads++;
    pthread_mutex_unlock(&bridge->lock);

    for (uint32_t d = 0u; d < n_det; ++d) free_detached_entry(bridge->cdsp_sess, &detached[d]);
    return free_slot;
}

static void release_program_entry(gaokun_ane_npu_bridge_t *bridge,
                                  gaokun_ane_bridge_entry_t *entry) {
    detached_entry_res_t detached;
    int do_free = 0;
    pthread_mutex_lock(&bridge->lock);
    entry->in_exec--;
    if (entry->pending_destroy && entry->in_exec == 0u) {
        detach_entry_locked(entry, &detached);
        do_free = 1;
    }
    pthread_mutex_unlock(&bridge->lock);
    if (do_free) {
        free_detached_entry(bridge->cdsp_sess, &detached);
    }
}

int gaokun_ane_bridge_eval_cb(void *ctx,
                              const gaokun_ane_parsed_send_req_t *req,
                              uint32_t power_cap) {
    (void)power_cap;
    gaokun_ane_npu_bridge_t *bridge = (gaokun_ane_npu_bridge_t *)ctx;
    if (!bridge || !bridge->initialized || !req) return 0;

    const gaokun_aned_resident_slot_t *slot = find_core_slot(bridge->core, req->program_handle);
    if (!slot || slot->cache_id[0] == '\0') {
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.eval_fail++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }
    const int8_t slot_qdepth = slot->queue_depth;
    char slot_cid[GAOKUN_ANED_MAX_CACHE_ID + 1u];
    snprintf(slot_cid, sizeof(slot_cid), "%s", slot->cache_id);

    gaokun_ane_bridge_entry_t *entry = acquire_program_entry(bridge, slot);
    if (!entry) {
        pthread_mutex_lock(&bridge->lock);
        bridge->stats.eval_fail++;
        pthread_mutex_unlock(&bridge->lock);
        return 0;
    }

    uint32_t in_sids[GK_MIL_MAX_IO];
    uint32_t out_sids[GK_MIL_MAX_IO];
    uint32_t uniq_in_sids[GK_MIL_MAX_IO];
    size_t   uniq_in_min_bytes[GK_MIL_MAX_IO];
    uint32_t in_to_uniq[GK_MIL_MAX_IO];
    gaokun_ane_surface_map_t uniq_in_maps[GK_MIL_MAX_IO];
    gaokun_ane_surface_map_t out_maps[GK_MIL_MAX_IO];
    memset(uniq_in_maps, 0, sizeof(uniq_in_maps));
    memset(out_maps, 0, sizeof(out_maps));
    uint32_t acq_uniq_in = 0u;
    uint32_t acq_out = 0u;

    int eval_ok = 0;
    uint64_t zc_hits = 0ULL;
    uint64_t dma_staged = 0ULL;
    uint64_t dma_bounced = 0ULL;
    int persisted = 0;
    int persist_failed = 0;
    gk_npu_exec_info_t info;
    memset(&info, 0, sizeof(info));

    pthread_mutex_lock(&entry->prog_lock);
    gk_npu_program_t *prog = entry->prog;
    if (prog && resolve_symbol_order(req, prog->n_inputs, prog->n_outputs, in_sids, out_sids)) {
        const uint32_t n_in = prog->n_inputs;
        const uint32_t n_out = prog->n_outputs;

        /* Deduplicate shared input IOSurfaceIDs (e.g., Q==K==V) so real GaokunCdsp
         * never receives duplicate imports/tracked handles for the same surface_id. */
        uint32_t n_uniq_in = 0u;
        for (uint32_t i = 0u; i < n_in; ++i) {
            uint32_t found = n_uniq_in;
            for (uint32_t u = 0u; u < n_uniq_in; ++u) {
                if (uniq_in_sids[u] == in_sids[i]) {
                    found = u;
                    break;
                }
            }
            if (found == n_uniq_in) {
                uniq_in_sids[n_uniq_in] = in_sids[i];
                uniq_in_min_bytes[n_uniq_in] = prog->inputs[i].byte_size;
                in_to_uniq[i] = n_uniq_in;
                n_uniq_in++;
            } else {
                if (prog->inputs[i].byte_size > uniq_in_min_bytes[found]) {
                    uniq_in_min_bytes[found] = prog->inputs[i].byte_size;
                }
                in_to_uniq[i] = found;
            }
        }

        int surf_ok = 1;
        for (uint32_t u = 0u; u < n_uniq_in; ++u) {
            if (!bridge->surface_ops.acquire_surface(bridge->surface_ops.ctx,
                                                     uniq_in_sids[u],
                                                     uniq_in_min_bytes[u],
                                                     1,
                                                     &uniq_in_maps[u])) {
                surf_ok = 0;
                break;
            }
            acq_uniq_in++;
            if (!uniq_in_maps[u].cpu_ptr || uniq_in_maps[u].byte_size < uniq_in_min_bytes[u]) {
                surf_ok = 0;
                break;
            }
        }
        for (uint32_t j = 0u; surf_ok && j < n_out; ++j) {
            if (!bridge->surface_ops.acquire_surface(bridge->surface_ops.ctx,
                                                     out_sids[j],
                                                     prog->outputs[j].byte_size,
                                                     0,
                                                     &out_maps[j])) {
                surf_ok = 0;
                break;
            }
            acq_out++;
            if (!out_maps[j].cpu_ptr || out_maps[j].read_only ||
                out_maps[j].byte_size < prog->outputs[j].byte_size) {
                surf_ok = 0;
                break;
            }
        }

        if (surf_ok) {
            /* Lazily stage resident RO weights (and plans > 4 KiB) for the active NPU tier
             * so large real models avoid per-eval copies & never hit kFrpcFwdBytes (61440 B). */
            if (!bridge->has_custom_client && bridge->cdsp_sess &&
                prog->probe.state != GK_PROBE_DEMOTED_FALLBACK) {
                if (prog->probe.active_tier == GK_PROBE_HMX) {
                    dma_staged += ensure_resident_ro_dma(bridge->cdsp_sess,
                                                         prog->hmx_weights,
                                                         prog->hmx_weight_bytes,
                                                         &entry->hmx_weights_dma);
                    if (prog->hmx_plan_bytes > GK_ANE_BRIDGE_PLAN_DMA_THRESH) {
                        dma_staged += ensure_resident_ro_dma(bridge->cdsp_sess,
                                                             prog->hmx_plan,
                                                             prog->hmx_plan_bytes,
                                                             &entry->hmx_plan_dma);
                    }
                } else {
                    dma_staged += ensure_resident_ro_dma(bridge->cdsp_sess,
                                                         prog->hvx_weights,
                                                         prog->hvx_weight_bytes,
                                                         &entry->hvx_weights_dma);
                    if (prog->hvx_plan_bytes > GK_ANE_BRIDGE_PLAN_DMA_THRESH) {
                        dma_staged += ensure_resident_ro_dma(bridge->cdsp_sess,
                                                             prog->hvx_plan,
                                                             prog->hvx_plan_bytes,
                                                             &entry->hvx_plan_dma);
                    }
                }
            }

            gaokun_npu_buf_view_t in_views[GK_MIL_MAX_IO];
            gaokun_npu_buf_view_t out_views[GK_MIL_MAX_IO];
            for (uint32_t i = 0u; i < n_in; ++i) {
                in_views[i].data = (uint8_t *)uniq_in_maps[in_to_uniq[i]].cpu_ptr;
                in_views[i].size = prog->inputs[i].byte_size;
            }
            for (uint32_t j = 0u; j < n_out; ++j) {
                out_views[j].data = (uint8_t *)out_maps[j].cpu_ptr;
                out_views[j].size = prog->outputs[j].byte_size;
            }

            local_surface_lookup_t lk;
            memset(&lk, 0, sizeof(lk));
            lk.in_maps = uniq_in_maps;
            lk.n_in = n_uniq_in;
            lk.out_maps = out_maps;
            lk.n_out = n_out;
            if (entry->hmx_weights_dma.buf_handle != 0u) {
                lk.ro_dma[lk.n_ro_dma++] = (resident_ro_map_t){
                    prog->hmx_weights, prog->hmx_weight_bytes, entry->hmx_weights_dma.buf_handle
                };
            }
            if (entry->hvx_weights_dma.buf_handle != 0u) {
                lk.ro_dma[lk.n_ro_dma++] = (resident_ro_map_t){
                    prog->hvx_weights, prog->hvx_weight_bytes, entry->hvx_weights_dma.buf_handle
                };
            }
            if (entry->hmx_plan_dma.buf_handle != 0u) {
                lk.ro_dma[lk.n_ro_dma++] = (resident_ro_map_t){
                    prog->hmx_plan, prog->hmx_plan_bytes, entry->hmx_plan_dma.buf_handle
                };
            }
            if (entry->hvx_plan_dma.buf_handle != 0u) {
                lk.ro_dma[lk.n_ro_dma++] = (resident_ro_map_t){
                    prog->hvx_plan, prog->hvx_plan_bytes, entry->hvx_plan_dma.buf_handle
                };
            }

            gaokun_ane_cdsprpc_ctx_t rpc_ctx;
            memset(&rpc_ctx, 0, sizeof(rpc_ctx));
            rpc_ctx.sess = bridge->cdsp_sess;
            rpc_ctx.skel_handle = bridge->skel_handle;
            rpc_ctx.timeout_ms = bridge->rpc_timeout_ms;
            rpc_ctx.lookup_buf = lookup_eval_surface_buf;
            rpc_ctx.lookup_ctx = &lk;
            rpc_ctx.zero_copy_hits = &zc_hits;
            rpc_ctx.dma_bounces = &dma_bounced;

            gk_frpc_client_t client;
            if (bridge->has_custom_client) {
                client = bridge->custom_client;
            } else {
                client.invoke = gaokun_ane_cdsprpc_invoke;
                client.transport_ctx = &rpc_ctx;
            }

            const uint32_t prev_state = prog->probe.state;
            const int rc = gk_npu_runtime_exec(prog, &client,
                                               in_views, n_in,
                                               out_views, n_out,
                                               &info);
            if (rc == GK_RT_OK) {
                eval_ok = 1;
                /* Persist DualProbe state transitions ONLY on clean DSP execution
                 * (never poison on-disk PROMOTED_NPU cache on transient transport/quarantine!). */
                if (bridge->persist_probe_state &&
                    info.frpc_rc == GK_AEE_SUCCESS &&
                    prog->probe.state != prev_state) {
                    if (persist_runtime_to_aned_cache(bridge, slot_cid, slot_qdepth, prog)) {
                        persisted = 1;
                    } else {
                        persist_failed = 1;
                    }
                }
            }
        }

        for (uint32_t j = acq_out; j > 0u; --j) {
            bridge->surface_ops.release_surface(bridge->surface_ops.ctx, &out_maps[j - 1u]);
        }
        for (uint32_t u = acq_uniq_in; u > 0u; --u) {
            bridge->surface_ops.release_surface(bridge->surface_ops.ctx, &uniq_in_maps[u - 1u]);
        }
    }
    pthread_mutex_unlock(&entry->prog_lock);

    pthread_mutex_lock(&bridge->lock);
    bridge->stats.zero_copy_buf_hits += zc_hits;
    bridge->stats.dma_resident_stages += dma_staged;
    bridge->stats.dma_dynamic_bounces += dma_bounced;
    bridge->stats.last_exec_info = info;
    if (persisted) bridge->stats.cache_persists++;
    if (persist_failed) bridge->stats.cache_errors++;
    if (eval_ok) {
        bridge->stats.eval_ok++;
        if (info.used_npu && !info.ran_ref) bridge->stats.eval_promoted_fast_calls++;
        if (info.ran_ref) bridge->stats.eval_ref_calls++;
    } else {
        bridge->stats.eval_fail++;
    }
    pthread_mutex_unlock(&bridge->lock);

    release_program_entry(bridge, entry);
    return eval_ok;
}

void gaokun_ane_bridge_power_vote_cb(void *ctx, uint32_t power_cap) {
    gaokun_ane_npu_bridge_t *bridge = (gaokun_ane_npu_bridge_t *)ctx;
    if (!bridge || !bridge->initialized) return;
    pthread_mutex_lock(&bridge->lock);
    bridge->stats.power_votes++;
    bridge->stats.last_power_cap = power_cap;
    pthread_mutex_unlock(&bridge->lock);
}
