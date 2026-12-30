/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Full-Stack Layers 1-4 End-to-End ASan+UBSan+TSan Verification Suite:
 *   CoreML model.mil + weights/weight.bin
 *     -> gaokun_aned_core (compile/load/unload/reap + H11ANEIn sel 0..6 tunnel)
 *     -> gaokun_ane_npu_bridge (IOSurfaceID[255] + symbolIndices + .gknpu cache)
 *     -> gaokun_npu_runtime (MIL compiler + SHA-256 cache + 3-pass DualProbe)
 *     -> libgaokun_cdsprpc (Unsigned PD + live apps_std listener thread +
 *                           zero-copy IOSurface import + remote_handle64_invoke)
 *     -> npu_v68_skel (real skel_handle_invoke GKGR VM + Block-32 FWHT+W8A8)
 */
#include "gaokun_ane_npu_bridge.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* =========================================================================
 * Helpers: Filesystem, Apple MILBlob v2 writer, FP16/FFN analytical ref
 * ========================================================================= */
static void make_dir(const char *path) {
    assert(mkdir(path, 0755) == 0 || errno == EEXIST);
}

static void write_file_bytes(const char *path, const void *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    size_t done = 0u;
    while (done < len) {
        ssize_t w = write(fd, (const uint8_t *)data + done, len - done);
        assert(w > 0);
        done += (size_t)w;
    }
    assert(close(fd) == 0);
}

static void make_hexagon_v68_elf(uint8_t *buf, size_t len, uint16_t e_type) {
    assert(len >= 64u);
    memset(buf, 0, len);
    buf[0] = 0x7fu; buf[1] = 'E'; buf[2] = 'L'; buf[3] = 'F';
    buf[4] = 1u; /* ELFCLASS32 */
    buf[5] = 1u; /* ELFDATA2LSB */
    buf[6] = 1u; /* EV_CURRENT */
    buf[16] = (uint8_t)(e_type & 0xffu);
    buf[17] = (uint8_t)(e_type >> 8);
    buf[18] = (uint8_t)(0xa4u & 0xffu); /* EM_HEXAGON */
    buf[19] = (uint8_t)(0xa4u >> 8);
    gk_rpc_wr32(buf + 20u, 1u);
    gk_rpc_wr32(buf + 36u, 0x68u); /* Hexagon v68 */
    buf[40] = 52u; buf[41] = 0u;
}

typedef struct {
    uint8_t *buf;
    uint32_t used;
    uint32_t cap;
    uint32_t count;
} blob_writer_t;

static void bw_init(blob_writer_t *w, uint32_t cap) {
    w->buf = (uint8_t *)calloc(1u, cap);
    assert(w->buf != NULL);
    w->cap = cap;
    w->used = 64u;
    w->count = 0u;
    uint32_t ver = 2u;
    memcpy(w->buf + 4u, &ver, 4u);
}

static uint64_t bw_append(blob_writer_t *w, uint32_t dtype, const void *data, uint64_t bytes) {
    uint32_t off = (w->used + 63u) & ~63u;
    uint64_t need = (uint64_t)off + 64ULL + bytes;
    assert(need <= (uint64_t)w->cap);
    uint32_t sentinel = GK_BLOB_METADATA_SENTINEL;
    uint64_t data_off = (uint64_t)off + 64ULL;
    memcpy(w->buf + off + 0u,  &sentinel, 4u);
    memcpy(w->buf + off + 4u,  &dtype,    4u);
    memcpy(w->buf + off + 8u,  &bytes,    8u);
    memcpy(w->buf + off + 16u, &data_off, 8u);
    if (bytes > 0u) memcpy(w->buf + data_off, data, (size_t)bytes);
    w->used = (uint32_t)need;
    w->count++;
    memcpy(w->buf + 0u, &w->count, 4u);
    return (uint64_t)off;
}

static float ref_gelu(float x) {
    const float k = 0.7978845608f;
    return 0.5f * x * (1.0f + tanhf(k * (x + 0.044715f * x * x * x)));
}

static double cosine_sim_f32(const float *a, const float *b, uint32_t n) {
    double dot = 0.0, na = 0.0, nb = 0.0;
    for (uint32_t i = 0u; i < n; ++i) {
        dot += (double)a[i] * (double)b[i];
        na += (double)a[i] * (double)a[i];
        nb += (double)b[i] * (double)b[i];
    }
    return (na > 0.0 && nb > 0.0) ? (dot / (sqrt(na) * sqrt(nb))) : 0.0;
}

static uint32_t read_disk_cache_probe_state(const gaokun_aned_core_t *core, const char *cache_id) {
    char cpath[GAOKUN_ANED_MAX_PATH];
    assert(gaokun_aned_cache_file_path(core, cache_id, cpath, sizeof(cpath)));
    FILE *f = fopen(cpath, "rb");
    assert(f != NULL);
    gaokun_aned_cache_hdr_t outer;
    gk_npu_cache_hdr_t rt_hdr;
    assert(fread(&outer, 1u, sizeof(outer), f) == sizeof(outer));
    assert(outer.magic == GAOKUN_ANED_CACHE_MAGIC);
    assert(fread(&rt_hdr, 1u, sizeof(rt_hdr), f) == sizeof(rt_hdr));
    assert(rt_hdr.magic == GK_NPU_CACHE_MAGIC);
    assert(fclose(f) == 0);
    return rt_hdr.probe_state;
}

/* =========================================================================
 * Synthetic Thread-Safe IOSurface Registry + Real Zero-Copy CDSP Import
 * ========================================================================= */
#define MAX_TEST_SURFACES 32u

typedef struct {
    int       used;
    uint32_t  surface_id;
    uint32_t  seed;
    size_t    byte_size;
    uint8_t  *mem;
    int       active_locks;
} test_surface_t;

typedef struct {
    pthread_mutex_t    mu;
    gk_cdsp_session_t *cdsp_sess;
    int                use_zero_copy_import;
    int                total_acquires;
    int                total_releases;
    int                active_locks;
    test_surface_t     slots[MAX_TEST_SURFACES];
} test_surface_registry_t;

static void surf_reg_init(test_surface_registry_t *reg, gk_cdsp_session_t *sess, int zc) {
    memset(reg, 0, sizeof(*reg));
    assert(pthread_mutex_init(&reg->mu, NULL) == 0);
    reg->cdsp_sess = sess;
    reg->use_zero_copy_import = zc;
}

static void surf_reg_destroy(test_surface_registry_t *reg) {
    pthread_mutex_lock(&reg->mu);
    assert(reg->active_locks == 0);
    for (uint32_t i = 0u; i < MAX_TEST_SURFACES; ++i) {
        if (reg->slots[i].used) {
            assert(reg->slots[i].active_locks == 0);
            free(reg->slots[i].mem);
            reg->slots[i].mem = NULL;
            reg->slots[i].used = 0;
        }
    }
    pthread_mutex_unlock(&reg->mu);
    pthread_mutex_destroy(&reg->mu);
}

static uint8_t *surf_reg_create(test_surface_registry_t *reg, uint32_t sid, size_t bytes) {
    pthread_mutex_lock(&reg->mu);
    test_surface_t *s = NULL;
    for (uint32_t i = 0u; i < MAX_TEST_SURFACES; ++i) {
        if (!reg->slots[i].used) { s = &reg->slots[i]; break; }
    }
    assert(s != NULL);
    void *ptr = NULL;
    size_t alloc_sz = (bytes + 63u) & ~(size_t)63u;
    if (alloc_sz < 64u) alloc_sz = 64u;
    assert(posix_memalign(&ptr, 64u, alloc_sz) == 0 && ptr != NULL);
    memset(ptr, 0, alloc_sz);
    s->used = 1;
    s->surface_id = sid;
    s->seed = 1u;
    s->byte_size = alloc_sz;
    s->mem = (uint8_t *)ptr;
    s->active_locks = 0;
    pthread_mutex_unlock(&reg->mu);
    return (uint8_t *)ptr;
}

static uint8_t *surf_reg_lookup_ptr(test_surface_registry_t *reg, uint32_t sid, size_t *out_sz) {
    pthread_mutex_lock(&reg->mu);
    uint8_t *ptr = NULL;
    size_t sz = 0u;
    for (uint32_t i = 0u; i < MAX_TEST_SURFACES; ++i) {
        if (reg->slots[i].used && reg->slots[i].surface_id == sid) {
            ptr = reg->slots[i].mem;
            sz = reg->slots[i].byte_size;
            break;
        }
    }
    pthread_mutex_unlock(&reg->mu);
    if (out_sz) *out_sz = sz;
    return ptr;
}

typedef struct {
    gk_cdsp_buf_t cdsp_buf;
    int           has_cdsp_buf;
} test_surf_token_t;

static int test_acquire_surface(void *vctx,
                                uint32_t surface_id,
                                size_t min_bytes,
                                int read_only,
                                gaokun_ane_surface_map_t *out_map) {
    test_surface_registry_t *reg = (test_surface_registry_t *)vctx;
    pthread_mutex_lock(&reg->mu);
    test_surface_t *s = NULL;
    for (uint32_t i = 0u; i < MAX_TEST_SURFACES; ++i) {
        if (reg->slots[i].used && reg->slots[i].surface_id == surface_id) {
            s = &reg->slots[i];
            break;
        }
    }
    if (!s || s->byte_size < min_bytes) {
        pthread_mutex_unlock(&reg->mu);
        return 0;
    }
    s->active_locks++;
    reg->active_locks++;
    reg->total_acquires++;
    void *cpu_ptr = s->mem;
    size_t byte_size = s->byte_size;
    uint32_t seed = s->seed;
    int do_zc = reg->use_zero_copy_import && reg->cdsp_sess != NULL;
    pthread_mutex_unlock(&reg->mu);

    memset(out_map, 0, sizeof(*out_map));
    out_map->surface_id = surface_id;
    out_map->seed = seed;
    out_map->cpu_ptr = cpu_ptr;
    out_map->byte_size = byte_size;
    out_map->read_only = read_only;

    if (do_zc) {
        test_surf_token_t *tok = (test_surf_token_t *)calloc(1u, sizeof(*tok));
        assert(tok != NULL);
        if (gk_cdsp_import_iosurface(reg->cdsp_sess, surface_id, seed,
                                     (uint64_t)byte_size, read_only, &tok->cdsp_buf) == 0) {
            tok->has_cdsp_buf = 1;
            out_map->cdsp_buf_handle = tok->cdsp_buf.buf_handle;
            out_map->cdsp_offset = 0u;
            out_map->opaque = tok;
        } else {
            /* e.g. session quarantined after timeout: fall back cleanly to inline pointer */
            free(tok);
        }
    }
    return 1;
}

static void test_release_surface(void *vctx, gaokun_ane_surface_map_t *map) {
    test_surface_registry_t *reg = (test_surface_registry_t *)vctx;
    if (map->opaque) {
        test_surf_token_t *tok = (test_surf_token_t *)map->opaque;
        if (tok->has_cdsp_buf && reg->cdsp_sess) {
            (void)gk_cdsp_unmap_buf(reg->cdsp_sess, &tok->cdsp_buf);
        }
        free(tok);
        map->opaque = NULL;
    }
    pthread_mutex_lock(&reg->mu);
    for (uint32_t i = 0u; i < MAX_TEST_SURFACES; ++i) {
        if (reg->slots[i].used && reg->slots[i].surface_id == map->surface_id) {
            assert(reg->slots[i].active_locks > 0);
            reg->slots[i].active_locks--;
            break;
        }
    }
    assert(reg->active_locks > 0);
    reg->active_locks--;
    reg->total_releases++;
    pthread_mutex_unlock(&reg->mu);
}

