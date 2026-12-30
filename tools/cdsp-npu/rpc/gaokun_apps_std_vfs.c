/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Hardened read-only POSIX sandbox for Qualcomm FastRPC apps_std reverse-RPC. */
#include "gaokun_apps_std_vfs.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define GK_HANDLE_LOCALCTL 0u
#define GK_HANDLE_APPS_STD 1u
#define GK_HANDLE_APPS_MEM 2u

static void record_tail(char dst[64], const char *src, size_t len) {
    if (!src) {
        dst[0] = '\0';
        return;
    }
    const size_t start = (len > 63u) ? (len - 63u) : 0u;
    const size_t n = len - start;
    for (size_t i = 0u; i < n; ++i) {
        const unsigned char ch = (unsigned char)src[start + i];
        dst[i] = (ch >= 32u && ch < 127u) ? (char)ch : '?';
    }
    dst[n] = '\0';
}

static int is_cstr_buf(const gk_rev_iobuf_t *b) {
    if (!b || !b->p || b->s == 0u || b->p[b->s - 1u] != 0u) return 0;
    /* Reject embedded NUL bytes inside declared string buffer. */
    if (b->s > 1u && memchr(b->p, 0, b->s - 1u) != NULL) return 0;
    return 1;
}

static int is_readonly_mode(const char *mode, size_t len) {
    if (!mode || len == 0u || len > 8u) return 0;
    int saw_r = 0;
    for (size_t i = 0u; i < len; ++i) {
        const char c = mode[i];
        if (c == 'r') {
            saw_r = 1;
        } else if (c == 'b' || c == 't') {
            continue;
        } else {
            return 0; /* Reject w, a, +, x, uppercase, control chars, etc. */
        }
    }
    return saw_r;
}

int gk_apps_std_init(gk_apps_std_vfs_t *vfs, const char *root_dir, int require_root_owned) {
    if (!vfs) return -EINVAL;
    memset(vfs, 0, sizeof(*vfs));
    vfs->root_fd = -1;
    vfs->require_root_owned = require_root_owned ? 1 : 0;

    const char *dir = (root_dir && root_dir[0]) ? root_dir : GK_APPS_STD_DEFAULT_ROOT;
    char resolved[PATH_MAX];
    if (!realpath(dir, resolved)) return -errno;
    const size_t rlen = strlen(resolved);
    if (rlen == 0u || rlen >= sizeof(vfs->root_real)) return -ENAMETOOLONG;

    const int fd = open(resolved, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
    if (fd < 0) return -errno;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode)) {
        const int err = errno ? -errno : -ENOTDIR;
        close(fd);
        return err;
    }
    if (vfs->require_root_owned && (st.st_uid != 0u || (st.st_mode & 0022u) != 0u)) {
        close(fd);
        return -EPERM;
    }

    vfs->root_fd = fd;
    memcpy(vfs->root_real, resolved, rlen + 1u);
    snprintf(vfs->env_library_path, sizeof(vfs->env_library_path), "%s", GK_APPS_STD_DEFAULT_ROOT);
    for (uint32_t i = 0u; i < GK_APPS_STD_MAX_FDS; ++i) {
        vfs->fds[i].fd = -1;
    }
    return 0;
}

void gk_apps_std_set_mem_ops(gk_apps_std_vfs_t *vfs, const gk_apps_mem_ops_t *ops) {
    if (!vfs) return;
    if (ops) {
        vfs->mem_ops = *ops;
    } else {
        memset(&vfs->mem_ops, 0, sizeof(vfs->mem_ops));
    }
}

void gk_apps_std_destroy(gk_apps_std_vfs_t *vfs) {
    if (!vfs) return;
    for (uint32_t i = 0u; i < GK_APPS_STD_MAX_FDS; ++i) {
        if (vfs->fds[i].used && vfs->fds[i].fd >= 0) {
            close(vfs->fds[i].fd);
        }
        vfs->fds[i].used = 0;
        vfs->fds[i].fd = -1;
        vfs->fds[i].size = 0u;
        vfs->fds[i].pos = 0u;
    }
    if (vfs->root_fd >= 0) {
        close(vfs->root_fd);
        vfs->root_fd = -1;
    }
}

/* Strip an exact allowed virtual prefix ("/private/var/db/gaokun-cdsp/",
 * "/usr/local/lib/dsp/", or "<root_real>/") if path begins with '/'.
 * Any other leading '/' fails closed immediately. */
static int strip_allowed_abs_prefix(const gk_apps_std_vfs_t *vfs,
                                    const char *path, size_t len,
                                    const char **out_rest, size_t *out_rest_len) {
    const char *prefixes[3] = {
        GK_APPS_STD_DEFAULT_ROOT,
        "/usr/local/lib/dsp",
        (vfs && vfs->root_real[0]) ? vfs->root_real : NULL,
    };
    for (size_t i = 0u; i < 3u; ++i) {
        const char *pre = prefixes[i];
        if (!pre) continue;
        const size_t plen = strlen(pre);
        if (plen > 0u && len > plen + 1u && memcmp(path, pre, plen) == 0 && path[plen] == '/') {
            *out_rest = path + plen + 1u;
            *out_rest_len = len - (plen + 1u);
            return 1;
        }
    }
    return 0;
}

