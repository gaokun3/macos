/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Userland FastRPC client library for SC8280XP CDSP0 (GaokunCdsp). */
#include "libgaokun_cdsprpc.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__) && !defined(GK_CDSPRPC_NO_IOKIT)
#include <CoreFoundation/CoreFoundation.h>
#include <IOKit/IOKitLib.h>
#include <mach/mach.h>
#define GK_HAS_IOKIT_TRANSPORT 1
#else
#define GK_HAS_IOKIT_TRANSPORT 0
#endif

typedef struct {
    int           used;
    gk_cdsp_buf_t buf;
} gk_tracked_buf_t;

struct gk_cdsp_session {
    gk_cdsp_transport_t transport;
    int                 owns_transport;
    int                 pd_initialized;
    int                 pd_unsigned;
    _Atomic int         session_quarantined;
    uint32_t            client_id;
    uint32_t            cb_reg;
    uint32_t            smmu_cb_idx;
    uint32_t            sid;

    pthread_mutex_t     vfs_lock;
    gk_apps_std_vfs_t   vfs;
    int                 vfs_ready;

    gk_cdsp_buf_t       shell_buf;
    int                 has_shell_buf;

    gk_cdsp_buf_t       listener_in;
    gk_cdsp_buf_t       listener_out;
    uint8_t            *listener_scratch;
    int                 listener_prepared;
    int                 listener_init2_sent;
    uint32_t            listener_prev_ctx;
    uint32_t            listener_prev_res;
    uint32_t            listener_prev_out_len;

    pthread_t           listener_thread;
    int                 listener_running;
    _Atomic int         listener_stop;

    pthread_mutex_t     lock;
    gk_tracked_buf_t    tracked[GK_CDSP_MAX_TRACKED_BUFS];
};

#if GK_HAS_IOKIT_TRANSPORT
typedef struct {
    io_connect_t conn;
} gk_iokit_ctx_t;

static int iokit_call_method(void *vctx, uint32_t selector,
                             const uint64_t *scalar_in, uint32_t scalar_in_cnt,
                             const void *struct_in, size_t struct_in_sz,
                             uint64_t *scalar_out, uint32_t *scalar_out_cnt,
                             void *struct_out, size_t *struct_out_sz) {
    gk_iokit_ctx_t *ic = (gk_iokit_ctx_t *)vctx;
    if (!ic || ic->conn == IO_OBJECT_NULL) return -EBADF;
    const kern_return_t kr = IOConnectCallMethod(
        ic->conn, selector,
        scalar_in, scalar_in_cnt,
        struct_in, struct_in_sz,
        scalar_out, scalar_out_cnt,
        struct_out, struct_out_sz);
    if (kr == KERN_SUCCESS) return 0;
    if (kr == kIOReturnTimeout) return -ETIMEDOUT;
    if (kr == kIOReturnNotPermitted || kr == kIOReturnNotPrivileged) return -EPERM;
    if (kr == kIOReturnBadArgument) return -EINVAL;
    if (kr == kIOReturnNoMemory) return -ENOMEM;
    if (kr == kIOReturnNoSpace) return -ENOSPC;
    if (kr == kIOReturnNotFound) return -ENOENT;
    if (kr == kIOReturnAborted) return -ECANCELED;
    if (kr == kIOReturnBusy) return -EBUSY;
    if (kr == kIOReturnNotOpen || kr == kIOReturnNotAttached) return -ENODEV;
    return -EIO;
}

static int iokit_map_dma(void *vctx, uint32_t buf_handle, uint64_t kernel_user_va,
                         size_t size, void **out_ptr) {
    if (!out_ptr || size == 0u) return -EINVAL;
    *out_ptr = NULL;
    if (kernel_user_va != 0ULL) {
        *out_ptr = (void *)(uintptr_t)kernel_user_va;
        return 0;
    }
    gk_iokit_ctx_t *ic = (gk_iokit_ctx_t *)vctx;
    if (!ic || ic->conn == IO_OBJECT_NULL) return -EBADF;
    mach_vm_address_t addr = 0;
    mach_vm_size_t mapped = 0;
    const kern_return_t kr = IOConnectMapMemory64(
        ic->conn, buf_handle, mach_task_self(), &addr, &mapped, kIOMapAnywhere);
    if (kr != KERN_SUCCESS || addr == 0) return -ENOMEM;
    if (mapped < size) {
        (void)IOConnectUnmapMemory64(ic->conn, buf_handle, mach_task_self(), addr);
        return -ENOMEM;
    }
    *out_ptr = (void *)(uintptr_t)addr;
    return 0;
}

static void iokit_unmap_dma(void *vctx, uint32_t buf_handle, void *ptr, size_t size) {
    (void)size;
    gk_iokit_ctx_t *ic = (gk_iokit_ctx_t *)vctx;
    if (!ic || ic->conn == IO_OBJECT_NULL || !ptr) return;
    (void)IOConnectUnmapMemory64(ic->conn, buf_handle, mach_task_self(),
                                 (mach_vm_address_t)(uintptr_t)ptr);
}

static void iokit_close_conn(void *vctx) {
    gk_iokit_ctx_t *ic = (gk_iokit_ctx_t *)vctx;
    if (!ic) return;
    if (ic->conn != IO_OBJECT_NULL) {
        (void)IOServiceClose(ic->conn);
        ic->conn = IO_OBJECT_NULL;
    }
    free(ic);
}

static int open_iokit_transport(gk_cdsp_transport_t *out) {
    CFMutableDictionaryRef matching = IOServiceMatching(GAOKUN_CDSP_SERVICE_NAME);
    if (!matching) return -ENOMEM;
    const io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, matching);
    if (svc == IO_OBJECT_NULL) return -ENOENT;
    io_connect_t conn = IO_OBJECT_NULL;
    const kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0u, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == IO_OBJECT_NULL) return -EACCES;

    gk_iokit_ctx_t *ic = (gk_iokit_ctx_t *)calloc(1u, sizeof(*ic));
    if (!ic) {
        (void)IOServiceClose(conn);
        return -ENOMEM;
    }
    ic->conn = conn;
    out->ctx = ic;
    out->call_method = iokit_call_method;
    out->map_dma = iokit_map_dma;
    out->unmap_dma = iokit_unmap_dma;
    out->close_conn = iokit_close_conn;
    return 0;
}
#endif