/* =========================================================================
 * Real-Skel Mock Kernel Transport for libgaokun_cdsprpc
 *   - Runs live background apps_std reverse-RPC (fopen + fread + fclose)
 *   - Maps real IOSurfaces via test_surface_registry_t for zero-copy handles
 *   - Enforces RO protection & forwards EXEC_GRAPH / GET_CAPS to REAL
 *     skel_handle_invoke() in npu_v68_skel.c!
 * ========================================================================= */
#define MOCK_SKEL_HANDLE 0x474B6801u

typedef struct {
    int       used;
    uint32_t  handle;
    uint32_t  cb_reg;
    uint32_t  iova;
    uint32_t  size;
    int       read_only;
    int       is_iosurface;
    uint32_t  surface_id;
    uint8_t  *mem; /* owned iff !is_iosurface */
} mock_cdsp_buf_t;

typedef struct {
    pthread_mutex_t          mu;
    pthread_cond_t           cv;
    test_surface_registry_t *surf_reg;
    uint32_t                 next_handle;
    uint32_t                 next_iova;
    uint32_t                 cb_reg;
    int                      session_open;
    int                      listener_closed;
    int                      listener_stage;
    uint32_t                 apps_std_fd;
    uint32_t                 apps_std_requests_done;
    uint64_t                 apps_mem_vaddr;
    uint32_t                 apps_mem_maps;
    uint32_t                 apps_mem_unmaps;
    uint32_t                 skel_invokes;
    uint32_t                 zero_copy_arg_count;
    uint32_t                 max_inline_bytes_seen;
    int                      inject_timeout_next;
    int                      quarantined;
    int                      unmaps_after_quarantine;
    mock_cdsp_buf_t          bufs[128];
} mock_kernel_cdsp_t;

static void mk_init(mock_kernel_cdsp_t *mk, test_surface_registry_t *reg) {
    memset(mk, 0, sizeof(*mk));
    assert(pthread_mutex_init(&mk->mu, NULL) == 0);
    assert(pthread_cond_init(&mk->cv, NULL) == 0);
    mk->surf_reg = reg;
    mk->next_iova = GAOKUN_CDSP_IOVA_MIN;
    mk->cb_reg = 5u; /* Valid SC8280XP CDSP0 CB (SID 0x3185) */
}

static void mk_destroy(mock_kernel_cdsp_t *mk) {
    pthread_mutex_lock(&mk->mu);
    for (size_t i = 0u; i < 128u; ++i) {
        if (mk->bufs[i].used && !mk->bufs[i].is_iosurface) {
            free(mk->bufs[i].mem);
            mk->bufs[i].mem = NULL;
        }
        mk->bufs[i].used = 0;
    }
    pthread_mutex_unlock(&mk->mu);
    pthread_cond_destroy(&mk->cv);
    pthread_mutex_destroy(&mk->mu);
}

static mock_cdsp_buf_t *mk_find(mock_kernel_cdsp_t *mk, uint32_t h) {
    for (size_t i = 0u; i < 128u; ++i) {
        if (mk->bufs[i].used && mk->bufs[i].handle == h) return &mk->bufs[i];
    }
    return NULL;
}

static uint32_t pack_rev_inbufs(const gk_rev_iobuf_t *in, uint32_t n_in,
                                const uint32_t *out_req, uint32_t n_out,
                                uint8_t *dst, uint32_t cap) {
    uint32_t pos = gk_fastrpc_encode_outbufs(in, n_in, dst, cap);
    assert(pos > 0u || n_in == 0u);
    for (uint32_t j = 0u; j < n_out; ++j) {
        assert(pos + 4u <= cap);
        gk_rpc_wr32(dst + pos, out_req[j]);
        pos += 4u;
    }
    return pos;
}