int gk_apps_std_sanitize_relpath(const gk_apps_std_vfs_t *vfs,
                                 const char *raw_path, size_t raw_len,
                                 char *out_rel, size_t out_cap) {
    if (!raw_path || !out_rel || out_cap < 4u || raw_len == 0u ||
        raw_len > GK_APPS_STD_MAX_PATH_LEN) {
        return 0;
    }
    /* Reject embedded NUL bytes, control characters, non-ASCII, and backslashes. */
    for (size_t i = 0u; i < raw_len; ++i) {
        const unsigned char ch = (unsigned char)raw_path[i];
        if (ch < 32u || ch >= 127u || ch == '\\') return 0;
    }

    const char *p = raw_path;
    size_t len = raw_len;
    if (p[0] == '/') {
        if (!strip_allowed_abs_prefix(vfs, p, len, &p, &len)) {
            return 0;
        }
    }

    if (len == 0u || len >= out_cap || p[0] == '/' || p[len - 1u] == '/') return 0;

    /* Validate every component: non-empty, not ".", not "..", bounded depth. */
    size_t i = 0u;
    uint32_t comps = 0u;
    while (i < len) {
        const size_t start = i;
        while (i < len && p[i] != '/') ++i;
        const size_t clen = i - start;
        if (clen == 0u) return 0; /* rejects '//' */
        if ((clen == 1u && p[start] == '.') ||
            (clen == 2u && p[start] == '.' && p[start + 1u] == '.')) {
            return 0; /* strictly reject '.' and '..' */
        }
        ++comps;
        if (comps > GK_APPS_STD_MAX_COMPONENTS) return 0;
        if (i < len && p[i] == '/') ++i;
    }
    if (comps == 0u) return 0;

    memcpy(out_rel, p, len);
    out_rel[len] = '\0';
    return 1;
}

/* Open a validated relative path strictly below vfs->root_fd using per-component
 * openat(..., O_NOFOLLOW) so symlinks at any level are rejected atomically. */
static int open_sandboxed_regular(gk_apps_std_vfs_t *vfs, const char *rel,
                                  int *out_fd, struct stat *out_st) {
    if (!vfs || vfs->root_fd < 0 || !rel || !rel[0] || !out_fd || !out_st) return -EINVAL;
    *out_fd = -1;
    memset(out_st, 0, sizeof(*out_st));

    int dir_fd = vfs->root_fd;
    int close_dir = 0;
    const char *p = rel;

    while (*p) {
        const char *slash = strchr(p, '/');
        const int is_last = (slash == NULL);
        const size_t clen = is_last ? strlen(p) : (size_t)(slash - p);
        if (clen == 0u || clen >= NAME_MAX) {
            if (close_dir) close(dir_fd);
            return -EINVAL;
        }
        char comp[NAME_MAX + 1u];
        memcpy(comp, p, clen);
        comp[clen] = '\0';

        int flags = O_RDONLY | O_NOFOLLOW | O_CLOEXEC;
        if (!is_last) flags |= O_DIRECTORY;
        const int next_fd = openat(dir_fd, comp, flags);
        if (next_fd < 0) {
            int err = errno;
            if (err == ELOOP) {
                vfs->diag.symlink_rejected++;
            } else if (err == ENOTDIR) {
                /* On Darwin, openat(O_DIRECTORY | O_NOFOLLOW) on a symlink returns ENOTDIR. */
                struct stat lst;
                if (fstatat(dir_fd, comp, &lst, AT_SYMLINK_NOFOLLOW) == 0 && S_ISLNK(lst.st_mode)) {
                    vfs->diag.symlink_rejected++;
                    err = ELOOP;
                }
            }
            if (close_dir) close(dir_fd);
            return -err;
        }
        if (close_dir) close(dir_fd);

        if (is_last) {
            struct stat st;
            if (fstat(next_fd, &st) != 0) {
                const int err = errno ? -errno : -EIO;
                close(next_fd);
                return err;
            }
            if (!S_ISREG(st.st_mode)) {
                close(next_fd);
                vfs->diag.refused_cnt++;
                return -EACCES;
            }
            if (st.st_size < 0 || (uint64_t)st.st_size > GK_APPS_STD_MAX_FILE_BYTES) {
                close(next_fd);
                vfs->diag.refused_cnt++;
                return -EFBIG;
            }
            if (vfs->require_root_owned &&
                (st.st_uid != 0u || (st.st_mode & 0022u) != 0u)) {
                close(next_fd);
                vfs->diag.refused_cnt++;
                return -EPERM;
            }
            *out_fd = next_fd;
            *out_st = st;
            return 0;
        }

        if (vfs->require_root_owned) {
            struct stat dst;
            if (fstat(next_fd, &dst) != 0) {
                const int err = errno ? -errno : -EIO;
                close(next_fd);
                return err;
            }
            if (!S_ISDIR(dst.st_mode) || dst.st_uid != 0u || (dst.st_mode & 0022u) != 0u) {
                close(next_fd);
                vfs->diag.refused_cnt++;
                return -EPERM;
            }
        }

        dir_fd = next_fd;
        close_dir = 1;
        p = slash + 1;
    }

    if (close_dir) close(dir_fd);
    return -EINVAL;
}