static int track_buf_locked(gk_cdsp_session_t *sess, const gk_cdsp_buf_t *buf) {
    for (uint32_t i = 0u; i < GK_CDSP_MAX_TRACKED_BUFS; ++i) {
        if (!sess->tracked[i].used) {
            sess->tracked[i].used = 1;
            sess->tracked[i].buf = *buf;
            return 0;
        }
    }
    return -ENOMEM;
}

static gk_tracked_buf_t *find_tracked_locked(gk_cdsp_session_t *sess, uint32_t buf_handle) {
    if (buf_handle == 0u) return NULL;
    for (uint32_t i = 0u; i < GK_CDSP_MAX_TRACKED_BUFS; ++i) {
        if (sess->tracked[i].used && sess->tracked[i].buf.buf_handle == buf_handle) {
            return &sess->tracked[i];
        }
    }
    return NULL;
}

static int validate_buf_resp(const gaokun_cdsp_buf_resp_t *resp, uint64_t min_bytes) {
    if (!resp || resp->buf_handle == 0u) return 0;
    if (!gaokun_cdsp_valid_cb_reg(resp->cb_reg)) return 0;
    if (!gaokun_cdsp_valid_iova_range(resp->iova, resp->mapped_size)) return 0;
    if ((uint64_t)resp->mapped_size < min_bytes) return 0;
    uint64_t expected_addr = 0ULL;
    if (!gaokun_cdsp_encode_checked(resp->cb_reg, resp->iova, resp->mapped_size, &expected_addr)) {
        return 0;
    }
    if (resp->dsp_addr != expected_addr) return 0;
    return 1;
}

static void raw_unmap_handle(gk_cdsp_session_t *sess, uint32_t buf_handle) {
    if (!sess || !sess->transport.call_method || buf_handle == 0u) return;
    const uint64_t sc = (uint64_t)buf_handle;
    (void)sess->transport.call_method(sess->transport.ctx, GaokunCdspMethodUnmapBuf,
                                      &sc, 1u, NULL, 0u, NULL, NULL, NULL, NULL);
}

static int vfs_req_mmap_cb(void *ctx, uint32_t flags, uint64_t vaddrin, uint64_t size,
                           uint64_t *out_vaddrout, int32_t *out_dsp_rv) {
    return gk_cdsp_req_mmap((gk_cdsp_session_t *)ctx, flags, vaddrin, size,
                            out_vaddrout, out_dsp_rv);
}

static int vfs_req_munmap_cb(void *ctx, uint64_t vaddrout, uint64_t size, int32_t *out_dsp_rv) {
    return gk_cdsp_req_munmap((gk_cdsp_session_t *)ctx, vaddrout, size, out_dsp_rv);
}

int gk_cdsp_open(const gk_cdsp_open_opts_t *opts, gk_cdsp_session_t **out_sess) {
    if (!out_sess) return -EINVAL;
    *out_sess = NULL;

    gk_cdsp_session_t *sess = (gk_cdsp_session_t *)calloc(1u, sizeof(*sess));
    if (!sess) return -ENOMEM;

    if (pthread_mutex_init(&sess->lock, NULL) != 0) {
        free(sess);
        return -ENOMEM;
    }
    if (pthread_mutex_init(&sess->vfs_lock, NULL) != 0) {
        pthread_mutex_destroy(&sess->lock);
        free(sess);
        return -ENOMEM;
    }
    atomic_init(&sess->listener_stop, 0);
    atomic_init(&sess->session_quarantined, 0);

    if (opts && opts->transport) {
        if (!opts->transport->call_method) {
            pthread_mutex_destroy(&sess->vfs_lock);
            pthread_mutex_destroy(&sess->lock);
            free(sess);
            return -EINVAL;
        }
        sess->transport = *opts->transport;
        sess->owns_transport = 0;
    } else {
#if GK_HAS_IOKIT_TRANSPORT
        const int rc = open_iokit_transport(&sess->transport);
        if (rc != 0) {
            pthread_mutex_destroy(&sess->vfs_lock);
            pthread_mutex_destroy(&sess->lock);
            free(sess);
            return rc;
        }
        sess->owns_transport = 1;
#else
        pthread_mutex_destroy(&sess->vfs_lock);
        pthread_mutex_destroy(&sess->lock);
        free(sess);
        return -ENODEV;
#endif
    }

    const char *dsp_dir = (opts && opts->dsp_dir && opts->dsp_dir[0])
                              ? opts->dsp_dir
                              : GK_APPS_STD_DEFAULT_ROOT;
    const int req_root = opts ? opts->require_root_owned : 0;
    if (gk_apps_std_init(&sess->vfs, dsp_dir, req_root) == 0) {
        gk_apps_mem_ops_t mem_ops;
        mem_ops.ctx = sess;
        mem_ops.req_mmap = vfs_req_mmap_cb;
        mem_ops.req_munmap = vfs_req_munmap_cb;
        gk_apps_std_set_mem_ops(&sess->vfs, &mem_ops);
        sess->vfs_ready = 1;
    }

    *out_sess = sess;
    return 0;
}

static void flush_listener_reply(gk_cdsp_session_t *sess) {
    if (!sess || !sess->transport.call_method || !sess->listener_prepared ||
        sess->listener_prev_ctx == 0u) {
        return;
    }
    gaokun_cdsp_listener_req_t req;
    memset(&req, 0, sizeof(req));
    req.prev_ctx = sess->listener_prev_ctx;
    req.prev_result = sess->listener_prev_res;
    req.out_buf_handle = sess->listener_out.buf_handle;
    req.out_buf_len = sess->listener_prev_out_len;
    req.in_buf_handle = sess->listener_in.buf_handle;
    req.in_buf_cap = sess->listener_in.mapped_size;
    req.timeout_ms = 100u;
    req.flags = GAOKUN_CDSP_LISTENER_FLAG_CLOSE;

    gaokun_cdsp_listener_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);
    (void)sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodListenerNext,
        NULL, 0u, &req, sizeof(req), NULL, NULL, &resp, &resp_sz);

    sess->listener_prev_ctx = 0u;
    sess->listener_prev_res = GK_RPC_AEE_SUCCESS;
    sess->listener_prev_out_len = 0u;
}