static int mk_call_method(void *vctx, uint32_t sel,
                          const uint64_t *sin, uint32_t sin_cnt,
                          const void *st_in, size_t st_in_sz,
                          uint64_t *sout, uint32_t *sout_cnt,
                          void *st_out, size_t *st_out_sz) {
    (void)sout; (void)sout_cnt;
    mock_kernel_cdsp_t *mk = (mock_kernel_cdsp_t *)vctx;
    pthread_mutex_lock(&mk->mu);
    int ret = -ENOSYS;

    if (sel == GaokunCdspMethodGetInfo) {
        gaokun_cdsp_info_t info;
        memset(&info, 0, sizeof(info));
        info.abi_version = GAOKUN_CDSP_ABI_VERSION;
        info.stage = 4u;
        info.smp2p_ready = 1u;
        info.glink_up = 1u;
        info.cb_reg = mk->cb_reg;
        info.smmu_cb_idx = 105u;
        info.sid = gaokun_cdsp_cb_reg_sid(mk->cb_reg);
        info.pd_unsigned = mk->session_open ? 1u : 0u;
        memcpy(st_out, &info, sizeof(info));
        *st_out_sz = sizeof(info);
        ret = 0;
    } else if (sel == GaokunCdspMethodAllocDma || sel == GaokunCdspMethodImportIOSurface) {
        uint64_t req_sz = 0u;
        int ro = 0;
        int is_surf = (sel == GaokunCdspMethodImportIOSurface);
        uint32_t sid = 0u;
        if (!is_surf) {
            assert(st_in_sz == sizeof(gaokun_cdsp_alloc_dma_req_t));
            const gaokun_cdsp_alloc_dma_req_t *r = (const gaokun_cdsp_alloc_dma_req_t *)st_in;
            req_sz = r->size;
            ro = (r->flags & GAOKUN_CDSP_BUF_FLAG_RO) != 0u;
        } else {
            assert(st_in_sz == sizeof(gaokun_cdsp_import_iosurface_req_t));
            const gaokun_cdsp_import_iosurface_req_t *r = (const gaokun_cdsp_import_iosurface_req_t *)st_in;
            sid = r->surface_id;
            req_sz = (r->expected_bytes + GAOKUN_CDSP_PAGE_ALIGN - 1u) & ~(uint64_t)(GAOKUN_CDSP_PAGE_ALIGN - 1u);
            ro = (r->flags & GAOKUN_CDSP_BUF_FLAG_RO) != 0u;
        }
        mock_cdsp_buf_t *slot = NULL;
        for (size_t i = 0u; i < 128u; ++i) {
            if (!mk->bufs[i].used) { slot = &mk->bufs[i]; break; }
        }
        assert(slot != NULL);
        slot->used = 1;
        slot->handle = ++mk->next_handle;
        slot->cb_reg = mk->cb_reg;
        slot->iova = mk->next_iova;
        mk->next_iova += (uint32_t)req_sz;
        slot->size = (uint32_t)req_sz;
        slot->read_only = ro;
        slot->is_iosurface = is_surf;
        slot->surface_id = sid;
        if (is_surf) {
            size_t ssz = 0u;
            slot->mem = surf_reg_lookup_ptr(mk->surf_reg, sid, &ssz);
            assert(slot->mem != NULL);
        } else {
            slot->mem = (uint8_t *)calloc(1u, (size_t)req_sz);
            assert(slot->mem != NULL);
        }
        gaokun_cdsp_buf_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        resp.buf_handle = slot->handle;
        resp.cb_reg = slot->cb_reg;
        resp.iova = slot->iova;
        resp.mapped_size = slot->size;
        resp.dsp_addr = gaokun_cdsp_encode_dma_addr(slot->cb_reg, slot->iova);
        resp.user_va = is_surf ? 0ULL : (uint64_t)(uintptr_t)slot->mem;
        memcpy(st_out, &resp, sizeof(resp));
        *st_out_sz = sizeof(resp);
        ret = 0;
    } else if (sel == GaokunCdspMethodUnmapBuf) {
        assert(sin_cnt == 1u && sin != NULL);
        if (mk->quarantined) mk->unmaps_after_quarantine++;
        mock_cdsp_buf_t *b = mk_find(mk, (uint32_t)sin[0]);
        if (!b) {
            ret = -ENOENT;
        } else {
            if (!b->is_iosurface) free(b->mem);
            memset(b, 0, sizeof(*b));
            ret = 0;
        }
    } else if (sel == GaokunCdspMethodSessionInit) {
        assert(st_in_sz == sizeof(gaokun_cdsp_session_init_req_t));
        const gaokun_cdsp_session_init_req_t *r = (const gaokun_cdsp_session_init_req_t *)st_in;
        if (r->attrs & GAOKUN_CDSP_ATTR_UNSIGNED_MODULE) {
            mock_cdsp_buf_t *sb = mk_find(mk, r->shell_buf_handle);
            assert(sb != NULL && sb->read_only == 0 && r->shell_bytes >= 64u && sb->mem[0] == 0x7fu);
        }
        mk->session_open = 1;
        gaokun_cdsp_session_init_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        resp.client_id = 1u;
        resp.cb_reg = mk->cb_reg;
        resp.smmu_cb_idx = 105u;
        resp.sid = gaokun_cdsp_cb_reg_sid(mk->cb_reg);
        resp.dsp_retval = 0;
        resp.flags = GAOKUN_CDSP_SESSION_FLAG_UNSIGNED | GAOKUN_CDSP_SESSION_FLAG_COHERENT;
        memcpy(st_out, &resp, sizeof(resp));
        *st_out_sz = sizeof(resp);
        ret = 0;
    } else if (sel == GaokunCdspMethodReqMmap) {
        assert(st_in_sz == sizeof(gaokun_cdsp_req_mmap_req_t));
        const gaokun_cdsp_req_mmap_req_t *r = (const gaokun_cdsp_req_mmap_req_t *)st_in;
        assert(r->flags == GAOKUN_CDSP_MMAP_ADD_PAGES && r->reserved == 0u && r->vaddrin == 0ULL);
        assert(r->size >= 1ULL && r->size <= GAOKUN_CDSP_REQ_MMAP_MAX_BYTES);
        gaokun_cdsp_req_mmap_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        resp.vaddrout = 0x70001000ULL + (uint64_t)mk->apps_mem_maps * 0x10000ULL;
        resp.mapped_size = (r->size + GAOKUN_CDSP_PAGE_ALIGN - 1ULL) &
                           ~(uint64_t)(GAOKUN_CDSP_PAGE_ALIGN - 1ULL);
        resp.dsp_retval = 0;
        mk->apps_mem_vaddr = resp.vaddrout;
        mk->apps_mem_maps++;
        memcpy(st_out, &resp, sizeof(resp));
        *st_out_sz = sizeof(resp);
        ret = 0;
    } else if (sel == GaokunCdspMethodReqMunmap) {
        assert(st_in_sz == sizeof(gaokun_cdsp_req_munmap_req_t));
        const gaokun_cdsp_req_munmap_req_t *r = (const gaokun_cdsp_req_munmap_req_t *)st_in;
        assert(r->vaddrout == mk->apps_mem_vaddr && r->reserved == 0ULL);
        gaokun_cdsp_req_munmap_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        resp.dsp_retval = 0;
        mk->apps_mem_unmaps++;
        memcpy(st_out, &resp, sizeof(resp));
        *st_out_sz = sizeof(resp);
        ret = 0;
    } else if (sel == GaokunCdspMethodSessionClose) {
        mk->session_open = 0;
        mk->listener_closed = 1;
        pthread_cond_broadcast(&mk->cv);
        ret = 0;
    } else if (sel == GaokunCdspMethodListenerNext) {
        assert(st_in_sz == sizeof(gaokun_cdsp_listener_req_t));
        const gaokun_cdsp_listener_req_t *r = (const gaokun_cdsp_listener_req_t *)st_in;
        mock_cdsp_buf_t *in_b = mk_find(mk, r->in_buf_handle);
        mock_cdsp_buf_t *out_b = mk_find(mk, r->out_buf_handle);
        gaokun_cdsp_listener_resp_t resp;
        memset(&resp, 0, sizeof(resp));

        if (r->flags & GAOKUN_CDSP_LISTENER_FLAG_CLOSE) {
            mk->listener_closed = 1;
            pthread_cond_broadcast(&mk->cv);
            resp.status = GAOKUN_CDSP_LISTENER_CLOSED;
        } else if (mk->listener_closed) {
            resp.status = GAOKUN_CDSP_LISTENER_CLOSED;
        } else if (mk->listener_stage == 0) {
            /* Stage 0: DSP requests localctl open("apps_std") */
            assert(in_b != NULL);
            uint8_t hdr[8];
            gk_rpc_wr32(hdr + 0u, 9u);
            gk_rpc_wr32(hdr + 4u, 64u);
            const gk_rev_iobuf_t ib[2] = {{hdr, 8u}, {(const uint8_t *)"apps_std", 9u}};
            const uint32_t oreq[2] = {8u, 64u};
            resp.status = GAOKUN_CDSP_LISTENER_OK;
            resp.ctx = 101u;
            resp.handle = 0u;
            resp.sc = GK_FASTRPC_SCALARS(0u, 2u, 2u);
            resp.in_buf_len = pack_rev_inbufs(ib, 2u, oreq, 2u, in_b->mem, in_b->size);
            mk->listener_stage = 1;
        } else if (mk->listener_stage == 1) {
            /* Stage 1: Verify apps_std open succeeded, then fopen("libgaokun_htp_v68_skel.so", "rb") */
            assert(r->prev_ctx == 101u && r->prev_result == GK_RPC_AEE_SUCCESS);
            assert(out_b != NULL && r->out_buf_len > 0u);
            mk->apps_std_requests_done++;
            uint8_t hdr[8] = {0};
            const char *so_name = "libgaokun_htp_v68_skel.so";
            const gk_rev_iobuf_t ib[3] = {
                {hdr, 8u},
                {(const uint8_t *)so_name, (uint32_t)(strlen(so_name) + 1u)},
                {(const uint8_t *)"rb", 3u},
            };
            resp.status = GAOKUN_CDSP_LISTENER_OK;
            resp.ctx = 102u;
            resp.handle = 1u;
            resp.sc = GK_FASTRPC_SCALARS(0u, 3u, 1u);
            resp.in_buf_len = gk_fastrpc_encode_outbufs(ib, 3u, in_b->mem, in_b->size);
            mk->listener_stage = 2;
        } else if (mk->listener_stage == 2) {
            /* Stage 2: Verify fopen returned a valid fd, then fclose(fd) */
            assert(r->prev_ctx == 102u && r->prev_result == GK_RPC_AEE_SUCCESS);
            gk_rev_decoded_call_t dec;
            assert(gk_fastrpc_decode_inbufs(out_b->mem, r->out_buf_len, 1u, 0u, &dec));
            mk->apps_std_fd = gk_rpc_rd32(dec.in[0].p);
            assert(mk->apps_std_fd >= 1u);
            mk->apps_std_requests_done++;
            uint8_t fd4[4];
            gk_rpc_wr32(fd4, mk->apps_std_fd);
            const gk_rev_iobuf_t ib[1] = {{fd4, 4u}};
            resp.status = GAOKUN_CDSP_LISTENER_OK;
            resp.ctx = 103u;
            resp.handle = 1u;
            resp.sc = GK_FASTRPC_SCALARS(3u, 1u, 0u);
            resp.in_buf_len = gk_fastrpc_encode_outbufs(ib, 1u, in_b->mem, in_b->size);
            mk->listener_stage = 3;
        } else if (mk->listener_stage == 3) {
            /* Stage 3: Verify fclose, then localctl_open("apps_mem") (exact Batch 64 dlw flow!) */
            assert(r->prev_ctx == 103u && r->prev_result == GK_RPC_AEE_SUCCESS);
            mk->apps_std_requests_done++;
            uint8_t hdr[8];
            gk_rpc_wr32(hdr + 0u, 9u);
            gk_rpc_wr32(hdr + 4u, 64u);
            const gk_rev_iobuf_t ib[2] = {{hdr, 8u}, {(const uint8_t *)"apps_mem", 9u}};
            const uint32_t oreq[2] = {8u, 64u};
            resp.status = GAOKUN_CDSP_LISTENER_OK;
            resp.ctx = 104u;
            resp.handle = 0u;
            resp.sc = GK_FASTRPC_SCALARS(0u, 2u, 2u);
            resp.in_buf_len = pack_rev_inbufs(ib, 2u, oreq, 2u, in_b->mem, in_b->size);
            mk->listener_stage = 4;
        } else if (mk->listener_stage == 4) {
            /* Stage 4: Verify apps_mem handle==2, then request_map64 (exact sc=0x02010100!) */
            assert(r->prev_ctx == 104u && r->prev_result == GK_RPC_AEE_SUCCESS);
            gk_rev_decoded_call_t dec;
            assert(gk_fastrpc_decode_inbufs(out_b->mem, r->out_buf_len, 2u, 0u, &dec));
            assert(gk_rpc_rd32(dec.in[0].p + 0u) == 2u);
            mk->apps_std_requests_done++;
            uint8_t m64_in[32];
            memset(m64_in, 0, sizeof(m64_in));
            gk_rpc_wr32(m64_in + 4u, 0xa0000000u);
            gk_rpc_wr32(m64_in + 8u, GAOKUN_CDSP_MMAP_ADD_PAGES);
            gk_rpc_wr64(m64_in + 24u, 0x1000ULL);
            const gk_rev_iobuf_t ib[1] = {{m64_in, sizeof(m64_in)}};
            const uint32_t oreq[1] = {16u};
            resp.status = GAOKUN_CDSP_LISTENER_OK;
            resp.ctx = 105u;
            resp.handle = 2u;
            resp.sc = 0x02010100u;
            resp.in_buf_len = pack_rev_inbufs(ib, 1u, oreq, 1u, in_b->mem, in_b->size);
            mk->listener_stage = 5;
        } else if (mk->listener_stage == 5) {
            /* Stage 5: Verify request_map64 returned vadsp, then request_unmap64 (sc=0x03010000) */
            assert(r->prev_ctx == 105u && r->prev_result == GK_RPC_AEE_SUCCESS);
            gk_rev_decoded_call_t dec;
            assert(gk_fastrpc_decode_inbufs(out_b->mem, r->out_buf_len, 1u, 0u, &dec));
            assert(dec.in[0].s == 16u && gk_rpc_rd64(dec.in[0].p + 0u) == 0ULL);
            const uint64_t vadsp = gk_rpc_rd64(dec.in[0].p + 8u);
            assert(vadsp == mk->apps_mem_vaddr && vadsp != 0ULL);
            mk->apps_std_requests_done++;
            uint8_t u64_in[16];
            gk_rpc_wr64(u64_in + 0u, vadsp);
            gk_rpc_wr64(u64_in + 8u, 0x1000ULL);
            const gk_rev_iobuf_t ib[1] = {{u64_in, sizeof(u64_in)}};
            resp.status = GAOKUN_CDSP_LISTENER_OK;
            resp.ctx = 106u;
            resp.handle = 2u;
            resp.sc = 0x03010000u;
            resp.in_buf_len = gk_fastrpc_encode_outbufs(ib, 1u, in_b->mem, in_b->size);
            mk->listener_stage = 6;
        } else {
            if (mk->listener_stage == 6) {
                assert(r->prev_ctx == 106u && r->prev_result == GK_RPC_AEE_SUCCESS);
                mk->apps_std_requests_done++;
                mk->listener_stage = 7;
                pthread_cond_broadcast(&mk->cv);
            }
            while (!mk->listener_closed) {
                pthread_cond_wait(&mk->cv, &mk->mu);
            }
            resp.status = GAOKUN_CDSP_LISTENER_CLOSED;
        }
        memcpy(st_out, &resp, sizeof(resp));
        *st_out_sz = sizeof(resp);
        ret = 0;
    } else if (sel == GaokunCdspMethodInvoke) {
        assert(st_in_sz == sizeof(gaokun_cdsp_invoke_req_t));
        const gaokun_cdsp_invoke_req_t *r = (const gaokun_cdsp_invoke_req_t *)st_in;
        gaokun_cdsp_invoke_resp_t resp;
        memset(&resp, 0, sizeof(resp));

        if (r->handle == GK_FASTRPC_HANDLE_REMOTECTL) {
            const uint32_t method = GK_REMOTE_SCALARS_METHOD(r->sc);
            if (method == GK_REMOTECTL_OPEN) {
                const char *uri = (const char *)(uintptr_t)r->args[1].ptr;
                assert(uri != NULL && strstr(uri, "libgaokun_htp_v68_skel.so") != NULL);
                uint8_t *out_hdr = (uint8_t *)(uintptr_t)r->args[2].ptr;
                gk_rpc_wr32(out_hdr + 0u, MOCK_SKEL_HANDLE);
                gk_rpc_wr32(out_hdr + 4u, 0u);
                resp.dsp_retval = 0;
            } else if (method == GK_REMOTECTL_CLOSE) {
                resp.dsp_retval = 0;
            } else {
                resp.dsp_retval = GK_AEE_EUNSUPPORTED;
            }
            memcpy(st_out, &resp, sizeof(resp));
            *st_out_sz = sizeof(resp);
            ret = 0;
        } else if (r->handle == MOCK_SKEL_HANDLE) {
            if (mk->inject_timeout_next) {
                mk->inject_timeout_next = 0;
                mk->quarantined = 1;
                resp.dsp_retval = -1;
                resp.flags = GAOKUN_CDSP_INVOKE_FLAG_TIMEOUT | GAOKUN_CDSP_INVOKE_FLAG_QUARANT;
                memcpy(st_out, &resp, sizeof(resp));
                *st_out_sz = sizeof(resp);
                ret = 0;
            } else {
                const uint32_t n_in = GK_REMOTE_SCALARS_INBUFS(r->sc);
                const uint32_t n_out = GK_REMOTE_SCALARS_OUTBUFS(r->sc);
                assert(r->n_args == n_in + n_out && r->n_args <= GAOKUN_CDSP_MAX_INVOKE_ARGS);
                /* Enforce exact real GaokunCdsp.cpp kFrpcFwdBytes = 61440 B inline cap! */
                enum { kFrpcFwdBytes = 61440u };
                uint64_t inline_in = 0ULL;
                uint64_t inline_total_aligned = 256ULL; /* conservative FastRPC hdr + remote_arg table */
                for (uint32_t i = 0u; i < r->n_args; ++i) {
                    if (r->args[i].buf_handle == 0u && r->args[i].length > 0ULL) {
                        uint64_t aligned = (r->args[i].length + 63ULL) & ~63ULL;
                        if (i < n_in) inline_in += r->args[i].length;
                        inline_total_aligned += aligned;
                    }
                }
                if (inline_in > (uint64_t)kFrpcFwdBytes) {
                    ret = -E2BIG;
                } else if (inline_total_aligned > (uint64_t)kFrpcFwdBytes) {
                    ret = -EINVAL;
                } else {
                    if ((uint32_t)inline_total_aligned > mk->max_inline_bytes_seen) {
                        mk->max_inline_bytes_seen = (uint32_t)inline_total_aligned;
                    }
                    gk_remote_arg_t pra[GAOKUN_CDSP_MAX_INVOKE_ARGS];
                    memset(pra, 0, sizeof(pra));
                    for (uint32_t i = 0u; i < r->n_args; ++i) {
                        if (r->args[i].buf_handle != 0u) {
                            mock_cdsp_buf_t *b = mk_find(mk, r->args[i].buf_handle);
                            assert(b != NULL);
                            assert(r->args[i].offset + r->args[i].length <= (uint64_t)b->size);
                            if (i >= n_in) assert(!b->read_only);
                            pra[i].buf.pv = b->mem + r->args[i].offset;
                            pra[i].buf.nLen = (size_t)r->args[i].length;
                            mk->zero_copy_arg_count++;
                        } else {
                            pra[i].buf.pv = (void *)(uintptr_t)r->args[i].ptr;
                            pra[i].buf.nLen = (size_t)r->args[i].length;
                        }
                    }
                    mk->skel_invokes++;
                    /* Unlock during actual DSP execution so background listener runs freely under TSan! */
                    pthread_mutex_unlock(&mk->mu);
                    int32_t skel_rv = skel_handle_invoke(r->sc, pra);
                    pthread_mutex_lock(&mk->mu);
                    resp.dsp_retval = skel_rv;
                    memcpy(st_out, &resp, sizeof(resp));
                    *st_out_sz = sizeof(resp);
                    ret = 0;
                }
            }
        } else {
            ret = -ENOENT;
        }
    }

    pthread_mutex_unlock(&mk->mu);
    return ret;
}