int gk_apps_std_read_file_all(gk_apps_std_vfs_t *vfs, const char *rel_or_virt_path,
                              uint8_t *dst, size_t cap, size_t *out_len) {
    if (out_len) *out_len = 0u;
    if (!vfs || !rel_or_virt_path || !dst || !out_len) return -EINVAL;

    const size_t raw_len = strnlen(rel_or_virt_path, GK_APPS_STD_MAX_PATH_LEN + 1u);
    char rel[GK_APPS_STD_MAX_PATH_LEN + 1u];
    if (!gk_apps_std_sanitize_relpath(vfs, rel_or_virt_path, raw_len, rel, sizeof(rel))) {
        vfs->diag.traversal_rejected++;
        record_tail(vfs->diag.last_reject, rel_or_virt_path, raw_len);
        return -EACCES;
    }

    int fd = -1;
    struct stat st;
    const int rc = open_sandboxed_regular(vfs, rel, &fd, &st);
    if (rc != 0) return rc;

    const uint64_t fsz = (uint64_t)st.st_size;
    if (fsz > cap) {
        close(fd);
        return -ENOMEM;
    }

    size_t done = 0u;
    while (done < (size_t)fsz) {
        const ssize_t n = read(fd, dst + done, (size_t)fsz - done);
        if (n < 0) {
            if (errno == EINTR) continue;
            const int err = -errno;
            close(fd);
            return err;
        }
        if (n == 0) break;
        done += (size_t)n;
    }
    close(fd);
    if (done != (size_t)fsz) return -EIO;
    *out_len = done;
    return 0;
}

static int alloc_slot(gk_apps_std_vfs_t *vfs) {
    for (uint32_t i = 1u; i < GK_APPS_STD_MAX_FDS; ++i) {
        if (!vfs->fds[i].used) {
            vfs->fds[i].used = 1;
            vfs->fds[i].fd = -1;
            vfs->fds[i].size = 0u;
            vfs->fds[i].pos = 0u;
            return (int)i;
        }
    }
    return -1;
}

static uint32_t vfs_open_file(gk_apps_std_vfs_t *vfs,
                              const char *raw_path, size_t raw_len,
                              const char *mode, size_t mode_len,
                              uint32_t *out_fd_id) {
    *out_fd_id = 0u;
    if (!vfs || vfs->root_fd < 0) return GK_RPC_AEE_EFAILED;
    if (!is_readonly_mode(mode, mode_len)) {
        vfs->diag.refused_cnt++;
        return GK_RPC_AEE_EUNSUPPORTED;
    }

    char rel[GK_APPS_STD_MAX_PATH_LEN + 1u];
    if (!gk_apps_std_sanitize_relpath(vfs, raw_path, raw_len, rel, sizeof(rel))) {
        vfs->diag.traversal_rejected++;
        vfs->diag.open_fail++;
        record_tail(vfs->diag.last_reject, raw_path, raw_len);
        return GK_RPC_AEE_EPRIVLEVEL;
    }

    record_tail(vfs->diag.last_path, rel, strlen(rel));
    int fd = -1;
    struct stat st;
    const int rc = open_sandboxed_regular(vfs, rel, &fd, &st);
    if (rc != 0) {
        vfs->diag.open_fail++;
        record_tail(vfs->diag.last_reject, rel, strlen(rel));
        return (rc == -ELOOP || rc == -EACCES || rc == -EPERM)
                   ? GK_RPC_AEE_EPRIVLEVEL
                   : GK_RPC_AEE_EFAILED;
    }

    const int slot = alloc_slot(vfs);
    if (slot < 0) {
        close(fd);
        vfs->diag.open_fail++;
        return GK_RPC_AEE_ENOMEMORY;
    }
    vfs->fds[slot].fd = fd;
    vfs->fds[slot].size = (uint64_t)st.st_size;
    vfs->fds[slot].pos = 0u;
    vfs->diag.open_ok++;
    *out_fd_id = (uint32_t)slot;
    return GK_RPC_AEE_SUCCESS;
}

static gk_apps_std_slot_t *get_slot(gk_apps_std_vfs_t *vfs, uint32_t fd_id) {
    if (!vfs || fd_id == 0u || fd_id >= GK_APPS_STD_MAX_FDS) return NULL;
    if (!vfs->fds[fd_id].used || vfs->fds[fd_id].fd < 0) return NULL;
    return &vfs->fds[fd_id];
}