void gk_cdsp_close(gk_cdsp_session_t *sess) {
    if (!sess) return;

    gk_cdsp_listener_stop(sess);
    /* Flush any reply staged by manual single-step gk_cdsp_listener_pump_once(). */
    flush_listener_reply(sess);

    /* Release the DSP PD BEFORE unmapping shell/listener/tensor buffers so the
     * DSP can never DMA into freed IOVA during teardown. If SessionClose fails
     * or times out, quarantine all unmaps per PR #135 safety invariant. */
    if (sess->pd_initialized && sess->transport.call_method) {
        const int crc = sess->transport.call_method(
            sess->transport.ctx, GaokunCdspMethodSessionClose,
            NULL, 0u, NULL, 0u, NULL, NULL, NULL, NULL);
        if (crc != 0) {
            atomic_store_explicit(&sess->session_quarantined, 1, memory_order_release);
        }
        sess->pd_initialized = 0;
    }

    const int quarantined = atomic_load_explicit(&sess->session_quarantined, memory_order_acquire);

    if (sess->listener_prepared) {
        if (!quarantined) {
            (void)gk_cdsp_unmap_buf(sess, &sess->listener_out);
            (void)gk_cdsp_unmap_buf(sess, &sess->listener_in);
        }
        free(sess->listener_scratch);
        sess->listener_scratch = NULL;
        sess->listener_prepared = 0;
    }

    if (sess->has_shell_buf) {
        if (!quarantined) {
            (void)gk_cdsp_unmap_buf(sess, &sess->shell_buf);
        }
        sess->has_shell_buf = 0;
    }

    /* Unmap any remaining caller-allocated buffers cleanly when not quarantined. */
    if (!quarantined) {
        for (uint32_t i = 0u; i < GK_CDSP_MAX_TRACKED_BUFS; ++i) {
            if (sess->tracked[i].used) {
                gk_cdsp_buf_t b = sess->tracked[i].buf;
                (void)gk_cdsp_unmap_buf(sess, &b);
            }
        }
    }

    if (sess->vfs_ready) {
        gk_apps_std_destroy(&sess->vfs);
        sess->vfs_ready = 0;
    }

    if (sess->transport.close_conn) {
        sess->transport.close_conn(sess->transport.ctx);
    }

    pthread_mutex_destroy(&sess->vfs_lock);
    pthread_mutex_destroy(&sess->lock);
    free(sess);
}

int gk_cdsp_get_info(gk_cdsp_session_t *sess, gaokun_cdsp_info_t *out_info) {
    if (!sess || !out_info || !sess->transport.call_method) return -EINVAL;
    memset(out_info, 0, sizeof(*out_info));
    size_t out_sz = sizeof(*out_info);
    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodGetInfo,
        NULL, 0u, NULL, 0u, NULL, NULL, out_info, &out_sz);
    if (rc != 0) return rc;
    if (out_sz != sizeof(*out_info)) return -EPROTO;
    if (out_info->abi_version != GAOKUN_CDSP_ABI_VERSION) return -EPROTO;
    return 0;
}

int gk_cdsp_req_mmap(gk_cdsp_session_t *sess, uint32_t flags, uint64_t vaddrin, uint64_t size,
                     uint64_t *out_vaddrout, int32_t *out_dsp_rv) {
    if (out_vaddrout) *out_vaddrout = 0ULL;
    if (out_dsp_rv) *out_dsp_rv = 0;
    if (!sess || !sess->transport.call_method || !out_vaddrout) return -EINVAL;
    if (atomic_load_explicit(&sess->session_quarantined, memory_order_acquire)) return -EBUSY;
    if (flags != GAOKUN_CDSP_MMAP_ADD_PAGES || vaddrin != 0ULL ||
        size == 0ULL || size > GAOKUN_CDSP_REQ_MMAP_MAX_BYTES) {
        return -EINVAL;
    }

    gaokun_cdsp_req_mmap_req_t req;
    memset(&req, 0, sizeof(req));
    req.flags = flags;
    req.vaddrin = vaddrin;
    req.size = size;

    gaokun_cdsp_req_mmap_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);
    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodReqMmap,
        NULL, 0u, &req, sizeof(req), NULL, NULL, &resp, &resp_sz);
    if (rc != 0) {
        if (rc == -ETIMEDOUT || rc == -EIO || rc == -EBUSY) {
            atomic_store_explicit(&sess->session_quarantined, 1, memory_order_release);
        }
        return rc;
    }
    if (resp_sz != sizeof(resp)) return -EPROTO;
    if (out_dsp_rv) *out_dsp_rv = resp.dsp_retval;
    if (resp.dsp_retval != 0) return -EIO;
    if (resp.vaddrout == 0ULL || resp.mapped_size < size) return -EPROTO;
    *out_vaddrout = resp.vaddrout;
    return 0;
}

int gk_cdsp_req_munmap(gk_cdsp_session_t *sess, uint64_t vaddrout, uint64_t size,
                       int32_t *out_dsp_rv) {
    if (out_dsp_rv) *out_dsp_rv = 0;
    if (!sess || !sess->transport.call_method) return -EINVAL;
    if (atomic_load_explicit(&sess->session_quarantined, memory_order_acquire)) return -EBUSY;
    if (vaddrout == 0ULL || size > GAOKUN_CDSP_REQ_MMAP_MAX_BYTES) return -EINVAL;

    gaokun_cdsp_req_munmap_req_t req;
    memset(&req, 0, sizeof(req));
    req.vaddrout = vaddrout;
    req.size = size;

    gaokun_cdsp_req_munmap_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);
    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodReqMunmap,
        NULL, 0u, &req, sizeof(req), NULL, NULL, &resp, &resp_sz);
    if (rc != 0) {
        if (rc == -ETIMEDOUT || rc == -EIO || rc == -EBUSY) {
            atomic_store_explicit(&sess->session_quarantined, 1, memory_order_release);
        }
        return rc;
    }
    if (resp_sz != sizeof(resp)) return -EPROTO;
    if (out_dsp_rv) *out_dsp_rv = resp.dsp_retval;
    return (resp.dsp_retval == 0) ? 0 : -EIO;
}

