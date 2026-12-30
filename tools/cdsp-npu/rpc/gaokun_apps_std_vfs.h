/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Hardened read-only POSIX sandbox for Qualcomm FastRPC apps_std reverse-RPC.
 *
 * Serves DSP shared libraries (fastrpc_shell_unsigned_3, libc++.so.1,
 * libgaokun_htp_v68_skel.so, etc.) exclusively from a single pinned root
 * directory (default: /private/var/db/gaokun-cdsp).
 *
 * Security invariants:
 *   - Read-only: refuses all write/append/create/rename/unlink/mkdir/rmdir calls.
 *   - Zero traversal: rejects '..', '\\', '//', NUL injection, control chars,
 *     and any absolute path outside the allowed virtual prefix.
 *   - TOCTOU-free containment: walks every component via openat(..., O_NOFOLLOW)
 *     from an anchored root directory FD; rejects symlinks, FIFOs, devices, dirs.
 *   - Bounded resources: <= 32 open FDs, <= 32 MiB files, <= 64 KiB single read. */
#ifndef GAOKUN_APPS_STD_VFS_H
#define GAOKUN_APPS_STD_VFS_H

#include "gaokun_cdsprpc_proto.h"

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GK_APPS_STD_DEFAULT_ROOT      "/private/var/db/gaokun-cdsp"
#define GK_APPS_STD_MAX_FDS           32u
#define GK_APPS_STD_MAX_PATH_LEN      223u
#define GK_APPS_STD_MAX_COMPONENTS    4u
#define GK_APPS_STD_MAX_FILE_BYTES    (32u * 1024u * 1024u)
#define GK_APPS_STD_MAX_READ_BYTES    65536u
#define GK_APPS_MEM_MAX_MAP_BYTES     (32u * 1024u * 1024u)

typedef struct {
    void *ctx;
    int (*req_mmap)(void *ctx, uint32_t flags, uint64_t vaddrin, uint64_t size,
                    uint64_t *out_vaddrout, int32_t *out_dsp_rv);
    int (*req_munmap)(void *ctx, uint64_t vaddrout, uint64_t size,
                      int32_t *out_dsp_rv);
} gk_apps_mem_ops_t;

typedef struct {
    uint32_t rev_calls;
    uint32_t open_ok;
    uint32_t open_fail;
    uint32_t read_cnt;
    uint32_t stat_cnt;
    uint32_t refused_cnt;
    uint32_t traversal_rejected;
    uint32_t symlink_rejected;
    uint32_t unknown_cnt;
    uint32_t mem_map_ok;
    uint32_t mem_unmap_ok;
    uint32_t mem_fail;
    char     last_path[64];
    char     last_reject[64];
} gk_apps_std_diag_t;

typedef struct {
    int      used;
    int      fd;
    uint64_t size;
    uint64_t pos;
} gk_apps_std_slot_t;

typedef struct {
    int                root_fd;
    int                require_root_owned;
    char               root_real[1024];
    char               env_library_path[256];
    gk_apps_std_slot_t fds[GK_APPS_STD_MAX_FDS];
    gk_apps_mem_ops_t  mem_ops;
    gk_apps_std_diag_t diag;
} gk_apps_std_vfs_t;

/* Initialize sandbox anchored to root_dir (must be an existing directory).
 * Set require_root_owned=1 in root daemon mode to additionally enforce uid==0
 * and non-group/world-writable permissions (0022 mask == 0). */
int gk_apps_std_init(gk_apps_std_vfs_t *vfs, const char *root_dir, int require_root_owned);

/* Attach optional apps_mem (FASTRPC_RMID_INIT_MMAP/MUNMAP) reverse-RPC backend. */
void gk_apps_std_set_mem_ops(gk_apps_std_vfs_t *vfs, const gk_apps_mem_ops_t *ops);

/* Close all open file slots and the root directory FD. Safe to call repeatedly. */
void gk_apps_std_destroy(gk_apps_std_vfs_t *vfs);

/* Pure path sanitizer: validates raw_path (explicit length raw_len, checking for
 * embedded NUL) and produces a clean relative path with no leading '/', no '..',
 * no '.', no '\\', no '//', and <= GK_APPS_STD_MAX_COMPONENTS segments.
 * Returns 1 on accept, 0 on rejection. */
int gk_apps_std_sanitize_relpath(const gk_apps_std_vfs_t *vfs,
                                 const char *raw_path, size_t raw_len,
                                 char *out_rel, size_t out_cap);

/* Read an entire regular file inside the sandbox into a caller buffer
 * (used by fastrpc_shell_unsigned_3 loader as well as tests).
 * Returns 0 on success, negative errno/AEE error on failure. */
int gk_apps_std_read_file_all(gk_apps_std_vfs_t *vfs, const char *rel_or_virt_path,
                              uint8_t *dst, size_t cap, size_t *out_len);

/* Dispatch a single Qualcomm FastRPC adsp_listener_next2 reverse-RPC call
 * (handle 0 = localctl, handle 1 = apps_std). */
void gk_apps_std_dispatch(gk_apps_std_vfs_t *vfs,
                          uint32_t handle, uint32_t sc,
                          const uint8_t *in_enc, uint32_t in_enc_len,
                          uint8_t *out_enc, uint32_t out_enc_cap,
                          uint8_t *read_scratch, uint32_t read_scratch_cap,
                          uint32_t *out_res, uint32_t *out_enc_len);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* GAOKUN_APPS_STD_VFS_H */