static int mk_map_dma(void *vctx, uint32_t buf_handle, uint64_t kernel_user_va,
                      size_t size, void **out_ptr) {
    (void)vctx; (void)buf_handle; (void)size;
    assert(kernel_user_va != 0ULL);
    *out_ptr = (void *)(uintptr_t)kernel_user_va;
    return 0;
}

static void mk_unmap_dma(void *vctx, uint32_t buf_handle, void *ptr, size_t size) {
    (void)vctx; (void)buf_handle; (void)ptr; (void)size;
}

/* =========================================================================
 * Helper: Build & Dispatch Real 3152 B Async sel-2 ANE_ProgramSendRequest
 * ========================================================================= */
static void dispatch_async_send(gaokun_aned_core_t *core,
                                uint32_t client_pid,
                                uint64_t prog_handle,
                                uint64_t trans_handle,
                                uint32_t qos,
                                uint32_t n_in,
                                const uint32_t *in_sids,
                                const uint32_t *in_syms,
                                uint32_t n_out,
                                const uint32_t *out_sids,
                                const uint32_t *out_syms,
                                uint64_t now_ns,
                                gaokun_ane_uc_tunnel_resp_t *resp_out) {
    ANEProgramRequestArgs args;
    memset(&args, 0, sizeof(args));
    args.programHandle = prog_handle;
    args.transactionHandle = trans_handle;
    args.requestType = 1u;
    args.qos = qos;
    args.procedureIndex = 0u;
    args.numInputs = n_in;
    args.numOutputs = n_out;
    for (uint32_t i = 0u; i < n_in; ++i) {
        args.surfaceIDs[i] = in_sids[i];
        args.symbolIndices[i] = in_syms ? in_syms[i] : i;
    }
    for (uint32_t j = 0u; j < n_out; ++j) {
        args.surfaceIDs[n_in + j] = out_sids[j];
        args.symbolIndices[n_in + j] = out_syms ? out_syms[j] : j;
    }

    gaokun_ane_uc_tunnel_req_t treq;
    memset(&treq, 0, sizeof(treq));
    treq.req_id = trans_handle;
    treq.client_pid = client_pid;
    treq.selector = GAOKUN_ANE_SEL_PROGRAM_CREATE_OR_SEND;
    treq.is_async = 1u;
    treq.struct_in_sz = GAOKUN_ANE_UC_REQ_FULL_BYTES; /* exact 3152 B */
    treq.struct_out_cap = GAOKUN_ANE_UC_CALLBACK_BYTES;
    memcpy(treq.struct_in, &args, sizeof(args));

    gaokun_aned_handle_tunnel_req(core, &treq, now_ns, resp_out);
}

/* =========================================================================
 * Multi-Threaded TSan Worker exercising concurrent tunnel + telemetry queries
 * ========================================================================= */
typedef struct {
    pthread_mutex_t          *core_queue_mu;
    gaokun_aned_core_t       *core;
    gaokun_ane_npu_bridge_t  *bridge;
    uint32_t                  client_pid;
    uint64_t                  prog_handle;
    uint32_t                  in_sid;
    uint32_t                  out_sid;
    const float              *expected_out;
    uint32_t                  out_len;
    uint64_t                  trans_base;
    int                       iters;
} tsan_worker_arg_t;

static void *tsan_eval_worker(void *varg) {
    tsan_worker_arg_t *a = (tsan_worker_arg_t *)varg;
    for (int k = 0; k < a->iters; ++k) {
        gaokun_ane_uc_tunnel_resp_t resp;
        uint32_t ins[1] = { a->in_sid };
        uint32_t outs[1] = { a->out_sid };
        uint64_t th = a->trans_base + (uint64_t)k;

        pthread_mutex_lock(a->core_queue_mu);
        dispatch_async_send(a->core, a->client_pid, a->prog_handle, th, 0x21u,
                            1u, ins, NULL, 1u, outs, NULL,
                            1000000000ULL + th * 1000000ULL, &resp);
        pthread_mutex_unlock(a->core_queue_mu);

        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS);
        assert(resp.send_async == 1u && resp.async_status == GAOKUN_ANE_KR_SUCCESS);
        uint64_t dec_ph = 0ULL, dec_th = 0ULL;
        int dec_ok = 0;
        assert(gaokun_ane_decode_async_refs(resp.async_refs, resp.async_ref_cnt,
                                            &dec_ph, &dec_th, &dec_ok));
        assert(dec_ph == a->prog_handle && dec_th == th && dec_ok == 1);

        /* Concurrently query bridge telemetry without holding core_queue_mu (TSan stress!). */
        gaokun_ane_bridge_prog_status_t st;
        assert(gaokun_ane_bridge_query_program(a->bridge, a->prog_handle, &st) == 1);
        assert(st.probe_state == GK_PROBE_PROMOTED_NPU);
        gaokun_ane_bridge_stats_t bstats;
        gaokun_ane_bridge_get_stats(a->bridge, &bstats);
        assert(bstats.eval_ok > 0u);
    }
    return NULL;
}

/* =========================================================================
 * Main Full-Stack E2E Test
 * ========================================================================= */