int gk_cdsp_alloc_dma(gk_cdsp_session_t *sess, size_t size, int read_only, gk_cdsp_buf_t *out_buf) {
    if (!sess || !out_buf || !sess->transport.call_method) return -EINVAL;
    memset(out_buf, 0, sizeof(*out_buf));
    if (atomic_load_explicit(&sess->session_quarantined, memory_order_acquire)) return -EBUSY;
    if (size == 0u || size > GK_CDSP_MAX_IOSURFACE_SZ) return -EINVAL;

    /* Round allocation request up to 16 KiB host/QuRT page alignment without overflow. */
    const uint64_t align = GAOKUN_CDSP_PAGE_ALIGN;
    if ((uint64_t)size > UINT64_MAX - align) return -EINVAL;
    const uint64_t aligned = (((uint64_t)size) + (align - 1ULL)) & ~(align - 1ULL);
    if (aligned > GK_CDSP_MAX_IOSURFACE_SZ) return -EINVAL;

    gaokun_cdsp_alloc_dma_req_t req;
    memset(&req, 0, sizeof(req));
    req.size = aligned;
    req.flags = read_only ? GAOKUN_CDSP_BUF_FLAG_RO : 0u;

    gaokun_cdsp_buf_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);
    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodAllocDma,
        NULL, 0u, &req, sizeof(req), NULL, NULL, &resp, &resp_sz);
    if (rc != 0) return rc;
    if (resp_sz != sizeof(resp) || !validate_buf_resp(&resp, aligned)) {
        raw_unmap_handle(sess, resp.buf_handle);
        return -EPROTO;
    }

    void *cpu_ptr = NULL;
    int needs_unmap_cpu = 0;
    if (sess->transport.map_dma) {
        const int mrc = sess->transport.map_dma(
            sess->transport.ctx, resp.buf_handle, resp.user_va, resp.mapped_size, &cpu_ptr);
        if (mrc != 0 || !cpu_ptr) {
            raw_unmap_handle(sess, resp.buf_handle);
            return mrc ? mrc : -ENOMEM;
        }
        needs_unmap_cpu = (resp.user_va == 0ULL) ? 1 : 0;
    } else if (resp.user_va != 0ULL) {
        cpu_ptr = (void *)(uintptr_t)resp.user_va;
    } else {
        raw_unmap_handle(sess, resp.buf_handle);
        return -EPROTO;
    }

    gk_cdsp_buf_t b;
    memset(&b, 0, sizeof(b));
    b.buf_handle = resp.buf_handle;
    b.cb_reg = resp.cb_reg;
    b.iova = resp.iova;
    b.mapped_size = resp.mapped_size;
    b.dsp_addr = resp.dsp_addr;
    b.cpu_ptr = cpu_ptr;
    b.cpu_size = resp.mapped_size;
    b.read_only = read_only ? 1 : 0;
    b.needs_unmap_cpu = needs_unmap_cpu;

    pthread_mutex_lock(&sess->lock);
    const int trc = track_buf_locked(sess, &b);
    pthread_mutex_unlock(&sess->lock);
    if (trc != 0) {
        if (b.needs_unmap_cpu && sess->transport.unmap_dma) {
            sess->transport.unmap_dma(sess->transport.ctx, b.buf_handle, b.cpu_ptr, b.cpu_size);
        }
        raw_unmap_handle(sess, b.buf_handle);
        return trc;
    }

    *out_buf = b;
    return 0;
}

int gk_cdsp_import_iosurface(gk_cdsp_session_t *sess,
                             uint32_t surface_id, uint32_t seed,
                             uint64_t expected_bytes, int read_only,
                             gk_cdsp_buf_t *out_buf) {
    if (!sess || !out_buf || !sess->transport.call_method) return -EINVAL;
    memset(out_buf, 0, sizeof(*out_buf));
    if (atomic_load_explicit(&sess->session_quarantined, memory_order_acquire)) return -EBUSY;
    if (surface_id == 0u || expected_bytes == 0u || expected_bytes > GK_CDSP_MAX_IOSURFACE_SZ) {
        return -EINVAL;
    }

    gaokun_cdsp_import_iosurface_req_t req;
    memset(&req, 0, sizeof(req));
    req.surface_id = surface_id;
    req.seed = seed;
    req.flags = read_only ? GAOKUN_CDSP_BUF_FLAG_RO : 0u;
    req.expected_bytes = expected_bytes;

    gaokun_cdsp_buf_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);
    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodImportIOSurface,
        NULL, 0u, &req, sizeof(req), NULL, NULL, &resp, &resp_sz);
    if (rc != 0) return rc;
    if (resp_sz != sizeof(resp) || !validate_buf_resp(&resp, expected_bytes)) {
        raw_unmap_handle(sess, resp.buf_handle);
        return -EPROTO;
    }

    gk_cdsp_buf_t b;
    memset(&b, 0, sizeof(b));
    b.buf_handle = resp.buf_handle;
    b.cb_reg = resp.cb_reg;
    b.iova = resp.iova;
    b.mapped_size = resp.mapped_size;
    b.dsp_addr = resp.dsp_addr;
    b.surface_id = surface_id;
    b.surface_seed = seed;
    b.is_iosurface = 1;
    b.read_only = read_only ? 1 : 0;

    pthread_mutex_lock(&sess->lock);
    const int trc = track_buf_locked(sess, &b);
    pthread_mutex_unlock(&sess->lock);
    if (trc != 0) {
        raw_unmap_handle(sess, b.buf_handle);
        return trc;
    }

    *out_buf = b;
    return 0;
}

int gk_cdsp_unmap_buf(gk_cdsp_session_t *sess, gk_cdsp_buf_t *buf) {
    if (!sess || !buf || !sess->transport.call_method) return -EINVAL;
    if (buf->buf_handle == 0u) return 0;
    if (atomic_load_explicit(&sess->session_quarantined, memory_order_acquire)) return -EBUSY;

    const uint32_t handle = buf->buf_handle;
    if (buf->needs_unmap_cpu && buf->cpu_ptr && sess->transport.unmap_dma) {
        sess->transport.unmap_dma(sess->transport.ctx, handle, buf->cpu_ptr, buf->cpu_size);
    }

    const uint64_t sc = (uint64_t)handle;
    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodUnmapBuf,
        &sc, 1u, NULL, 0u, NULL, NULL, NULL, NULL);

    pthread_mutex_lock(&sess->lock);
    gk_tracked_buf_t *t = find_tracked_locked(sess, handle);
    if (t) {
        memset(t, 0, sizeof(*t));
    }
    pthread_mutex_unlock(&sess->lock);

    memset(buf, 0, sizeof(*buf));
    return rc;
}

int gk_cdsp_init_root_pd(gk_cdsp_session_t *sess, gaokun_cdsp_session_init_resp_t *out_resp) {
    if (!sess || !sess->transport.call_method) return -EINVAL;
    if (sess->pd_initialized) return -EALREADY;

    gaokun_cdsp_session_init_req_t req;
    memset(&req, 0, sizeof(req));
    req.attrs = GAOKUN_CDSP_ATTR_ROOT_PD;
    gaokun_cdsp_session_init_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);

    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodSessionInit,
        NULL, 0u, &req, sizeof(req), NULL, NULL, &resp, &resp_sz);
    if (rc != 0) {
        if (rc == -ETIMEDOUT) {
            atomic_store_explicit(&sess->session_quarantined, 1, memory_order_release);
        }
        return rc;
    }
    if (resp_sz != sizeof(resp) || !gaokun_cdsp_valid_cb_reg(resp.cb_reg) ||
        resp.sid != gaokun_cdsp_cb_reg_sid(resp.cb_reg)) {
        atomic_store_explicit(&sess->session_quarantined, 1, memory_order_release);
        return -EPROTO;
    }
    if (resp.dsp_retval != 0) return -EIO;

    sess->pd_initialized = 1;
    sess->pd_unsigned = 0;
    sess->client_id = resp.client_id;
    sess->cb_reg = resp.cb_reg;
    sess->smmu_cb_idx = resp.smmu_cb_idx;
    sess->sid = resp.sid;
    if (out_resp) *out_resp = resp;
    return 0;
}

