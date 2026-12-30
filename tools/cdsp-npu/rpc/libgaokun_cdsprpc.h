/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Userland FastRPC client library for SC8280XP CDSP0 (GaokunCdsp).
 *
 * Provides:
 *   - IOKit ("GaokunCdsp") default transport and pluggable mock transport vtable
 *   - Unsigned User PD initialization (fastrpc_shell_unsigned_3 via sandboxed VFS)
 *   - Sandboxed read-only apps_std reverse-RPC listener (/private/var/db/gaokun-cdsp)
 *   - Zero-copy IOSurfaceID & DMA buffer attach/detach with QuRT IOVA/cb_reg checks
 *   - Qualcomm remote_handle64_{open,invoke,close} and Hexagon v68 skel helpers */
#ifndef LIBGAOKUN_CDSPRPC_H
#define LIBGAOKUN_CDSPRPC_H

#include "gaokun_apps_std_vfs.h"
#include "gaokun_cdsprpc_proto.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GK_CDSP_MAX_TRACKED_BUFS  128u
#define GK_CDSP_LISTENER_BUF_SIZE (64u * 1024u)
#define GK_CDSP_MAX_IOSURFACE_SZ  (256ULL * 1024ULL * 1024ULL)
#define GK_CDSP_MAX_INLINE_ARG_SZ (64ULL * 1024ULL * 1024ULL)
#define GK_CDSP_DEFAULT_SHELL     "fastrpc_shell_unsigned_3"

/* Pluggable low-level transport vtable (defaults to macOS IOKit IOConnectCallMethod). */
typedef struct {
    void *ctx;
    int (*call_method)(void *ctx, uint32_t selector,
                       const uint64_t *scalar_in, uint32_t scalar_in_cnt,
                       const void *struct_in, size_t struct_in_sz,
                       uint64_t *scalar_out, uint32_t *scalar_out_cnt,
                       void *struct_out, size_t *struct_out_sz);
    int (*map_dma)(void *ctx, uint32_t buf_handle, uint64_t kernel_user_va,
                   size_t size, void **out_ptr);
    void (*unmap_dma)(void *ctx, uint32_t buf_handle, void *ptr, size_t size);
    void (*close_conn)(void *ctx);
} gk_cdsp_transport_t;

typedef struct {
    const char                 *dsp_dir;            /* NULL -> /private/var/db/gaokun-cdsp */
    int                         require_root_owned; /* 1 for daemon hardening, 0 for dev/tests */
    const gk_cdsp_transport_t  *transport;          /* NULL -> live macOS IOKit GaokunCdsp */
} gk_cdsp_open_opts_t;

typedef struct {
    uint32_t buf_handle;
    uint32_t cb_reg;
    uint32_t iova;
    uint32_t mapped_size;
    uint64_t dsp_addr;
    void    *cpu_ptr;
    size_t   cpu_size;
    uint32_t surface_id;
    uint32_t surface_seed;
    int      is_iosurface;
    int      read_only;
    int      needs_unmap_cpu;
} gk_cdsp_buf_t;

typedef struct gk_cdsp_session gk_cdsp_session_t;

/* Session lifecycle */
int  gk_cdsp_open(const gk_cdsp_open_opts_t *opts, gk_cdsp_session_t **out_sess);
void gk_cdsp_close(gk_cdsp_session_t *sess);

/* Kernel status & PD initialization */
int gk_cdsp_get_info(gk_cdsp_session_t *sess, gaokun_cdsp_info_t *out_info);
int gk_cdsp_init_root_pd(gk_cdsp_session_t *sess, gaokun_cdsp_session_init_resp_t *out_resp);
int gk_cdsp_init_unsigned_pd(gk_cdsp_session_t *sess, const char *shell_name,
                             gaokun_cdsp_session_init_resp_t *out_resp);

/* Sandboxed apps_std reverse-RPC listener (single-step pump or background thread) */
int  gk_cdsp_listener_prepare(gk_cdsp_session_t *sess);
int  gk_cdsp_listener_pump_once(gk_cdsp_session_t *sess, uint32_t timeout_ms);
int  gk_cdsp_listener_start(gk_cdsp_session_t *sess);
void gk_cdsp_listener_stop(gk_cdsp_session_t *sess);
int  gk_cdsp_get_vfs_diag(const gk_cdsp_session_t *sess, gk_apps_std_diag_t *out_diag);

/* Dynamic executable DSP memory mapping for apps_mem reverse-RPC (sel 13/14) */
int gk_cdsp_req_mmap(gk_cdsp_session_t *sess, uint32_t flags, uint64_t vaddrin, uint64_t size,
                     uint64_t *out_vaddrout, int32_t *out_dsp_rv);
int gk_cdsp_req_munmap(gk_cdsp_session_t *sess, uint64_t vaddrout, uint64_t size,
                       int32_t *out_dsp_rv);

/* Coherent DMA & zero-copy IOSurface attachment */
int gk_cdsp_alloc_dma(gk_cdsp_session_t *sess, size_t size, int read_only, gk_cdsp_buf_t *out_buf);
int gk_cdsp_import_iosurface(gk_cdsp_session_t *sess,
                             uint32_t surface_id, uint32_t seed,
                             uint64_t expected_bytes, int read_only,
                             gk_cdsp_buf_t *out_buf);
int gk_cdsp_unmap_buf(gk_cdsp_session_t *sess, gk_cdsp_buf_t *buf);

/* Standard Qualcomm FastRPC remote_handle64 interface */
int gk_remote_handle64_open(gk_cdsp_session_t *sess, const char *uri,
                            uint64_t *out_handle, char *dlerr, size_t dlerr_cap);
int gk_remote_handle64_invoke(gk_cdsp_session_t *sess, uint64_t handle, uint32_t sc,
                              gk_cdsp_rpc_arg_t *args, uint32_t timeout_ms,
                              int32_t *out_dsp_rv);
int gk_remote_handle64_close(gk_cdsp_session_t *sess, uint64_t handle);

/* Gaokun Hexagon v68 HTP skel convenience wrappers (matching gaokun_fastrpc_skel.h) */
int gk_cdsp_skel_echo(gk_cdsp_session_t *sess, uint64_t handle,
                      const uint8_t *tx, uint32_t len, uint8_t *rx,
                      int32_t *out_dsp_rv);
int gk_cdsp_skel_echo_xor(gk_cdsp_session_t *sess, uint64_t handle,
                          const uint8_t *tx, uint32_t len, uint32_t xor_mask,
                          uint8_t *rx, gk_cdsp_echo_stat_t *out_stat,
                          int32_t *out_dsp_rv);
int gk_cdsp_skel_get_caps(gk_cdsp_session_t *sess, uint64_t handle,
                          gk_cdsp_skel_caps_t *out_caps, int32_t *out_dsp_rv);
int gk_cdsp_skel_exec_graph(gk_cdsp_session_t *sess, uint64_t handle,
                            const void *plan, size_t plan_bytes,
                            uint32_t exec_flags,
                            const gk_cdsp_rpc_arg_t *in_ext, uint32_t n_ext_in,
                            gk_cdsp_rpc_arg_t *out_ext, uint32_t n_ext_out,
                            gk_cdsp_rpc_arg_t *opt_vtcm,
                            uint32_t timeout_ms,
                            gk_cdsp_exec_resp_t *out_resp,
                            int32_t *out_dsp_rv);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* LIBGAOKUN_CDSPRPC_H */