void gk_apps_std_dispatch(gk_apps_std_vfs_t *vfs,
                          uint32_t handle, uint32_t sc,
                          const uint8_t *in_enc, uint32_t in_enc_len,
                          uint8_t *out_enc, uint32_t out_enc_cap,
                          uint8_t *read_scratch, uint32_t read_scratch_cap,
                          uint32_t *out_res, uint32_t *out_enc_len) {
    if (!out_res || !out_enc_len) return;
    *out_res = GK_RPC_AEE_EUNSUPPORTED;
    *out_enc_len = 0u;
    if (!vfs) {
        *out_res = GK_RPC_AEE_EINVALID;
        return;
    }

    vfs->diag.rev_calls++;

    uint32_t method = GK_REMOTE_SCALARS_METHOD(sc);
    const uint32_t n_in = GK_REMOTE_SCALARS_INBUFS(sc);
    const uint32_t n_out = GK_REMOTE_SCALARS_OUTBUFS(sc);

    gk_rev_decoded_call_t call;
    if (!gk_fastrpc_decode_inbufs(in_enc, in_enc_len, n_in, n_out, &call)) {
        *out_res = GK_RPC_AEE_EINVALID;
        return;
    }
    if (method == 31u && n_in > 0u && call.in[0].p && call.in[0].s >= 4u) {
        method = gk_rpc_rd32(call.in[0].p);
    }

    /* Handle 0: localctl (remotectl_open / remotectl_close) */
    if (handle == GK_HANDLE_LOCALCTL) {
        if (method == 0u && n_in >= 2u && call.in[0].p && call.in[0].s >= 8u &&
            is_cstr_buf(&call.in[1])) {
            const char *name = (const char *)call.in[1].p;
            uint32_t err_cap = gk_rpc_rd32(call.in[0].p + 4u);
            if (call.has_out_req && n_out >= 2u && call.out_req[1] < err_cap) {
                err_cap = call.out_req[1];
            }
            if (err_cap > GK_FASTRPC_MAX_DLERR_LEN) err_cap = GK_FASTRPC_MAX_DLERR_LEN;
            uint8_t ret_hdr[8];
            memset(ret_hdr, 0, sizeof(ret_hdr));
            if (strcmp(name, "apps_std") == 0) {
                gk_rpc_wr32(ret_hdr + 0u, GK_HANDLE_APPS_STD);
                gk_rpc_wr32(ret_hdr + 4u, 0u);
                *out_res = GK_RPC_AEE_SUCCESS;
            } else if (strcmp(name, "apps_mem") == 0 &&
                       vfs->mem_ops.req_mmap && vfs->mem_ops.req_munmap) {
                gk_rpc_wr32(ret_hdr + 0u, GK_HANDLE_APPS_MEM);
                gk_rpc_wr32(ret_hdr + 4u, 0u);
                *out_res = GK_RPC_AEE_SUCCESS;
            } else {
                gk_rpc_wr32(ret_hdr + 0u, 0u);
                gk_rpc_wr32(ret_hdr + 4u, GK_RPC_AEE_ENOSUCHINTERFACE);
                *out_res = GK_RPC_AEE_ENOSUCHINTERFACE;
                vfs->diag.unknown_cnt++;
            }
            const gk_rev_iobuf_t ob[2] = {{ret_hdr, 8u}, {NULL, err_cap}};
            const uint32_t emit_n = (n_out >= 2u) ? 2u : n_out;
            if (emit_n > 0u) {
                const uint32_t w = gk_fastrpc_encode_outbufs(ob, emit_n, out_enc, out_enc_cap);
                if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
                else *out_enc_len = w;
            }
            return;
        }
        if (method == 1u && n_in >= 1u && call.in[0].p && call.in[0].s >= 4u) {
            uint32_t err_cap = (call.in[0].s >= 8u) ? gk_rpc_rd32(call.in[0].p + 4u)
                                                    : gk_rpc_rd32(call.in[0].p);
            if (call.has_out_req && n_out >= 2u && call.out_req[1] < err_cap) {
                err_cap = call.out_req[1];
            }
            if (err_cap > GK_FASTRPC_MAX_DLERR_LEN) err_cap = GK_FASTRPC_MAX_DLERR_LEN;
            uint8_t z4[4] = {0, 0, 0, 0};
            const gk_rev_iobuf_t ob[2] = {{z4, 4u}, {NULL, err_cap}};
            *out_res = GK_RPC_AEE_SUCCESS;
            const uint32_t emit_n = (n_out >= 2u) ? 2u : n_out;
            if (emit_n > 0u) {
                const uint32_t w = gk_fastrpc_encode_outbufs(ob, emit_n, out_enc, out_enc_cap);
                if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
                else *out_enc_len = w;
            }
            return;
        }
        vfs->diag.unknown_cnt++;
        return;
    }

    /* Handle 2: apps_mem (request_map/unmap 32-bit & 64-bit for DSP dlw ELF loading) */
    if (handle == GK_HANDLE_APPS_MEM) {
        if (!vfs->mem_ops.req_mmap || !vfs->mem_ops.req_munmap) {
            vfs->diag.mem_fail++;
            *out_res = GK_RPC_AEE_EUNSUPPORTED;
            return;
        }
        switch (method) {
        case 0u: { /* request_map(heapid, lflags, rflags, vin32, len32) -> (vapps32, vadsp32) */
            if (n_in < 1u || n_out < 1u || !call.in[0].p || call.in[0].s < 20u) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_EINVALID;
                return;
            }
            const uint32_t rflags = gk_rpc_rd32(call.in[0].p + 8u);
            const uint32_t vin32  = gk_rpc_rd32(call.in[0].p + 12u);
            const int32_t  len32  = (int32_t)gk_rpc_rd32(call.in[0].p + 16u);
            if (rflags != GAOKUN_CDSP_MMAP_ADD_PAGES || vin32 != 0u ||
                len32 <= 0 || (uint64_t)len32 > GK_APPS_MEM_MAX_MAP_BYTES) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_EINVALID;
                return;
            }
            if (call.has_out_req && call.out_req[0] < 8u) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_ENOMEMORY;
                return;
            }
            uint64_t vadsp = 0ULL;
            int32_t dsp_rv = 0;
            const int rc = vfs->mem_ops.req_mmap(vfs->mem_ops.ctx, rflags, 0ULL,
                                                 (uint64_t)len32, &vadsp, &dsp_rv);
            if (rc != 0 || vadsp == 0ULL) {
                vfs->diag.mem_fail++;
                *out_res = (dsp_rv != 0) ? (uint32_t)dsp_rv
                                         : ((rc == -ENOMEM || rc == -ENOSPC) ? GK_RPC_AEE_ENOMEMORY
                                                            : ((rc == -EINVAL) ? GK_RPC_AEE_EINVALID
                                                                               : GK_RPC_AEE_EFAILED));
                return;
            }
            if (vadsp > 0xffffffffULL) {
                int32_t urv = 0;
                (void)vfs->mem_ops.req_munmap(vfs->mem_ops.ctx, vadsp, (uint64_t)len32, &urv);
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_ENOMEMORY;
                return;
            }
            uint8_t out8[8];
            gk_rpc_wr32(out8 + 0u, 0u);
            gk_rpc_wr32(out8 + 4u, (uint32_t)vadsp);
            const gk_rev_iobuf_t ob[1] = {{out8, sizeof(out8)}};
            const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
            if (w == 0u) {
                int32_t urv = 0;
                (void)vfs->mem_ops.req_munmap(vfs->mem_ops.ctx, vadsp, (uint64_t)len32, &urv);
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_ENOMEMORY;
                return;
            }
            vfs->diag.mem_map_ok++;
            *out_res = GK_RPC_AEE_SUCCESS;
            *out_enc_len = w;
            return;
        }
        case 1u: { /* request_unmap(vadsp32, len32) */
            if (n_in < 1u || !call.in[0].p || call.in[0].s < 8u) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_EINVALID;
                return;
            }
            const uint32_t vadsp32 = gk_rpc_rd32(call.in[0].p + 0u);
            const int32_t  len32   = (int32_t)gk_rpc_rd32(call.in[0].p + 4u);
            if (vadsp32 == 0u || len32 < 0 || (uint64_t)len32 > GK_APPS_MEM_MAX_MAP_BYTES) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_EINVALID;
                return;
            }
            int32_t dsp_rv = 0;
            const int rc = vfs->mem_ops.req_munmap(vfs->mem_ops.ctx, (uint64_t)vadsp32,
                                                   (uint64_t)len32, &dsp_rv);
            if (rc != 0) {
                vfs->diag.mem_fail++;
                *out_res = (dsp_rv != 0) ? (uint32_t)dsp_rv : GK_RPC_AEE_EFAILED;
                return;
            }
            vfs->diag.mem_unmap_ok++;
            *out_res = GK_RPC_AEE_SUCCESS;
            return;
        }
        case 2u: { /* request_map64(heapid, lflags, rflags, pad, vin64, len64) -> (vapps64, vadsp64) */
            if (n_in < 1u || n_out < 1u || !call.in[0].p || call.in[0].s < 32u) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_EINVALID;
                return;
            }
            const uint32_t rflags = gk_rpc_rd32(call.in[0].p + 8u);
            const uint64_t vin64  = gk_rpc_rd64(call.in[0].p + 16u);
            const int64_t  len64  = (int64_t)gk_rpc_rd64(call.in[0].p + 24u);
            if (rflags != GAOKUN_CDSP_MMAP_ADD_PAGES || vin64 != 0ULL ||
                len64 <= 0 || (uint64_t)len64 > GK_APPS_MEM_MAX_MAP_BYTES) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_EINVALID;
                return;
            }
            if (call.has_out_req && call.out_req[0] < 16u) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_ENOMEMORY;
                return;
            }
            uint64_t vadsp = 0ULL;
            int32_t dsp_rv = 0;
            const int rc = vfs->mem_ops.req_mmap(vfs->mem_ops.ctx, rflags, 0ULL,
                                                 (uint64_t)len64, &vadsp, &dsp_rv);
            if (rc != 0 || vadsp == 0ULL) {
                vfs->diag.mem_fail++;
                *out_res = (dsp_rv != 0) ? (uint32_t)dsp_rv
                                         : ((rc == -ENOMEM || rc == -ENOSPC) ? GK_RPC_AEE_ENOMEMORY
                                                            : ((rc == -EINVAL) ? GK_RPC_AEE_EINVALID
                                                                               : GK_RPC_AEE_EFAILED));
                return;
            }
            uint8_t out16[16];
            gk_rpc_wr64(out16 + 0u, 0ULL);
            gk_rpc_wr64(out16 + 8u, vadsp);
            const gk_rev_iobuf_t ob[1] = {{out16, sizeof(out16)}};
            const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
            if (w == 0u) {
                int32_t urv = 0;
                (void)vfs->mem_ops.req_munmap(vfs->mem_ops.ctx, vadsp, (uint64_t)len64, &urv);
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_ENOMEMORY;
                return;
            }
            vfs->diag.mem_map_ok++;
            *out_res = GK_RPC_AEE_SUCCESS;
            *out_enc_len = w;
            return;
        }
        case 3u: { /* request_unmap64(vadsp64, len64) */
            if (n_in < 1u || !call.in[0].p || call.in[0].s < 16u) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_EINVALID;
                return;
            }
            const uint64_t vadsp64 = gk_rpc_rd64(call.in[0].p + 0u);
            const int64_t  len64   = (int64_t)gk_rpc_rd64(call.in[0].p + 8u);
            if (vadsp64 == 0ULL || len64 < 0 || (uint64_t)len64 > GK_APPS_MEM_MAX_MAP_BYTES) {
                vfs->diag.mem_fail++;
                *out_res = GK_RPC_AEE_EINVALID;
                return;
            }
            int32_t dsp_rv = 0;
            const int rc = vfs->mem_ops.req_munmap(vfs->mem_ops.ctx, vadsp64,
                                                   (uint64_t)len64, &dsp_rv);
            if (rc != 0) {
                vfs->diag.mem_fail++;
                *out_res = (dsp_rv != 0) ? (uint32_t)dsp_rv : GK_RPC_AEE_EFAILED;
                return;
            }
            vfs->diag.mem_unmap_ok++;
            *out_res = GK_RPC_AEE_SUCCESS;
            return;
        }
        default:
            vfs->diag.unknown_cnt++;
            *out_res = GK_RPC_AEE_EUNSUPPORTED;
            return;
        }
    }

    if (handle != GK_HANDLE_APPS_STD) {
        vfs->diag.unknown_cnt++;
        return;
    }

    switch (method) {
    case 0u: { /* fopen(name, mode) -> fd */
        if (n_in < 3u || !is_cstr_buf(&call.in[1]) || !is_cstr_buf(&call.in[2])) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        uint32_t fd_id = 0u;
        *out_res = vfs_open_file(vfs,
                                 (const char *)call.in[1].p, call.in[1].s - 1u,
                                 (const char *)call.in[2].p, call.in[2].s - 1u,
                                 &fd_id);
        if (*out_res == GK_RPC_AEE_SUCCESS) {
            uint8_t b[4];
            gk_rpc_wr32(b, fd_id);
            const gk_rev_iobuf_t ob[1] = {{b, 4u}};
            const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
            if (w == 0u) {
                /* Roll back leaked slot on output buffer overflow. */
                gk_apps_std_slot_t *s = get_slot(vfs, fd_id);
                if (s) { close(s->fd); s->fd = -1; s->used = 0; }
                *out_res = GK_RPC_AEE_ENOMEMORY;
            } else {
                *out_enc_len = w;
            }
        }
        return;
    }
    case 19u: /* fopen_with_env(env, delim, name, mode) -> fd */
    case 36u: { /* fopen_with_env2 */
        if (n_in < 5u || !is_cstr_buf(&call.in[3]) || !is_cstr_buf(&call.in[4])) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        uint32_t fd_id = 0u;
        *out_res = vfs_open_file(vfs,
                                 (const char *)call.in[3].p, call.in[3].s - 1u,
                                 (const char *)call.in[4].p, call.in[4].s - 1u,
                                 &fd_id);
        if (*out_res == GK_RPC_AEE_SUCCESS) {
            uint8_t b[4];
            gk_rpc_wr32(b, fd_id);
            const gk_rev_iobuf_t ob[1] = {{b, 4u}};
            const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
            if (w == 0u) {
                gk_apps_std_slot_t *s = get_slot(vfs, fd_id);
                if (s) { close(s->fd); s->fd = -1; s->used = 0; }
                *out_res = GK_RPC_AEE_ENOMEMORY;
            } else {
                *out_enc_len = w;
            }
        }
        return;
    }
    case 2u:  /* fflush */
    case 14u: /* clearerr */
    case 15u: /* print_string */
    case 17u: /* setenv (no-op in read-only sandbox) */
    case 18u: /* unsetenv */
    case 23u: { /* fsync */
        uint8_t z4[4] = {0, 0, 0, 0};
        *out_res = GK_RPC_AEE_SUCCESS;
        if (method == 2u && n_out > 0u) {
            const gk_rev_iobuf_t ob[1] = {{z4, 4u}};
            const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
            if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
            else *out_enc_len = w;
        }
        return;
    }
    case 3u: { /* fclose(fd) */
        if (n_in < 1u || !call.in[0].p || call.in[0].s < 4u) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        gk_apps_std_slot_t *s = get_slot(vfs, gk_rpc_rd32(call.in[0].p));
        if (!s) {
            *out_res = GK_RPC_AEE_EFAILED;
            return;
        }
        close(s->fd);
        s->fd = -1;
        s->used = 0;
        s->size = 0u;
        s->pos = 0u;
        *out_res = GK_RPC_AEE_SUCCESS;
        return;
    }
    case 4u: { /* fread(fd, req_sz) -> {bytesRead, bEOF}, buf[req_sz] */
        if (n_in < 1u || !call.in[0].p || call.in[0].s < 8u) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        gk_apps_std_slot_t *s = get_slot(vfs, gk_rpc_rd32(call.in[0].p));
        if (!s) {
            *out_res = GK_RPC_AEE_EFAILED;
            return;
        }
        uint32_t req_sz = gk_rpc_rd32(call.in[0].p + 4u);
        if (call.has_out_req && n_out >= 2u && call.out_req[1] < req_sz) {
            req_sz = call.out_req[1];
        }
        /* Output encoding framing for {hdr[8], payload[req_sz]} consumes 24 B:
         * [4B len0][4B pad][8B hdr][4B len1][4B pad] + req_sz. */
        const uint32_t enc_cap = (out_enc_cap > 24u) ? (out_enc_cap - 24u) : 0u;
        uint32_t cap = (read_scratch_cap < GK_APPS_STD_MAX_READ_BYTES)
                           ? read_scratch_cap
                           : GK_APPS_STD_MAX_READ_BYTES;
        if (enc_cap < cap) cap = enc_cap;
        if (req_sz > 0u && (cap == 0u || !read_scratch)) {
            *out_res = GK_RPC_AEE_ENOMEMORY;
            return;
        }
        if (req_sz > cap) req_sz = cap;

        const uint64_t saved_pos = s->pos;
        uint32_t n_read = 0u;
        while (n_read < req_sz && s->pos < s->size) {
            const uint64_t avail = s->size - s->pos;
            const uint32_t chunk = ((uint64_t)(req_sz - n_read) < avail)
                                       ? (req_sz - n_read)
                                       : (uint32_t)avail;
            const ssize_t r = pread(s->fd, read_scratch + n_read, chunk, (off_t)s->pos);
            if (r < 0) {
                if (errno == EINTR) continue;
                s->pos = saved_pos;
                *out_res = GK_RPC_AEE_EFAILED;
                return;
            }
            if (r == 0) break;
            n_read += (uint32_t)r;
            s->pos += (uint64_t)r;
        }
        if (n_read < req_sz && read_scratch) {
            memset(read_scratch + n_read, 0, req_sz - n_read);
        }
        const uint32_t eof = (n_read < req_sz) ? 1u : 0u;

        uint8_t hdr[8];
        gk_rpc_wr32(hdr + 0u, n_read);
        gk_rpc_wr32(hdr + 4u, eof);
        const gk_rev_iobuf_t ob[2] = {{hdr, 8u}, {read_scratch, req_sz}};
        const uint32_t w = gk_fastrpc_encode_outbufs(ob, 2u, out_enc, out_enc_cap);
        if (w == 0u) {
            s->pos = saved_pos;
            *out_res = GK_RPC_AEE_ENOMEMORY;
        } else {
            vfs->diag.read_cnt++;
            *out_res = GK_RPC_AEE_SUCCESS;
            *out_enc_len = w;
        }
        return;
    }
    case 5u:  /* fwrite */
    case 24u: /* fremove */
    case 29u: /* mkdir */
    case 30u: /* rmdir */
    case 32u: /* ftrunc */
    case 33u: { /* frename */
        vfs->diag.refused_cnt++;
        *out_res = GK_RPC_AEE_EUNSUPPORTED;
        return;
    }
    case 8u: { /* ftell(fd) -> pos32 */
        if (n_in < 1u || !call.in[0].p || call.in[0].s < 4u) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        gk_apps_std_slot_t *s = get_slot(vfs, gk_rpc_rd32(call.in[0].p));
        if (!s) { *out_res = GK_RPC_AEE_EFAILED; return; }
        uint8_t b[4];
        gk_rpc_wr32(b, (uint32_t)(s->pos > 0xffffffffULL ? 0xffffffffu : s->pos));
        const gk_rev_iobuf_t ob[1] = {{b, 4u}};
        const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
        if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
        else { *out_res = GK_RPC_AEE_SUCCESS; *out_enc_len = w; }
        return;
    }
    case 9u: { /* fseek(fd, off32, whence) */
        if (n_in < 1u || !call.in[0].p || call.in[0].s < 12u) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        gk_apps_std_slot_t *s = get_slot(vfs, gk_rpc_rd32(call.in[0].p));
        if (!s) { *out_res = GK_RPC_AEE_EFAILED; return; }
        const int64_t off = (int64_t)(int32_t)gk_rpc_rd32(call.in[0].p + 4u);
        const uint32_t whence = gk_rpc_rd32(call.in[0].p + 8u);
        int64_t np = 0;
        if (whence == 0u) np = off;
        else if (whence == 1u) np = (int64_t)s->pos + off;
        else if (whence == 2u) np = (int64_t)s->size + off;
        else { *out_res = GK_RPC_AEE_EINVALID; return; }
        if (np < 0 || (uint64_t)np > s->size) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        s->pos = (uint64_t)np;
        *out_res = GK_RPC_AEE_SUCCESS;
        return;
    }
    case 10u: { /* flen(fd) -> len64 */
        if (n_in < 1u || !call.in[0].p || call.in[0].s < 4u) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        gk_apps_std_slot_t *s = get_slot(vfs, gk_rpc_rd32(call.in[0].p));
        if (!s) { *out_res = GK_RPC_AEE_EFAILED; return; }
        uint8_t b[8];
        gk_rpc_wr64(b, s->size);
        const gk_rev_iobuf_t ob[1] = {{b, 8u}};
        const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
        if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
        else { *out_res = GK_RPC_AEE_SUCCESS; *out_enc_len = w; }
        return;
    }
    case 11u: { /* rewind(fd) */
        if (n_in < 1u || !call.in[0].p || call.in[0].s < 4u) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        gk_apps_std_slot_t *s = get_slot(vfs, gk_rpc_rd32(call.in[0].p));
        if (!s) { *out_res = GK_RPC_AEE_EFAILED; return; }
        s->pos = 0u;
        *out_res = GK_RPC_AEE_SUCCESS;
        return;
    }
    case 12u: { /* feof(fd) -> u32 */
        if (n_in < 1u || !call.in[0].p || call.in[0].s < 4u) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        gk_apps_std_slot_t *s = get_slot(vfs, gk_rpc_rd32(call.in[0].p));
        if (!s) { *out_res = GK_RPC_AEE_EFAILED; return; }
        uint8_t b[4];
        gk_rpc_wr32(b, (s->pos >= s->size) ? 1u : 0u);
        const gk_rev_iobuf_t ob[1] = {{b, 4u}};
        const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
        if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
        else { *out_res = GK_RPC_AEE_SUCCESS; *out_enc_len = w; }
        return;
    }
    case 13u: { /* ferror(fd) -> 0 */
        if (n_in < 1u || !call.in[0].p || call.in[0].s < 4u) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        if (!get_slot(vfs, gk_rpc_rd32(call.in[0].p))) { *out_res = GK_RPC_AEE_EFAILED; return; }
        uint8_t z4[4] = {0, 0, 0, 0};
        const gk_rev_iobuf_t ob[1] = {{z4, 4u}};
        const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
        if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
        else { *out_res = GK_RPC_AEE_SUCCESS; *out_enc_len = w; }
        return;
    }
    case 16u: { /* getenv(name) -> lenReq32, valBuf */
        if (n_in < 2u || !is_cstr_buf(&call.in[1])) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        const char *en = (const char *)call.in[1].p;
        const char *val = NULL;
        if (strcmp(en, "ADSP_LIBRARY_PATH") == 0 ||
            strcmp(en, "DSP_LIBRARY_PATH") == 0 ||
            strcmp(en, "CDSP_LIBRARY_PATH") == 0) {
            val = vfs->env_library_path;
        }
        if (!val) {
            *out_res = 0xffffffffu;
            return;
        }
        const uint32_t vlen = (uint32_t)(strlen(val) + 1u);
        uint32_t out_cap = (call.has_out_req && n_out >= 2u) ? call.out_req[1] : vlen;
        /* Output encoding framing for {req4[4], valBuf[out_cap]} consumes 16 B:
         * [4B len0][4B pad][4B req4][4B len1] + out_cap (offset 16 is 8B-aligned). */
        const uint32_t enc_cap = (out_enc_cap > 16u) ? (out_enc_cap - 16u) : 0u;
        uint32_t max_cap = (read_scratch && read_scratch_cap > 0u)
                               ? ((read_scratch_cap < GK_APPS_STD_MAX_READ_BYTES)
                                      ? read_scratch_cap
                                      : GK_APPS_STD_MAX_READ_BYTES)
                               : 0u;
        if (enc_cap < max_cap) max_cap = enc_cap;
        if (out_cap > max_cap) out_cap = max_cap;
        if (out_cap > 0u) {
            memset(read_scratch, 0, out_cap);
            const uint32_t copy = (vlen < out_cap) ? vlen : out_cap;
            memcpy(read_scratch, val, copy);
            read_scratch[out_cap - 1u] = 0u;
        }
        uint8_t req4[4];
        gk_rpc_wr32(req4, vlen);
        const gk_rev_iobuf_t ob[2] = {{req4, 4u}, {read_scratch, out_cap}};
        const uint32_t emit_n = (n_out >= 2u) ? 2u : 1u;
        const uint32_t w = gk_fastrpc_encode_outbufs(ob, emit_n, out_enc, out_enc_cap);
        if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
        else { *out_res = GK_RPC_AEE_SUCCESS; *out_enc_len = w; }
        return;
    }
    case 22u: { /* fileExists(path) -> u8 */
        if (n_in < 2u || !is_cstr_buf(&call.in[1])) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        uint8_t ex = 0u;
        char rel[GK_APPS_STD_MAX_PATH_LEN + 1u];
        if (gk_apps_std_sanitize_relpath(vfs, (const char *)call.in[1].p, call.in[1].s - 1u,
                                         rel, sizeof(rel))) {
            int fd = -1;
            struct stat st;
            if (open_sandboxed_regular(vfs, rel, &fd, &st) == 0) {
                close(fd);
                ex = 1u;
            }
        } else {
            vfs->diag.traversal_rejected++;
        }
        const gk_rev_iobuf_t ob[1] = {{&ex, 1u}};
        const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
        if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
        else { *out_res = GK_RPC_AEE_SUCCESS; *out_enc_len = w; }
        return;
    }
    case 31u: { /* stat(path) -> stat[96] */
        if (n_in < 2u || !is_cstr_buf(&call.in[1])) {
            *out_res = GK_RPC_AEE_EINVALID;
            return;
        }
        char rel[GK_APPS_STD_MAX_PATH_LEN + 1u];
        if (!gk_apps_std_sanitize_relpath(vfs, (const char *)call.in[1].p, call.in[1].s - 1u,
                                          rel, sizeof(rel))) {
            vfs->diag.traversal_rejected++;
            *out_res = GK_RPC_AEE_EPRIVLEVEL;
            return;
        }
        int fd = -1;
        struct stat st;
        const int rc = open_sandboxed_regular(vfs, rel, &fd, &st);
        if (rc != 0) {
            *out_res = (rc == -ELOOP || rc == -EACCES || rc == -EPERM)
                           ? GK_RPC_AEE_EPRIVLEVEL
                           : GK_RPC_AEE_EFAILED;
            return;
        }
        close(fd);
        vfs->diag.stat_cnt++;
        uint8_t raw[96];
        memset(raw, 0, sizeof(raw));
        gk_rpc_wr64(raw + 16u, (uint64_t)st.st_ino);
        gk_rpc_wr32(raw + 24u, 0100444u);
        gk_rpc_wr32(raw + 28u, 1u);
        gk_rpc_wr64(raw + 40u, (uint64_t)st.st_size);
        const gk_rev_iobuf_t ob[1] = {{raw, sizeof(raw)}};
        const uint32_t w = gk_fastrpc_encode_outbufs(ob, 1u, out_enc, out_enc_cap);
        if (w == 0u) *out_res = GK_RPC_AEE_ENOMEMORY;
        else { *out_res = GK_RPC_AEE_SUCCESS; *out_enc_len = w; }
        return;
    }
    default:
        vfs->diag.unknown_cnt++;
        *out_res = GK_RPC_AEE_EUNSUPPORTED;
        return;
    }
}