int gk_cdsp_init_unsigned_pd(gk_cdsp_session_t *sess, const char *shell_name,
                             gaokun_cdsp_session_init_resp_t *out_resp) {
    if (!sess || !sess->transport.call_method) return -EINVAL;
    if (sess->pd_initialized) return -EALREADY;
    if (!sess->vfs_ready) return -ENOENT;

    const char *name = (shell_name && shell_name[0]) ? shell_name : GK_CDSP_DEFAULT_SHELL;
    uint8_t *tmp = (uint8_t *)malloc(GK_FASTRPC_INIT_FILELEN_MAX);
    if (!tmp) return -ENOMEM;

    size_t shell_len = 0u;
    pthread_mutex_lock(&sess->vfs_lock);
    const int rrc = gk_apps_std_read_file_all(&sess->vfs, name, tmp,
                                              GK_FASTRPC_INIT_FILELEN_MAX, &shell_len);
    pthread_mutex_unlock(&sess->vfs_lock);
    if (rrc != 0) {
        free(tmp);
        return rrc;
    }

    uint32_t elf_flags = 0u;
    if (shell_len == 0u || !gk_cdsp_validate_hexagon_elf(tmp, shell_len, &elf_flags) ||
        elf_flags != 0x68u) {
        free(tmp);
        return -ENOEXEC;
    }

    gk_cdsp_buf_t sbuf;
    /* Map shellBuf RW (read_only=0) to match Linux fastrpc_map_attach() DMA_BIDIRECTIONAL. */
    const int arc = gk_cdsp_alloc_dma(sess, shell_len, 0 /* RW */, &sbuf);
    if (arc != 0) {
        free(tmp);
        return arc;
    }
    memcpy(sbuf.cpu_ptr, tmp, shell_len);
    free(tmp);

    gaokun_cdsp_session_init_req_t req;
    memset(&req, 0, sizeof(req));
    req.attrs = GAOKUN_CDSP_ATTR_UNSIGNED_MODULE;
    req.shell_buf_handle = sbuf.buf_handle;
    req.shell_bytes = (uint32_t)shell_len;
    req.sig_bytes = 0u;

    gaokun_cdsp_session_init_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);
    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodSessionInit,
        NULL, 0u, &req, sizeof(req), NULL, NULL, &resp, &resp_sz);
    if (rc != 0) {
        /* Honor PR #135 safety: retain shell DMA on timeout/fatal/busy in case DSP holds IOVA. */
        if (rc == -ETIMEDOUT || rc == -EIO || rc == -EBUSY) {
            atomic_store_explicit(&sess->session_quarantined, 1, memory_order_release);
            sess->shell_buf = sbuf;
            sess->has_shell_buf = 1;
        } else {
            (void)gk_cdsp_unmap_buf(sess, &sbuf);
        }
        return rc;
    }
    if (resp_sz != sizeof(resp) || !gaokun_cdsp_valid_cb_reg(resp.cb_reg) ||
        resp.sid != gaokun_cdsp_cb_reg_sid(resp.cb_reg)) {
        /* Fail-safe PR #135 quarantine: DSP PD may already be live referencing sbuf. */
        atomic_store_explicit(&sess->session_quarantined, 1, memory_order_release);
        sess->shell_buf = sbuf;
        sess->has_shell_buf = 1;
        return -EPROTO;
    }
    if (resp.dsp_retval != 0) {
        (void)gk_cdsp_unmap_buf(sess, &sbuf);
        return -EIO;
    }

    sess->shell_buf = sbuf;
    sess->has_shell_buf = 1;
    sess->pd_initialized = 1;
    sess->pd_unsigned = 1;
    sess->client_id = resp.client_id;
    sess->cb_reg = resp.cb_reg;
    sess->smmu_cb_idx = resp.smmu_cb_idx;
    sess->sid = resp.sid;
    if (out_resp) *out_resp = resp;
    return 0;
}

int gk_cdsp_listener_prepare(gk_cdsp_session_t *sess) {
    if (!sess || !sess->vfs_ready) return -EINVAL;
    if (sess->listener_prepared) return 0;

    int rc = gk_cdsp_alloc_dma(sess, GK_CDSP_LISTENER_BUF_SIZE, 0, &sess->listener_in);
    if (rc != 0) return rc;
    rc = gk_cdsp_alloc_dma(sess, GK_CDSP_LISTENER_BUF_SIZE, 0, &sess->listener_out);
    if (rc != 0) {
        (void)gk_cdsp_unmap_buf(sess, &sess->listener_in);
        return rc;
    }
    sess->listener_scratch = (uint8_t *)calloc(1u, GK_APPS_STD_MAX_READ_BYTES);
    if (!sess->listener_scratch) {
        (void)gk_cdsp_unmap_buf(sess, &sess->listener_out);
        (void)gk_cdsp_unmap_buf(sess, &sess->listener_in);
        return -ENOMEM;
    }
    sess->listener_prev_ctx = 0u;
    sess->listener_prev_res = GK_RPC_AEE_SUCCESS;
    sess->listener_prev_out_len = 0u;
    sess->listener_init2_sent = 0;
    sess->listener_prepared = 1;
    return 0;
}