int main(void) {
    char tmp_tmpl[] = "/tmp/gaokun_m2_e2e_XXXXXX";
    char *tmp_root = mkdtemp(tmp_tmpl);
    assert(tmp_root != NULL);

    char dsp_dir[512], cache_dir[512], bypass_path[512];
    char ffn_dir[512], ffn_wdir[512], large_dir[512], large_wdir[512], model_b_dir[512];
    char multi_dir[512], bad_op_dir[512], bad_dyn_dir[512];
    char esp_dir[512], many_io_dir[512], sym_dir[512], file_buf[640];

    snprintf(dsp_dir,     sizeof(dsp_dir),     "%s/gaokun-cdsp",        tmp_root);
    snprintf(cache_dir,   sizeof(cache_dir),   "%s/gaokun-ane-cache",   tmp_root);
    snprintf(bypass_path, sizeof(bypass_path), "%s/gaokun-ane-disabled", tmp_root);
    snprintf(ffn_dir,     sizeof(ffn_dir),     "%s/ffn.mlmodelc",       tmp_root);
    snprintf(ffn_wdir,    sizeof(ffn_wdir),    "%s/weights",            ffn_dir);
    snprintf(large_dir,   sizeof(large_dir),   "%s/large.mlmodelc",     tmp_root);
    snprintf(large_wdir,  sizeof(large_wdir),  "%s/weights",            large_dir);
    snprintf(model_b_dir, sizeof(model_b_dir), "%s/model_b.mlmodelc",   tmp_root);
    snprintf(multi_dir,   sizeof(multi_dir),   "%s/multi.mlmodelc",     tmp_root);
    snprintf(bad_op_dir,  sizeof(bad_op_dir),  "%s/bad_op.mlmodelc",    tmp_root);
    snprintf(bad_dyn_dir, sizeof(bad_dyn_dir), "%s/bad_dyn.mlmodelc",   tmp_root);
    snprintf(esp_dir,     sizeof(esp_dir),     "%s/esp.mlmodelc",       tmp_root);
    snprintf(many_io_dir, sizeof(many_io_dir), "%s/many_io.mlmodelc",   tmp_root);
    snprintf(sym_dir,     sizeof(sym_dir),     "%s/sym.mlmodelc",       tmp_root);

    make_dir(dsp_dir);
    make_dir(ffn_dir);
    make_dir(ffn_wdir);
    make_dir(large_dir);
    make_dir(large_wdir);
    make_dir(model_b_dir);
    make_dir(multi_dir);
    make_dir(bad_op_dir);
    make_dir(bad_dyn_dir);
    make_dir(esp_dir);
    make_dir(many_io_dir);
    make_dir(sym_dir);

    /* 1. Stage valid Hexagon v68 shell & skel ELF32 in sandboxed VFS for libgaokun_cdsprpc */
    uint8_t shell_elf[256], skel_elf[256];
    make_hexagon_v68_elf(shell_elf, sizeof(shell_elf), 3u); /* ET_DYN */
    make_hexagon_v68_elf(skel_elf,  sizeof(skel_elf),  3u); /* ET_DYN */
    snprintf(file_buf, sizeof(file_buf), "%s/%s", dsp_dir, GK_CDSP_DEFAULT_SHELL);
    write_file_bytes(file_buf, shell_elf, sizeof(shell_elf));
    snprintf(file_buf, sizeof(file_buf), "%s/libgaokun_htp_v68_skel.so", dsp_dir);
    write_file_bytes(file_buf, skel_elf, sizeof(skel_elf));

    /* 2. Build Real CoreML 2-layer Transformer FFN model.mil + weights/weight.bin */
    enum { D = 32, H = 64 };
    float ln_g[D], ln_b[D], w1[H * D], b1[H], w2[D * H], b2[D];
    uint16_t w1_f16[H * D], w2_f16[D * H];
    for (uint32_t i = 0u; i < D; ++i) {
        ln_g[i] = 0.85f + 0.01f * (float)i;
        ln_b[i] = -0.05f + 0.005f * (float)i;
        b2[i] = 0.01f * (float)((int)i - 16);
    }
    for (uint32_t o = 0u; o < H; ++o) {
        b1[o] = 0.02f * sinf((float)o * 0.3f);
        for (uint32_t i = 0u; i < D; ++i) {
            float v = 0.14f * cosf((float)(o * 7u + i * 3u) * 0.27f);
            w1_f16[o * D + i] = gk_f32_to_f16(v);
            w1[o * D + i] = gk_f16_to_f32(w1_f16[o * D + i]);
        }
    }
    for (uint32_t o = 0u; o < D; ++o) {
        for (uint32_t i = 0u; i < H; ++i) {
            float v = 0.11f * sinf((float)(o * 5u + i * 11u) * 0.19f);
            w2_f16[o * H + i] = gk_f32_to_f16(v);
            w2[o * H + i] = gk_f16_to_f32(w2_f16[o * H + i]);
        }
    }

    blob_writer_t bw;
    bw_init(&bw, 32768u);
    uint64_t off_g  = bw_append(&bw, GK_BLOB_DTYPE_FP32, ln_g,   sizeof(ln_g));
    uint64_t off_b  = bw_append(&bw, GK_BLOB_DTYPE_FP32, ln_b,   sizeof(ln_b));
    uint64_t off_w1 = bw_append(&bw, GK_BLOB_DTYPE_FP16, w1_f16, sizeof(w1_f16));
    uint64_t off_b1 = bw_append(&bw, GK_BLOB_DTYPE_FP32, b1,     sizeof(b1));
    uint64_t off_w2 = bw_append(&bw, GK_BLOB_DTYPE_FP16, w2_f16, sizeof(w2_f16));
    uint64_t off_b2 = bw_append(&bw, GK_BLOB_DTYPE_FP32, b2,     sizeof(b2));

    char ffn_mil[4096];
    int mlen = snprintf(ffn_mil, sizeof(ffn_mil),
        "program(1.3) {\n"
        "  func main<ios18>(tensor<fp32, [1, 32]> x) {\n"
        "    tensor<fp32, [32]> g = const()[val = tensor<fp32, [32]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [32]> b = const()[val = tensor<fp32, [32]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [64, 32]> w1 = const()[val = tensor<fp16, [64, 32]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [64]> b1 = const()[val = tensor<fp32, [64]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [32, 64]> w2 = const()[val = tensor<fp16, [32, 64]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [32]> b2 = const()[val = tensor<fp32, [32]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [1, 32]> n = layer_norm(x = x, axes = [-1], gamma = g, beta = b, epsilon = 1e-5);\n"
        "    tensor<fp32, [1, 64]> h1 = linear(x = n, weight = w1, bias = b1);\n"
        "    tensor<fp32, [1, 64]> a1 = gelu(x = h1);\n"
        "    tensor<fp32, [1, 32]> h2 = linear(x = a1, weight = w2, bias = b2);\n"
        "    tensor<fp32, [1, 32]> y = add(x = x, y = h2);\n"
        "  } -> (y);\n"
        "}\n",
        (unsigned long long)off_g, (unsigned long long)off_b,
        (unsigned long long)off_w1, (unsigned long long)off_b1,
        (unsigned long long)off_w2, (unsigned long long)off_b2);
    assert(mlen > 0 && (size_t)mlen < sizeof(ffn_mil));
    snprintf(file_buf, sizeof(file_buf), "%s/model.mil", ffn_dir);
    write_file_bytes(file_buf, ffn_mil, (size_t)mlen);
    snprintf(file_buf, sizeof(file_buf), "%s/weight.bin", ffn_wdir);
    write_file_bytes(file_buf, bw.buf, bw.used);

    /* Model B (healthy PROMOTED_NPU peer for cross-model quarantine cache-preservation test) */
    const char *model_b_mil =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 4]> x) { "
        "tensor<fp32, [1, 4]> y = relu(x = x); } -> (y); }";
    snprintf(file_buf, sizeof(file_buf), "%s/model.mil", model_b_dir);
    write_file_bytes(file_buf, model_b_mil, strlen(model_b_mil));

    /* Multi-input/multi-output + fail-closed test bundles */
    const char *multi_mil =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 4]> x0, tensor<fp32, [1, 4]> x1) { "
        "tensor<fp32, [1, 4]> s = add(x = x0, y = x1); "
        "tensor<fp32, [1, 4]> p = mul(x = x0, y = x1); "
        "} -> (s, p); }";
    snprintf(file_buf, sizeof(file_buf), "%s/model.mil", multi_dir);
    write_file_bytes(file_buf, multi_mil, strlen(multi_mil));

    const char *bad_op_mil =
        "program(1.3) { func main<ios18>(tensor<fp32, [1, 4]> x) { "
        "tensor<fp32, [1, 4]> y = while_loop(x = x); } -> (y); }";
    snprintf(file_buf, sizeof(file_buf), "%s/model.mil", bad_op_dir);
    write_file_bytes(file_buf, bad_op_mil, strlen(bad_op_mil));

    const char *bad_dyn_mil =
        "program(1.3) { func main<ios18>(tensor<fp16, [1, is0, 4]> x) { "
        "tensor<fp16, [1, is0, 4]> y = relu(x = x); } -> (y); }";
    snprintf(file_buf, sizeof(file_buf), "%s/model.mil", bad_dyn_dir);
    write_file_bytes(file_buf, bad_dyn_mil, strlen(bad_dyn_mil));

    snprintf(file_buf, sizeof(file_buf), "%s/model.espresso.net", esp_dir);
    write_file_bytes(file_buf, "{\"layers\":[]}", 13u);

    /* 13 inputs + 1 output -> 4 + 13 + 1 = 18 FastRPC args > GAOKUN_CDSP_MAX_INVOKE_ARGS (16) */
    const char *many_io_mil =
        "program(1.3) { func main<ios18>("
        "tensor<fp32, [1, 2]> i0, tensor<fp32, [1, 2]> i1, tensor<fp32, [1, 2]> i2, tensor<fp32, [1, 2]> i3,"
        "tensor<fp32, [1, 2]> i4, tensor<fp32, [1, 2]> i5, tensor<fp32, [1, 2]> i6, tensor<fp32, [1, 2]> i7,"
        "tensor<fp32, [1, 2]> i8, tensor<fp32, [1, 2]> i9, tensor<fp32, [1, 2]> i10, tensor<fp32, [1, 2]> i11,"
        "tensor<fp32, [1, 2]> i12) { tensor<fp32, [1, 2]> y = relu(x = i0); } -> (y); }";
    snprintf(file_buf, sizeof(file_buf), "%s/model.mil", many_io_dir);
    write_file_bytes(file_buf, many_io_mil, strlen(many_io_mil));

    /* Symlinked model.mil inside bundle must be rejected fail-closed */
    {
        char target_mil[512], link_mil[512];
        snprintf(target_mil, sizeof(target_mil), "%s/model.mil", multi_dir);
        snprintf(link_mil, sizeof(link_mil), "%s/model.mil", sym_dir);
        assert(symlink(target_mil, link_mil) == 0);
    }

    /* 3. Bring up Layer 2 (libgaokun_cdsprpc + live apps_std listener thread + real v68 skel) */
    test_surface_registry_t surf_reg;
    surf_reg_init(&surf_reg, NULL, 1);

    mock_kernel_cdsp_t mk;
    mk_init(&mk, &surf_reg);

    gk_cdsp_transport_t xport;
    memset(&xport, 0, sizeof(xport));
    xport.ctx = &mk;
    xport.call_method = mk_call_method;
    xport.map_dma = mk_map_dma;
    xport.unmap_dma = mk_unmap_dma;

    gk_cdsp_open_opts_t open_opts;
    memset(&open_opts, 0, sizeof(open_opts));
    open_opts.dsp_dir = dsp_dir;
    open_opts.require_root_owned = 0;
    open_opts.transport = &xport;

    gk_cdsp_session_t *cdsp_sess = NULL;
    assert(gk_cdsp_open(&open_opts, &cdsp_sess) == 0 && cdsp_sess != NULL);
    surf_reg.cdsp_sess = cdsp_sess;

    gaokun_cdsp_session_init_resp_t init_resp;
    assert(gk_cdsp_init_unsigned_pd(cdsp_sess, NULL, &init_resp) == 0);
    assert(init_resp.cb_reg == 5u && init_resp.sid == 0x3185u);

    /* Start live background apps_std listener thread (concurrent under TSan!) */
    assert(gk_cdsp_listener_start(cdsp_sess) == 0);

    /* Wait until background listener completes its real apps_std + apps_mem reverse-RPC cycle */
    pthread_mutex_lock(&mk.mu);
    while (mk.apps_std_requests_done < 6u) {
        pthread_cond_wait(&mk.cv, &mk.mu);
    }
    assert(mk.apps_mem_maps == 1u && mk.apps_mem_unmaps == 1u);
    pthread_mutex_unlock(&mk.mu);

    uint64_t skel_handle = 0ULL;
    char dlerr[128];
    assert(gk_remote_handle64_open(cdsp_sess, "file:///libgaokun_htp_v68_skel.so?_modver=1.0",
                                   &skel_handle, dlerr, sizeof(dlerr)) == 0);
    assert(skel_handle == MOCK_SKEL_HANDLE);

    /* Verify live GET_CAPS through libgaokun_cdsprpc -> real skel_handle_invoke */
    gk_cdsp_skel_caps_t caps;
    int32_t dsp_rv = -1;
    assert(gk_cdsp_skel_get_caps(cdsp_sess, skel_handle, &caps, &dsp_rv) == 0);
    assert(dsp_rv == 0 && caps.hmx_supported == 1u);

    /* 4. Wire Layer 4 (gaokun_aned_core) + Bridge (gaokun_ane_npu_bridge) */
    gaokun_aned_core_t core;
    gaokun_ane_npu_bridge_t bridge;

    gaokun_aned_config_t aned_cfg;
    memset(&aned_cfg, 0, sizeof(aned_cfg));
    aned_cfg.bypass_flag_path = bypass_path;
    aned_cfg.cache_dir = cache_dir;
    aned_cfg.idle_reap_ns = 60ULL * 1000000000ULL;
    assert(gaokun_aned_core_init(&core, &aned_cfg) == 1);
    gaokun_aned_disable_self_ane_routing(&core);

    gaokun_ane_bridge_config_t bcfg;
    memset(&bcfg, 0, sizeof(bcfg));
    bcfg.core = &core;
    bcfg.cdsp_sess = cdsp_sess;
    bcfg.skel_handle = skel_handle;
    bcfg.rpc_timeout_ms = 5000u;
    bcfg.surface_ops.ctx = &surf_reg;
    bcfg.surface_ops.acquire_surface = test_acquire_surface;
    bcfg.surface_ops.release_surface = test_release_surface;
    bcfg.persist_probe_state = 1;
    assert(gaokun_ane_bridge_init(&bridge, &bcfg) == 1);
    gaokun_ane_bridge_attach_core(&bridge, &core);

    /* =====================================================================
     * Scenario 1: Compile & Load Real CoreML FFN -> 3-Pass DualProbe ->
     *             PROMOTED_NPU -> Zero-Copy Fast Path -> Reload Persistence
     * ===================================================================== */
    uint64_t client1 = gaokun_aned_alloc_client_id(&core);
    const uint32_t pid1 = 4242u;
    gaokun_aned_result_t load_res;
    gaokun_aned_load(&core, client1, pid1, ffn_dir, "ffn_v68_e2e", 0x21u, 1000000ULL, &load_res);
    assert(load_res.ok == 1);
    assert(load_res.num_inputs == 1u && load_res.num_outputs == 1u && load_res.queue_depth == 2);
    assert(load_res.program_handle != 0ULL);
    assert(gaokun_aned_compiled_exists(&core, "ffn_v68_e2e") == 1);

    /* Analytical FP32 reference for FFN input x */
    float *in_x = (float *)surf_reg_create(&surf_reg, 5001u, D * sizeof(float));
    float *out_y = (float *)surf_reg_create(&surf_reg, 5002u, D * sizeof(float));
    float y_analytical[D];
    {
        float mean = 0.0f, var = 0.0f, norm[D], h1[H];
        for (uint32_t i = 0u; i < D; ++i) {
            in_x[i] = 0.6f * sinf((float)i * 0.41f) - 0.15f;
            mean += in_x[i];
        }
        mean /= (float)D;
        for (uint32_t i = 0u; i < D; ++i) {
            float d = in_x[i] - mean;
            var += d * d;
        }
        float inv = 1.0f / sqrtf(var / (float)D + 1e-5f);
        for (uint32_t i = 0u; i < D; ++i) norm[i] = (in_x[i] - mean) * inv * ln_g[i] + ln_b[i];
        for (uint32_t o = 0u; o < H; ++o) {
            float acc = b1[o];
            for (uint32_t i = 0u; i < D; ++i) acc += norm[i] * w1[o * D + i];
            h1[o] = ref_gelu(acc);
        }
        for (uint32_t o = 0u; o < D; ++o) {
            float acc = b2[o];
            for (uint32_t i = 0u; i < H; ++i) acc += h1[i] * w2[o * H + i];
            y_analytical[o] = in_x[o] + acc;
        }
    }

    /* Exercise H11ANEIn sel 0 (DeviceOpen), sel 4 (ProgramPrepare), sel 5 (MemMap) */
    {
        gaokun_ane_uc_tunnel_req_t tr;
        gaokun_ane_uc_tunnel_resp_t tp;
        memset(&tr, 0, sizeof(tr));
        tr.req_id = 1u; tr.client_pid = pid1; tr.selector = GAOKUN_ANE_SEL_PROGRAM_PREPARE;
        tr.struct_in_sz = sizeof(uint64_t); tr.struct_out_cap = sizeof(uint64_t);
        memcpy(tr.struct_in, &load_res.program_handle, sizeof(uint64_t));
        gaokun_aned_handle_tunnel_req(&core, &tr, 2000000ULL, &tp);
        assert(tp.kr == GAOKUN_ANE_KR_SUCCESS);
    }

    /* 3-Pass DualProbe via sel 2 async 3152 B ANE_ProgramSendRequest */
    const uint32_t ffn_in_sid[1] = { 5001u };
    const uint32_t ffn_out_sid[1] = { 5002u };
    gaokun_ane_bridge_prog_status_t pst;
    gaokun_ane_bridge_stats_t bstats;

    for (uint32_t pass = 1u; pass <= 3u; ++pass) {
        memset(out_y, 0, D * sizeof(float));
        gaokun_ane_uc_tunnel_resp_t resp;
        uint64_t th = 0xAABB000000000000ULL | pass;
        dispatch_async_send(&core, pid1, load_res.program_handle, th, 0x21u,
                            1u, ffn_in_sid, NULL, 1u, ffn_out_sid, NULL,
                            (uint64_t)pass * 10000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS);
        assert(resp.send_async == 1u && resp.async_status == GAOKUN_ANE_KR_SUCCESS);
        assert(resp.async_ref_cnt == GAOKUN_ANE_UC_ASYNC_REF_COUNT);
        assert(resp.struct_out_sz == GAOKUN_ANE_UC_CALLBACK_BYTES);

        uint64_t dec_ph = 0ULL, dec_th = 0ULL;
        int dec_ok = 0;
        assert(gaokun_ane_decode_async_refs(resp.async_refs, resp.async_ref_cnt,
                                            &dec_ph, &dec_th, &dec_ok));
        assert(dec_ph == load_res.program_handle && dec_th == th && dec_ok == 1);

        double cos_sim = cosine_sim_f32(out_y, y_analytical, D);
        assert(cos_sim > 0.9999);

        assert(gaokun_ane_bridge_query_program(&bridge, load_res.program_handle, &pst) == 1);
        assert(pst.ref_calls == pass && pst.npu_calls == pass);
        if (pass < 3u) {
            assert(pst.probe_state == GK_PROBE_HMX && pst.pass_streak == pass);
        } else {
            assert(pst.probe_state == GK_PROBE_PROMOTED_NPU && pst.active_tier == GK_PROBE_HMX);
        }
    }

    /* Check QoS power vote landed in bridge and DualProbe promotion persisted to .gknpu */
    gaokun_ane_bridge_get_stats(&bridge, &bstats);
    assert(bstats.cache_persists == 1u && bstats.last_power_cap == GAOKUN_ANE_POWER_TURBO);
    assert(bstats.zero_copy_buf_hits >= 3u);

    /* Fast Path Calls #4 & #5 (0 CPU ref calls, BOTH input & output IOSurfaces zero-copy!) */
    const uint64_t zc_before = bstats.zero_copy_buf_hits;
    for (uint32_t k = 4u; k <= 5u; ++k) {
        memset(out_y, 0, D * sizeof(float));
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, load_res.program_handle, 0xCC00ULL + k, 0x21u,
                            1u, ffn_in_sid, NULL, 1u, ffn_out_sid, NULL,
                            (uint64_t)k * 10000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.send_async == 1u && resp.async_status == 0);
        double cos_sim = cosine_sim_f32(out_y, y_analytical, D);
        assert(cos_sim > 0.999);
    }
    assert(gaokun_ane_bridge_query_program(&bridge, load_res.program_handle, &pst) == 1);
    assert(pst.probe_state == GK_PROBE_PROMOTED_NPU);
    assert(pst.ref_calls == 3u && pst.npu_fast_calls == 2u && pst.npu_calls == 5u);
    gaokun_ane_bridge_get_stats(&bridge, &bstats);
    /* Each promoted fast call uses 3 pre-mapped handles (resident RO hmx_weights_dma + in + out IOSurfaces) */
    assert(bstats.zero_copy_buf_hits == zc_before + 6u);
    assert(bstats.dma_resident_stages >= 1u);
    assert(bstats.eval_promoted_fast_calls == 2u);

    /* =====================================================================
     * Scenario 1b: Large Model Torture under Real kFrpcFwdBytes = 61440 B Cap
     *   - > 64 KiB HMX packed weights (~74 KiB -> resident RO DMA, 0 per-eval copy)
     *   - 80 KiB FP32 output (cand_views[] dynamically DMA-bounced during DualProbe,
     *     zero-copy IOSurface after PROMOTED_NPU)
     *   - 320 KiB VTCM arena (> 256 KiB static -> dynamic RW caller_vtcm DMA bounce)
     * ===================================================================== */
    {
        enum { LM = 10, LK = 32, LN = 2048 };
        uint16_t *lw_f16 = (uint16_t *)malloc((size_t)LN * LK * sizeof(uint16_t));
        float *lw_f32 = (float *)malloc((size_t)LN * LK * sizeof(float));
        float *lb_f32 = (float *)malloc((size_t)LN * sizeof(float));
        assert(lw_f16 && lw_f32 && lb_f32);
        for (uint32_t o = 0u; o < LN; ++o) {
            lb_f32[o] = 0.01f * sinf((float)o * 0.13f);
            for (uint32_t i = 0u; i < LK; ++i) {
                float v = 0.12f * cosf((float)(o * 3u + i * 7u) * 0.17f);
                lw_f16[o * LK + i] = gk_f32_to_f16(v);
                lw_f32[o * LK + i] = gk_f16_to_f32(lw_f16[o * LK + i]);
            }
        }
        blob_writer_t lbw;
        bw_init(&lbw, 256u * 1024u);
        uint64_t loff_w = bw_append(&lbw, GK_BLOB_DTYPE_FP16, lw_f16, (uint64_t)LN * LK * 2ULL);
        uint64_t loff_b = bw_append(&lbw, GK_BLOB_DTYPE_FP32, lb_f32, (uint64_t)LN * 4ULL);
        char lmil[2048];
        int lmlen = snprintf(lmil, sizeof(lmil),
            "program(1.3) {\n"
            "  func main<ios18>(tensor<fp32, [10, 32]> x) {\n"
            "    tensor<fp16, [2048, 32]> w = const()[val = tensor<fp16, [2048, 32]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
            "    tensor<fp32, [2048]> b = const()[val = tensor<fp32, [2048]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
            "    tensor<fp32, [10, 2048]> h1 = linear(x = x, weight = w, bias = b);\n"
            "    tensor<fp32, [10, 2048]> a1 = relu(x = h1);\n"
            "    tensor<fp32, [10, 2048]> a2 = sigmoid(x = h1);\n"
            "    tensor<fp32, [10, 2048]> a3 = add(x = a1, y = a2);\n"
            "    tensor<fp32, [10, 2048]> y  = add(x = h1, y = a3);\n"
            "  } -> (y);\n"
            "}\n",
            (unsigned long long)loff_w, (unsigned long long)loff_b);
        assert(lmlen > 0 && (size_t)lmlen < sizeof(lmil));
        snprintf(file_buf, sizeof(file_buf), "%s/model.mil", large_dir);
        write_file_bytes(file_buf, lmil, (size_t)lmlen);
        snprintf(file_buf, sizeof(file_buf), "%s/weight.bin", large_wdir);
        write_file_bytes(file_buf, lbw.buf, lbw.used);

        gaokun_aned_result_t lload;
        gaokun_aned_load(&core, client1, pid1, large_dir, "large_v68_e2e", 0x21u, 55000000ULL, &lload);
        assert(lload.ok == 1 && lload.num_inputs == 1u && lload.num_outputs == 1u);

        float *lx = (float *)surf_reg_create(&surf_reg, 7001u, (size_t)LM * LK * sizeof(float));
        float *ly = (float *)surf_reg_create(&surf_reg, 7002u, (size_t)LM * LN * sizeof(float));
        float *ly_ref = (float *)malloc((size_t)LM * LN * sizeof(float));
        assert(ly_ref != NULL);
        for (uint32_t m = 0u; m < LM; ++m) {
            for (uint32_t k = 0u; k < LK; ++k) {
                lx[m * LK + k] = 0.5f * sinf((float)(m * 17u + k * 5u) * 0.23f);
            }
            for (uint32_t o = 0u; o < LN; ++o) {
                float acc = lb_f32[o];
                for (uint32_t k = 0u; k < LK; ++k) acc += lx[m * LK + k] * lw_f32[o * LK + k];
                float r1 = acc > 0.0f ? acc : 0.0f;
                float r2 = 1.0f / (1.0f + expf(-acc));
                ly_ref[m * LN + o] = acc + (r1 + r2);
            }
        }

        const uint32_t lin_sid[1] = { 7001u };
        const uint32_t lout_sid[1] = { 7002u };
        gaokun_ane_bridge_get_stats(&bridge, &bstats);
        const uint64_t bnc_before = bstats.dma_dynamic_bounces;
        const uint64_t stg_before = bstats.dma_resident_stages;

        /* Passes 1..3 (DualProbe): 74 KiB weights staged ONCE, 80 KiB cand_views[] + 320 KiB caller_vtcm bounced */
        for (uint32_t pass = 1u; pass <= 3u; ++pass) {
            memset(ly, 0, (size_t)LM * LN * sizeof(float));
            gaokun_ane_uc_tunnel_resp_t resp;
            dispatch_async_send(&core, pid1, lload.program_handle, 0x7100ULL + pass, 0x21u,
                                1u, lin_sid, NULL, 1u, lout_sid, NULL, 55100000ULL + pass * 10000ULL, &resp);
            assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.send_async == 1u && resp.async_status == 0);
            assert(cosine_sim_f32(ly, ly_ref, LM * LN) > 0.999);
        }
        assert(gaokun_ane_bridge_query_program(&bridge, lload.program_handle, &pst) == 1);
        assert(pst.probe_state == GK_PROBE_PROMOTED_NPU && pst.active_tier == GK_PROBE_HMX);

        gaokun_ane_bridge_get_stats(&bridge, &bstats);
        /* Resident HMX weights staged ONCE (+1), and 3 probe passes bounced cand_views + caller_vtcm (+6) */
        assert(bstats.dma_resident_stages == stg_before + 1u);
        assert(bstats.dma_dynamic_bounces == bnc_before + 6u);

        /* Pass 4 (PROMOTED_NPU fast path): 80 KiB output now flies zero-copy IOSurface -> ONLY caller_vtcm bounces (+1)! */
        const uint64_t bnc_fast = bstats.dma_dynamic_bounces;
        memset(ly, 0, (size_t)LM * LN * sizeof(float));
        {
            gaokun_ane_uc_tunnel_resp_t resp;
            dispatch_async_send(&core, pid1, lload.program_handle, 0x7104ULL, 0x21u,
                                1u, lin_sid, NULL, 1u, lout_sid, NULL, 55500000ULL, &resp);
            assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.send_async == 1u && resp.async_status == 0);
            assert(cosine_sim_f32(ly, ly_ref, LM * LN) > 0.999);
        }
        gaokun_ane_bridge_get_stats(&bridge, &bstats);
        assert(bstats.dma_dynamic_bounces == bnc_fast + 1u);
        assert(gaokun_ane_bridge_query_program(&bridge, lload.program_handle, &pst) == 1);
        assert(pst.ref_calls == 3u && pst.npu_fast_calls == 1u);

        /* Unload & sync_slots cleanly unmaps resident large RO weights DMA */
        gaokun_aned_result_t lunl;
        gaokun_aned_unload(&core, client1, lload.program_handle, &lunl);
        assert(lunl.ok == 1);
        gaokun_ane_bridge_sync_slots(&bridge);

        free(ly_ref);
        free(lbw.buf);
        free(lw_f16);
        free(lw_f32);
        free(lb_f32);
    }

    /* Thermal throttle -> NOM, SilentRunning -> SVS_L1 power votes */
    core.thermal_throttled = 1;
    {
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, load_res.program_handle, 0xCC06ULL, 0x21u,
                            1u, ffn_in_sid, NULL, 1u, ffn_out_sid, NULL, 60000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.async_status == 0);
        gaokun_ane_bridge_get_stats(&bridge, &bstats);
        assert(bstats.last_power_cap == GAOKUN_ANE_POWER_NOM);
    }
    core.thermal_throttled = 0;

    /* Unload & Cold-Reload from disk cache ONLY -> immediately PROMOTED_NPU (0 ref calls!) */
    gaokun_aned_result_t unl_res;
    gaokun_aned_unload(&core, client1, load_res.program_handle, &unl_res);
    assert(unl_res.ok == 1);
    gaokun_ane_bridge_sync_slots(&bridge);
    assert(gaokun_ane_bridge_query_program(&bridge, load_res.program_handle, &pst) == 0);

    gaokun_aned_result_t reload_res;
    gaokun_aned_load(&core, client1, pid1, NULL, "ffn_v68_e2e", 0x21u, 70000000ULL, &reload_res);
    assert(reload_res.ok == 1 && reload_res.program_handle != load_res.program_handle);
    {
        memset(out_y, 0, D * sizeof(float));
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, reload_res.program_handle, 0xDD01ULL, 0x21u,
                            1u, ffn_in_sid, NULL, 1u, ffn_out_sid, NULL, 80000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.async_status == 0);
        assert(cosine_sim_f32(out_y, y_analytical, D) > 0.999);
        assert(gaokun_ane_bridge_query_program(&bridge, reload_res.program_handle, &pst) == 1);
        assert(pst.probe_state == GK_PROBE_PROMOTED_NPU && pst.ref_calls == 0u && pst.npu_fast_calls == 1u);
    }

    /* =====================================================================
     * Scenario 2: Multi-IO Permuted symbolIndices, Shared Input (Q==K) & Reject
     * ===================================================================== */
    gaokun_aned_result_t multi_load;
    gaokun_aned_load(&core, client1, pid1, multi_dir, "multi_io_e2e", 0x21u, 90000000ULL, &multi_load);
    assert(multi_load.ok == 1 && multi_load.num_inputs == 2u && multi_load.num_outputs == 2u);

    float *mx0 = (float *)surf_reg_create(&surf_reg, 6001u, 4u * sizeof(float));
    float *mx1 = (float *)surf_reg_create(&surf_reg, 6002u, 4u * sizeof(float));
    float *msum = (float *)surf_reg_create(&surf_reg, 6003u, 4u * sizeof(float));
    float *mprod = (float *)surf_reg_create(&surf_reg, 6004u, 4u * sizeof(float));
    for (int i = 0; i < 4; ++i) { mx0[i] = (float)(i + 1); mx1[i] = (float)(i + 10); }

    /* Permuted output-local symbolIndices: inputs=[1,0], outputs=[1,0] */
    {
        const uint32_t in_sids[2]  = { 6002u, 6001u };
        const uint32_t in_syms[2]  = { 1u, 0u };
        const uint32_t out_sids[2] = { 6004u, 6003u }; /* prod first, sum second */
        const uint32_t out_syms[2] = { 1u, 0u };
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, multi_load.program_handle, 0xEE01ULL, 0x21u,
                            2u, in_sids, in_syms, 2u, out_sids, out_syms, 91000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.async_status == 0);
        for (int i = 0; i < 4; ++i) {
            assert(fabsf(msum[i] - (mx0[i] + mx1[i])) < 1e-5f);
            assert(fabsf(mprod[i] - (mx0[i] * mx1[i])) < 1e-5f);
        }
    }

    /* Flat combined symbolIndices [0,1] + [3,2] AND shared input surface (x0 == x1):
     * MUST deduplicate acquire_surface/release_surface (3 total, NOT 4!) */
    {
        const uint32_t in_sids[2]  = { 6001u, 6001u };
        const uint32_t in_syms[2]  = { 0u, 1u };
        const uint32_t out_sids[2] = { 6004u, 6003u };
        const uint32_t out_syms[2] = { 3u, 2u };
        memset(msum, 0, 16u); memset(mprod, 0, 16u);
        int acq_before = surf_reg.total_acquires;
        int rel_before = surf_reg.total_releases;
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, multi_load.program_handle, 0xEE02ULL, 0x21u,
                            2u, in_sids, in_syms, 2u, out_sids, out_syms, 92000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.async_status == 0);
        assert(surf_reg.total_acquires == acq_before + 3);
        assert(surf_reg.total_releases == rel_before + 3);
        assert(surf_reg.active_locks == 0);
        for (int i = 0; i < 4; ++i) {
            assert(fabsf(msum[i] - (2.0f * mx0[i])) < 1e-5f);
            assert(fabsf(mprod[i] - (mx0[i] * mx0[i])) < 1e-5f);
        }
    }

    /* Direct bridge eval_cb MUST reject surface_id==0 and output aliasing BEFORE acquire_surface */
    {
        gaokun_ane_parsed_send_req_t bad_req;
        memset(&bad_req, 0, sizeof(bad_req));
        bad_req.program_handle = multi_load.program_handle;
        bad_req.num_inputs = 2u;
        bad_req.num_outputs = 2u;
        bad_req.symbol_indices[0] = 0u; bad_req.symbol_indices[1] = 1u;
        bad_req.symbol_indices[2] = 0u; bad_req.symbol_indices[3] = 1u;
        int acq_before = surf_reg.total_acquires;

        /* Case A: surface_id == 0 */
        bad_req.surface_ids[0] = 0u; bad_req.surface_ids[1] = 6002u;
        bad_req.surface_ids[2] = 6003u; bad_req.surface_ids[3] = 6004u;
        assert(gaokun_ane_bridge_eval_cb(&bridge, &bad_req, GAOKUN_ANE_POWER_TURBO) == 0);

        /* Case B: output aliases input */
        bad_req.surface_ids[0] = 6001u; bad_req.surface_ids[1] = 6002u;
        bad_req.surface_ids[2] = 6001u; bad_req.surface_ids[3] = 6004u;
        assert(gaokun_ane_bridge_eval_cb(&bridge, &bad_req, GAOKUN_ANE_POWER_TURBO) == 0);

        /* Case C: output aliases output */
        bad_req.surface_ids[0] = 6001u; bad_req.surface_ids[1] = 6002u;
        bad_req.surface_ids[2] = 6003u; bad_req.surface_ids[3] = 6003u;
        assert(gaokun_ane_bridge_eval_cb(&bridge, &bad_req, GAOKUN_ANE_POWER_TURBO) == 0);

        assert(surf_reg.total_acquires == acq_before);
    }

    /* Duplicate symbolIndices MUST fail closed (no double-completion, 0 leaked locks) */
    {
        const uint32_t in_sids[2]  = { 6001u, 6002u };
        const uint32_t bad_syms[2] = { 0u, 0u };
        const uint32_t out_sids[2] = { 6003u, 6004u };
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, multi_load.program_handle, 0xEE03ULL, 0x21u,
                            2u, in_sids, bad_syms, 2u, out_sids, NULL, 93000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.send_async == 1u);
        assert(resp.async_status == GAOKUN_ANE_KR_ERROR);
        assert(resp.async_refs[0] == 1ULL && resp.async_refs[7] == 0ULL);
    }

    /* =====================================================================
     * Scenario 3: Fail-Closed CoreML MLComputePlan Fallback (Unsupported/Limit)
     * ===================================================================== */
    gaokun_aned_result_t fail_res;
    gaokun_aned_compile(&core, bad_op_dir, "bad_op_id", 0x21u, 94000000ULL, &fail_res);
    assert(fail_res.ok == 0 && fail_res.ane_err_code == GAOKUN_ANE_ERR_NOT_SUPPORTED);
    assert(gaokun_aned_compiled_exists(&core, "bad_op_id") == 0);

    gaokun_aned_compile(&core, bad_dyn_dir, "bad_dyn_id", 0x21u, 95000000ULL, &fail_res);
    assert(fail_res.ok == 0 && fail_res.ane_err_code == GAOKUN_ANE_ERR_NOT_SUPPORTED);
    assert(strcmp(fail_res.detail, "is0") == 0);

    gaokun_aned_compile(&core, esp_dir, "esp_id", 0x21u, 96000000ULL, &fail_res);
    assert(fail_res.ok == 0 && fail_res.ane_err_code == GAOKUN_ANE_ERR_NOT_SUPPORTED);

    gaokun_aned_compile(&core, many_io_dir, "many_io_id", 0x21u, 97000000ULL, &fail_res);
    assert(fail_res.ok == 0 && fail_res.ane_err_code == GAOKUN_ANE_ERR_PROGRAM_TOO_LARGE);
    assert(strcmp(fail_res.detail, "fastrpc_arg_limit") == 0);

    gaokun_aned_compile(&core, sym_dir, "sym_id", 0x21u, 98000000ULL, &fail_res);
    assert(fail_res.ok == 0 && fail_res.ane_err_code == GAOKUN_ANE_ERR_FILE_ACCESS);

    /* =====================================================================
     * Scenario 4: Zero-Reboot Kill Switch (/private/var/db/gaokun-ane-disabled)
     * ===================================================================== */
    write_file_bytes(bypass_path, "1", 1u);
    assert(gaokun_aned_is_bypassed(&core) == 1);

    gaokun_aned_compile(&core, multi_dir, "bypass_cid", 0x21u, 99000000ULL, &fail_res);
    assert(fail_res.ok == 0 && fail_res.ane_err_code == GAOKUN_ANE_ERR_NOT_SUPPORTED);

    gaokun_aned_load(&core, client1, pid1, multi_dir, "bypass_cid", 0x21u, 99500000ULL, &fail_res);
    assert(fail_res.ok == 0 && fail_res.ane_err_code == GAOKUN_ANE_ERR_NOT_SUPPORTED);

    {
        pthread_mutex_lock(&mk.mu);
        uint32_t inv_before = mk.skel_invokes;
        pthread_mutex_unlock(&mk.mu);

        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, reload_res.program_handle, 0xFF01ULL, 0x21u,
                            1u, ffn_in_sid, NULL, 1u, ffn_out_sid, NULL, 99900000ULL, &resp);
        /* Pre-execution bypass rejection: sync error ONLY (send_async == 0, zero double-completion!) */
        assert(resp.kr == GAOKUN_ANE_KR_UNSUPPORTED && resp.send_async == 0u && resp.async_ref_cnt == 0u);

        pthread_mutex_lock(&mk.mu);
        assert(mk.skel_invokes == inv_before);
        pthread_mutex_unlock(&mk.mu);
    }

    /* Remove kill switch -> immediate zero-reboot recovery! */
    assert(unlink(bypass_path) == 0);
    assert(gaokun_aned_is_bypassed(&core) == 0);
    {
        memset(out_y, 0, D * sizeof(float));
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, reload_res.program_handle, 0xFF02ULL, 0x21u,
                            1u, ffn_in_sid, NULL, 1u, ffn_out_sid, NULL, 100000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.send_async == 1u && resp.async_status == 0);
        assert(cosine_sim_f32(out_y, y_analytical, D) > 0.999);
    }

    /* =====================================================================
     * Scenario 5: Multi-Threaded TSan Concurrent Stress (2 Eval Threads +
     *             Concurrent Telemetry Queries + Live apps_std Listener Thread)
     * ===================================================================== */
    {
        pthread_mutex_t core_queue_mu;
        assert(pthread_mutex_init(&core_queue_mu, NULL) == 0);
        float *out_y2 = (float *)surf_reg_create(&surf_reg, 5003u, D * sizeof(float));

        tsan_worker_arg_t w1_arg = {
            &core_queue_mu, &core, &bridge, pid1, reload_res.program_handle,
            5001u, 5002u, y_analytical, D, 0x10000ULL, 8
        };
        tsan_worker_arg_t w2_arg = {
            &core_queue_mu, &core, &bridge, pid1, reload_res.program_handle,
            5001u, 5003u, y_analytical, D, 0x20000ULL, 8
        };
        pthread_t t1, t2;
        assert(pthread_create(&t1, NULL, tsan_eval_worker, &w1_arg) == 0);
        assert(pthread_create(&t2, NULL, tsan_eval_worker, &w2_arg) == 0);
        assert(pthread_join(t1, NULL) == 0);
        assert(pthread_join(t2, NULL) == 0);
        assert(cosine_sim_f32(out_y, y_analytical, D) > 0.999);
        assert(cosine_sim_f32(out_y2, y_analytical, D) > 0.999);
        pthread_mutex_destroy(&core_queue_mu);
    }

    /* =====================================================================
     * Scenario 6: Tampered .gknpu Disk Cache Rejected via SHA-256 Integrity
     * ===================================================================== */
    {
        gaokun_aned_result_t t_unl;
        gaokun_aned_unload(&core, client1, multi_load.program_handle, &t_unl);
        assert(t_unl.ok == 1);
        gaokun_ane_bridge_sync_slots(&bridge);

        char bad_cpath[GAOKUN_ANED_MAX_PATH];
        assert(gaokun_aned_cache_file_path(&core, "multi_io_e2e", bad_cpath, sizeof(bad_cpath)));
        /* Flip one byte deep inside the embedded runtime payload (after 32 B outer + 128 B rt hdr) */
        FILE *f = fopen(bad_cpath, "r+b");
        assert(f != NULL && fseek(f, 180L, SEEK_SET) == 0);
        int ch = fgetc(f);
        assert(ch != EOF && fseek(f, 180L, SEEK_SET) == 0);
        assert(fputc(ch ^ 0xFF, f) != EOF);
        assert(fclose(f) == 0);

        gaokun_aned_result_t bad_reload;
        gaokun_aned_load(&core, client1, pid1, NULL, "multi_io_e2e", 0x21u, 200000000ULL, &bad_reload);
        assert(bad_reload.ok == 1);
        const uint32_t ins[2] = { 6001u, 6002u };
        const uint32_t outs[2] = { 6003u, 6004u };
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, bad_reload.program_handle, 0xBAD1ULL, 0x21u,
                            2u, ins, NULL, 2u, outs, NULL, 201000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.send_async == 1u);
        assert(resp.async_status == GAOKUN_ANE_KR_ERROR);
        gaokun_ane_bridge_get_stats(&bridge, &bstats);
        assert(bstats.cache_errors >= 1u);
    }

    /* =====================================================================
     * Scenario 7: Injected DSP Timeout -> PR #135 Quarantine + Cross-Model
     *             Disk-Cache Preservation (NO PROMOTED_NPU Poisoning!) +
     *             Transparent CPU Ref Fallback + 60s Idle Reap -> SLEEP Vote
     * ===================================================================== */
    {
        /* Promote independent Model B to PROMOTED_NPU on disk BEFORE timeout quarantine */
        gaokun_aned_result_t mb_load;
        gaokun_aned_load(&core, client1, pid1, model_b_dir, "model_b_e2e", 0x21u, 250000000ULL, &mb_load);
        assert(mb_load.ok == 1);
        float *mb_in = (float *)surf_reg_create(&surf_reg, 8001u, 4u * sizeof(float));
        float *mb_out = (float *)surf_reg_create(&surf_reg, 8002u, 4u * sizeof(float));
        mb_in[0] = -3.0f; mb_in[1] = 2.5f; mb_in[2] = -0.5f; mb_in[3] = 4.0f;
        const uint32_t mb_ins[1] = { 8001u };
        const uint32_t mb_outs[1] = { 8002u };
        for (uint32_t pass = 1u; pass <= 3u; ++pass) {
            gaokun_ane_uc_tunnel_resp_t resp;
            dispatch_async_send(&core, pid1, mb_load.program_handle, 0x6900ULL + pass, 0x21u,
                                1u, mb_ins, NULL, 1u, mb_outs, NULL, 250000000ULL + pass * 10000ULL, &resp);
            assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.async_status == 0);
        }
        assert(read_disk_cache_probe_state(&core, "model_b_e2e") == GK_PROBE_PROMOTED_NPU);
        assert(read_disk_cache_probe_state(&core, "ffn_v68_e2e") == GK_PROBE_PROMOTED_NPU);

        gaokun_ane_bridge_get_stats(&bridge, &bstats);
        const uint64_t persists_before_timeout = bstats.cache_persists;

        /* Model A times out -> quarantines CDSP session, recovers on CPU ref WITHOUT poisoning disk cache */
        pthread_mutex_lock(&mk.mu);
        mk.inject_timeout_next = 1;
        pthread_mutex_unlock(&mk.mu);

        memset(out_y, 0, D * sizeof(float));
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_send(&core, pid1, reload_res.program_handle, 0x7001ULL, 0x21u,
                            1u, ffn_in_sid, NULL, 1u, ffn_out_sid, NULL, 300000000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.send_async == 1u && resp.async_status == 0);
        assert(cosine_sim_f32(out_y, y_analytical, D) > 0.9999);
        assert(gaokun_ane_bridge_query_program(&bridge, reload_res.program_handle, &pst) == 1);
        assert(pst.demotions >= 1u);

        /* Healthy Model B runs on quarantined session -> recovers on CPU ref, MUST NOT poison disk cache! */
        memset(mb_out, 0, 16u);
        dispatch_async_send(&core, pid1, mb_load.program_handle, 0x7002ULL, 0x21u,
                            1u, mb_ins, NULL, 1u, mb_outs, NULL, 300100000ULL, &resp);
        assert(resp.kr == GAOKUN_ANE_KR_SUCCESS && resp.send_async == 1u && resp.async_status == 0);
        assert(mb_out[0] == 0.0f && mb_out[1] == 2.5f && mb_out[2] == 0.0f && mb_out[3] == 4.0f);

        gaokun_ane_bridge_get_stats(&bridge, &bstats);
        assert(bstats.last_exec_info.frpc_rc == GK_AEE_EBADSTATE);
        assert(bstats.cache_persists == persists_before_timeout);
        assert(read_disk_cache_probe_state(&core, "ffn_v68_e2e") == GK_PROBE_PROMOTED_NPU);
        assert(read_disk_cache_probe_state(&core, "model_b_e2e") == GK_PROBE_PROMOTED_NPU);

        /* Advance clock >= 60s -> idle reaper clears slots & votes GAOKUN_ANE_POWER_SLEEP */
        uint32_t reaped = gaokun_aned_reap_idle(&core, 300100000ULL + 61ULL * 1000000000ULL);
        assert(reaped >= 2u && gaokun_aned_resident_count(&core) == 0u);
        gaokun_ane_bridge_sync_slots(&bridge);
        assert(gaokun_ane_bridge_query_program(&bridge, reload_res.program_handle, &pst) == 0);
        gaokun_ane_bridge_get_stats(&bridge, &bstats);
        assert(bstats.last_power_cap == GAOKUN_ANE_POWER_SLEEP);
    }

    /* Clean teardown: zero leaks, zero active surface locks, zero unmaps after PR #135 quarantine */
    gaokun_ane_bridge_destroy(&bridge);
    gk_cdsp_listener_stop(cdsp_sess);
    gk_cdsp_close(cdsp_sess);
    surf_reg.cdsp_sess = NULL;

    pthread_mutex_lock(&mk.mu);
    assert(mk.skel_invokes >= 25u);
    assert(mk.zero_copy_arg_count >= 25u);
    assert(mk.apps_std_requests_done == 6u);
    assert(mk.apps_mem_maps == 1u && mk.apps_mem_unmaps == 1u);
    assert(mk.max_inline_bytes_seen <= 61440u);
    assert(mk.unmaps_after_quarantine == 0);
    pthread_mutex_unlock(&mk.mu);

    surf_reg_destroy(&surf_reg);
    mk_destroy(&mk);
    free(bw.buf);

    /* Remove temp directory tree */
    char rm_cmd[640];
    snprintf(rm_cmd, sizeof(rm_cmd), "rm -rf '%s'", tmp_root);
    assert(system(rm_cmd) == 0);

    puts("PASS npu_m2_e2e_bridge_host (Layers 1-4 E2E: MIL+BLOBFILE->gaokun_aned->Bridge->DualProbe PROMOTED_NPU->libgaokun_cdsprpc ZC IOSurface+apps_std->npu_v68_skel + fallback/kill-switch/quarantine/TSan)");
    return 0;
}