int gk_cdsp_listener_pump_once(gk_cdsp_session_t *sess, uint32_t timeout_ms) {
    if (!sess || !sess->transport.call_method) return -EINVAL;
    if (!sess->listener_prepared) {
        const int prc = gk_cdsp_listener_prepare(sess);
        if (prc != 0) return prc;
    }

    gaokun_cdsp_listener_req_t req;
    memset(&req, 0, sizeof(req));
    req.prev_ctx = sess->listener_prev_ctx;
    req.prev_result = sess->listener_prev_res;
    req.out_buf_handle = sess->listener_out.buf_handle;
    req.out_buf_len = sess->listener_prev_out_len;
    req.in_buf_handle = sess->listener_in.buf_handle;
    req.in_buf_cap = sess->listener_in.mapped_size;
    req.timeout_ms = timeout_ms;
    req.flags = sess->listener_init2_sent ? 0u : GAOKUN_CDSP_LISTENER_FLAG_INIT2;

    gaokun_cdsp_listener_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);
    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodListenerNext,
        NULL, 0u, &req, sizeof(req), NULL, NULL, &resp, &resp_sz);
    if (rc != 0) return rc;
    if (resp_sz != sizeof(resp)) return -EPROTO;

    /* Mark INIT2 delivered once the kernel acknowledges ListenerNext. */
    sess->listener_init2_sent = 1;

    /* After delivering previous reply, reset reply staging before checking new call. */
    sess->listener_prev_ctx = 0u;
    sess->listener_prev_res = GK_RPC_AEE_SUCCESS;
    sess->listener_prev_out_len = 0u;

    if (resp.status == GAOKUN_CDSP_LISTENER_TIMEOUT) return -ETIMEDOUT;
    if (resp.status == GAOKUN_CDSP_LISTENER_CLOSED) return -ESHUTDOWN;
    if (resp.status != GAOKUN_CDSP_LISTENER_OK) return -EIO;
    if (resp.in_buf_len > sess->listener_in.mapped_size) return -EPROTO;

    uint32_t res = GK_RPC_AEE_EUNSUPPORTED;
    uint32_t out_len = 0u;
    pthread_mutex_lock(&sess->vfs_lock);
    gk_apps_std_dispatch(&sess->vfs,
                         resp.handle, resp.sc,
                         (const uint8_t *)sess->listener_in.cpu_ptr, resp.in_buf_len,
                         (uint8_t *)sess->listener_out.cpu_ptr, sess->listener_out.mapped_size,
                         sess->listener_scratch, GK_APPS_STD_MAX_READ_BYTES,
                         &res, &out_len);
    pthread_mutex_unlock(&sess->vfs_lock);
    sess->listener_prev_ctx = resp.ctx;
    sess->listener_prev_res = res;
    sess->listener_prev_out_len = out_len;
    return 0;
}

static void *listener_thread_fn(void *arg) {
    gk_cdsp_session_t *sess = (gk_cdsp_session_t *)arg;
    while (!atomic_load_explicit(&sess->listener_stop, memory_order_acquire)) {
        /* timeout_ms=0 waits cleanly until DSP makes a reverse call or close aborts it
         * (non-zero timeout on idle DSP triggers PR #135 kernel quarantine). */
        const int rc = gk_cdsp_listener_pump_once(sess, 0u);
        if (rc == 0 || rc == -ETIMEDOUT) continue;
        break;
    }
    flush_listener_reply(sess);
    return NULL;
}

int gk_cdsp_listener_start(gk_cdsp_session_t *sess) {
    if (!sess) return -EINVAL;
    if (sess->listener_running) return 0;
    const int prc = gk_cdsp_listener_prepare(sess);
    if (prc != 0) return prc;
    atomic_store_explicit(&sess->listener_stop, 0, memory_order_release);
    if (pthread_create(&sess->listener_thread, NULL, listener_thread_fn, sess) != 0) {
        return -errno;
    }
    sess->listener_running = 1;
    return 0;
}

void gk_cdsp_listener_stop(gk_cdsp_session_t *sess) {
    if (!sess || !sess->listener_running) return;
    atomic_store_explicit(&sess->listener_stop, 1, memory_order_release);
    if (sess->transport.call_method && sess->listener_prepared) {
        gaokun_cdsp_listener_req_t close_req;
        memset(&close_req, 0, sizeof(close_req));
        close_req.flags = GAOKUN_CDSP_LISTENER_FLAG_CLOSE;
        gaokun_cdsp_listener_resp_t close_resp;
        size_t resp_sz = sizeof(close_resp);
        (void)sess->transport.call_method(
            sess->transport.ctx, GaokunCdspMethodListenerNext,
            NULL, 0u, &close_req, sizeof(close_req), NULL, NULL, &close_resp, &resp_sz);
    }
    (void)pthread_join(sess->listener_thread, NULL);
    sess->listener_running = 0;
}

int gk_cdsp_get_vfs_diag(const gk_cdsp_session_t *sess, gk_apps_std_diag_t *out_diag) {
    if (!sess || !out_diag) return -EINVAL;
    pthread_mutex_lock((pthread_mutex_t *)&sess->vfs_lock);
    *out_diag = sess->vfs.diag;
    pthread_mutex_unlock((pthread_mutex_t *)&sess->vfs_lock);
    return 0;
}

int gk_remote_handle64_invoke(gk_cdsp_session_t *sess, uint64_t handle, uint32_t sc,
                              gk_cdsp_rpc_arg_t *args, uint32_t timeout_ms,
                              int32_t *out_dsp_rv) {
    if (out_dsp_rv) *out_dsp_rv = -1;
    if (!sess || !sess->transport.call_method) return -EINVAL;
    if (atomic_load_explicit(&sess->session_quarantined, memory_order_acquire)) return -EBUSY;
    if (handle > 0xffffffffULL) return -EINVAL;
    /* Never allow userland to forge kernel FASTRPC_INIT_HANDLE (1). */
    if ((uint32_t)handle == GK_FASTRPC_HANDLE_INIT) return -EPERM;

    const uint32_t n_args = GK_REMOTE_SCALARS_LENGTH(sc);
    if (n_args > GAOKUN_CDSP_MAX_INVOKE_ARGS) return -EINVAL;
    if (n_args > 0u && !args) return -EINVAL;

    gaokun_cdsp_invoke_req_t req;
    memset(&req, 0, sizeof(req));
    req.handle = (uint32_t)handle;
    req.sc = sc;
    req.n_args = n_args;
    req.timeout_ms = timeout_ms;

    const uint32_t n_in = GK_REMOTE_SCALARS_INBUFS(sc);
    const uint32_t n_out = GK_REMOTE_SCALARS_OUTBUFS(sc);

    pthread_mutex_lock(&sess->lock);
    for (uint32_t i = 0u; i < n_args; ++i) {
        const gk_cdsp_rpc_arg_t *a = &args[i];
        if (a->buf_handle != 0u) {
            gk_tracked_buf_t *t = find_tracked_locked(sess, a->buf_handle);
            if (!t) {
                pthread_mutex_unlock(&sess->lock);
                return -ENOENT;
            }
            if ((uint64_t)a->offset > (uint64_t)t->buf.mapped_size ||
                (uint64_t)a->nLen > (uint64_t)t->buf.mapped_size - (uint64_t)a->offset) {
                pthread_mutex_unlock(&sess->lock);
                return -ERANGE;
            }
            /* Prevent writing into a read-only DMA/IOSurface buffer via an outbuf slot. */
            if (i >= n_in && i < n_in + n_out && t->buf.read_only) {
                pthread_mutex_unlock(&sess->lock);
                return -EACCES;
            }
            req.args[i].ptr = (uint64_t)(uintptr_t)a->pv;
            req.args[i].length = (uint64_t)a->nLen;
            req.args[i].buf_handle = a->buf_handle;
            req.args[i].offset = a->offset;
        } else {
            if (a->nLen > GK_CDSP_MAX_INLINE_ARG_SZ) {
                pthread_mutex_unlock(&sess->lock);
                return -EINVAL;
            }
            if (a->nLen > 0u && !a->pv) {
                pthread_mutex_unlock(&sess->lock);
                return -EINVAL;
            }
            req.args[i].ptr = (uint64_t)(uintptr_t)a->pv;
            req.args[i].length = (uint64_t)a->nLen;
            req.args[i].buf_handle = 0u;
            req.args[i].offset = 0u;
        }
    }
    pthread_mutex_unlock(&sess->lock);

    gaokun_cdsp_invoke_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    size_t resp_sz = sizeof(resp);
    const int rc = sess->transport.call_method(
        sess->transport.ctx, GaokunCdspMethodInvoke,
        NULL, 0u, &req, sizeof(req), NULL, NULL, &resp, &resp_sz);
    if (rc != 0) {
        if (rc == -ETIMEDOUT) {
            atomic_store_explicit(&sess->session_quarantined, 1, memory_order_release);
        }
        return rc;
    }
    if (resp_sz != sizeof(resp)) return -EPROTO;
    if ((resp.flags & (GAOKUN_CDSP_INVOKE_FLAG_TIMEOUT | GAOKUN_CDSP_INVOKE_FLAG_QUARANT)) != 0u) {
        atomic_store_explicit(&sess->session_quarantined, 1, memory_order_release);
    }
    if (out_dsp_rv) *out_dsp_rv = resp.dsp_retval;
    if (resp.flags & GAOKUN_CDSP_INVOKE_FLAG_TIMEOUT) return -ETIMEDOUT;
    return (resp.dsp_retval == 0) ? 0 : -EIO;
}

int gk_remote_handle64_open(gk_cdsp_session_t *sess, const char *uri,
                            uint64_t *out_handle, char *dlerr, size_t dlerr_cap) {
    if (out_handle) *out_handle = 0ULL;
    if (dlerr && dlerr_cap > 0u) dlerr[0] = '\0';
    if (!sess || !uri || !out_handle) return -EINVAL;

    const size_t ulen = strnlen(uri, GK_FASTRPC_MAX_URI_LEN);
    if (ulen == 0u || ulen >= GK_FASTRPC_MAX_URI_LEN) return -EINVAL;
    for (size_t i = 0u; i < ulen; ++i) {
        const unsigned char ch = (unsigned char)uri[i];
        if (ch < 32u || ch >= 127u) return -EINVAL;
    }

    char dlerr_local[GK_FASTRPC_MAX_DLERR_LEN];
    memset(dlerr_local, 0, sizeof(dlerr_local));
    const uint32_t err_len = (dlerr && dlerr_cap > 0u)
                                 ? (uint32_t)((dlerr_cap < sizeof(dlerr_local)) ? dlerr_cap : sizeof(dlerr_local))
                                 : (uint32_t)sizeof(dlerr_local);

    uint8_t in_hdr[8];
    gk_rpc_wr32(in_hdr + 0u, (uint32_t)(ulen + 1u));
    gk_rpc_wr32(in_hdr + 4u, err_len);

    uint8_t out_hdr[8];
    memset(out_hdr, 0, sizeof(out_hdr));

    gk_cdsp_rpc_arg_t args[4];
    memset(args, 0, sizeof(args));
    args[0].pv = in_hdr;
    args[0].nLen = sizeof(in_hdr);
    args[1].pv = (void *)uri;
    args[1].nLen = ulen + 1u;
    args[2].pv = out_hdr;
    args[2].nLen = sizeof(out_hdr);
    args[3].pv = dlerr_local;
    args[3].nLen = err_len;

    const uint32_t sc = GK_FASTRPC_SCALARS(GK_REMOTECTL_OPEN, 2u, 2u);
    int32_t dsp_rv = 0;
    const int rc = gk_remote_handle64_invoke(sess, GK_FASTRPC_HANDLE_REMOTECTL, sc, args, 5000u, &dsp_rv);
    dlerr_local[err_len - 1u] = '\0';
    if (dlerr && dlerr_cap > 0u) {
        const size_t copy = strnlen(dlerr_local, dlerr_cap - 1u);
        memcpy(dlerr, dlerr_local, copy);
        dlerr[copy] = '\0';
    }
    if (rc != 0) return rc;

    const uint32_t h = gk_rpc_rd32(out_hdr + 0u);
    const uint32_t dl_status = gk_rpc_rd32(out_hdr + 4u);
    if (dl_status != 0u || h == 0u || h == GK_FASTRPC_HANDLE_INIT) {
        return -ENOENT;
    }
    *out_handle = (uint64_t)h;
    return 0;
}

int gk_remote_handle64_close(gk_cdsp_session_t *sess, uint64_t handle) {
    if (!sess || handle == 0ULL || handle > 0xffffffffULL ||
        (uint32_t)handle == GK_FASTRPC_HANDLE_INIT) {
        return -EINVAL;
    }

    char dlerr_local[128];
    memset(dlerr_local, 0, sizeof(dlerr_local));
    uint8_t in_hdr[8];
    gk_rpc_wr32(in_hdr + 0u, (uint32_t)handle);
    gk_rpc_wr32(in_hdr + 4u, (uint32_t)sizeof(dlerr_local));
    uint8_t out_hdr[4];
    memset(out_hdr, 0, sizeof(out_hdr));

    gk_cdsp_rpc_arg_t args[3];
    memset(args, 0, sizeof(args));
    args[0].pv = in_hdr;
    args[0].nLen = sizeof(in_hdr);
    args[1].pv = out_hdr;
    args[1].nLen = sizeof(out_hdr);
    args[2].pv = dlerr_local;
    args[2].nLen = sizeof(dlerr_local);

    const uint32_t sc = GK_FASTRPC_SCALARS(GK_REMOTECTL_CLOSE, 1u, 2u);
    int32_t dsp_rv = 0;
    return gk_remote_handle64_invoke(sess, GK_FASTRPC_HANDLE_REMOTECTL, sc, args, 5000u, &dsp_rv);
}

int gk_cdsp_skel_echo(gk_cdsp_session_t *sess, uint64_t handle,
                      const uint8_t *tx, uint32_t len, uint8_t *rx,
                      int32_t *out_dsp_rv) {
    if (!sess || !tx || !rx || len == 0u) return -EINVAL;
    gk_cdsp_rpc_arg_t args[2];
    memset(args, 0, sizeof(args));
    args[0].pv = (void *)tx;
    args[0].nLen = len;
    args[1].pv = rx;
    args[1].nLen = len;
    const uint32_t sc = GK_FASTRPC_SCALARS(GK_SKEL_METHOD_ECHO, 1u, 1u);
    return gk_remote_handle64_invoke(sess, handle, sc, args, 5000u, out_dsp_rv);
}

int gk_cdsp_skel_echo_xor(gk_cdsp_session_t *sess, uint64_t handle,
                          const uint8_t *tx, uint32_t len, uint32_t xor_mask,
                          uint8_t *rx, gk_cdsp_echo_stat_t *out_stat,
                          int32_t *out_dsp_rv) {
    if (!sess || !tx || !rx || !out_stat || len == 0u) return -EINVAL;
    memset(out_stat, 0, sizeof(*out_stat));
    uint8_t mask_le[4];
    gk_rpc_wr32(mask_le, xor_mask);
    gk_cdsp_rpc_arg_t args[4];
    memset(args, 0, sizeof(args));
    args[0].pv = (void *)tx;
    args[0].nLen = len;
    args[1].pv = mask_le;
    args[1].nLen = sizeof(mask_le);
    args[2].pv = rx;
    args[2].nLen = len;
    args[3].pv = out_stat;
    args[3].nLen = sizeof(*out_stat);
    const uint32_t sc = GK_FASTRPC_SCALARS(GK_SKEL_METHOD_ECHO, 2u, 2u);
    return gk_remote_handle64_invoke(sess, handle, sc, args, 5000u, out_dsp_rv);
}

int gk_cdsp_skel_get_caps(gk_cdsp_session_t *sess, uint64_t handle,
                          gk_cdsp_skel_caps_t *out_caps, int32_t *out_dsp_rv) {
    if (!sess || !out_caps) return -EINVAL;
    memset(out_caps, 0, sizeof(*out_caps));
    gk_cdsp_rpc_arg_t args[1];
    memset(args, 0, sizeof(args));
    args[0].pv = out_caps;
    args[0].nLen = sizeof(*out_caps);
    const uint32_t sc = GK_FASTRPC_SCALARS(GK_SKEL_METHOD_GET_CAPS, 0u, 1u);
    const int rc = gk_remote_handle64_invoke(sess, handle, sc, args, 5000u, out_dsp_rv);
    if (rc == 0 && out_caps->magic != GK_SKEL_CAPS_MAGIC) return -EPROTO;
    return rc;
}

int gk_cdsp_skel_exec_graph(gk_cdsp_session_t *sess, uint64_t handle,
                            const void *plan, size_t plan_bytes,
                            uint32_t exec_flags,
                            const gk_cdsp_rpc_arg_t *in_ext, uint32_t n_ext_in,
                            gk_cdsp_rpc_arg_t *out_ext, uint32_t n_ext_out,
                            gk_cdsp_rpc_arg_t *opt_vtcm,
                            uint32_t timeout_ms,
                            gk_cdsp_exec_resp_t *out_resp,
                            int32_t *out_dsp_rv) {
    if (!sess || !plan || plan_bytes == 0u || !out_resp) return -EINVAL;
    if ((exec_flags & ~GK_SKEL_EXEC_FLAGS_MASK) != 0u) return -EINVAL;
    if ((exec_flags & GK_SKEL_EXEC_FLAG_CALLER_VTCM) != 0u && !opt_vtcm) return -EINVAL;
    if (opt_vtcm && opt_vtcm->nLen == 0u) return -EINVAL;
    if (n_ext_in > GAOKUN_CDSP_MAX_INVOKE_ARGS || n_ext_out > GAOKUN_CDSP_MAX_INVOKE_ARGS) {
        return -EINVAL;
    }
    if ((n_ext_in > 0u && !in_ext) || (n_ext_out > 0u && !out_ext)) return -EINVAL;
    const uint32_t n_inbufs = 2u + n_ext_in;
    const uint32_t n_outbufs = 1u + n_ext_out + (opt_vtcm ? 1u : 0u);
    if (n_inbufs + n_outbufs > GAOKUN_CDSP_MAX_INVOKE_ARGS) return -EINVAL;

    gk_cdsp_exec_req_t req;
    memset(&req, 0, sizeof(req));
    req.magic = GK_SKEL_REQ_MAGIC;
    req.abi_version = GAOKUN_CDSP_ABI_VERSION;
    req.flags = exec_flags | (opt_vtcm ? GK_SKEL_EXEC_FLAG_CALLER_VTCM : 0u);
    req.n_ext_in = n_ext_in;
    req.n_ext_out = n_ext_out;
    memset(out_resp, 0, sizeof(*out_resp));

    gk_cdsp_rpc_arg_t combined[GAOKUN_CDSP_MAX_INVOKE_ARGS];
    memset(combined, 0, sizeof(combined));
    uint32_t k = 0u;
    combined[k].pv = &req;
    combined[k].nLen = sizeof(req);
    ++k;
    combined[k].pv = (void *)plan;
    combined[k].nLen = plan_bytes;
    ++k;
    for (uint32_t i = 0u; i < n_ext_in; ++i) combined[k++] = in_ext[i];
    combined[k].pv = out_resp;
    combined[k].nLen = sizeof(*out_resp);
    ++k;
    for (uint32_t j = 0u; j < n_ext_out; ++j) combined[k++] = out_ext[j];
    if (opt_vtcm) combined[k++] = *opt_vtcm;

    const uint32_t sc = GK_FASTRPC_SCALARS(GK_SKEL_METHOD_EXEC_GRAPH, n_inbufs, n_outbufs);
    const int rc = gk_remote_handle64_invoke(sess, handle, sc, combined, timeout_ms, out_dsp_rv);
    if (rc == 0 && out_resp->magic != GK_SKEL_RESP_MAGIC) return -EPROTO;
    return rc;
}
