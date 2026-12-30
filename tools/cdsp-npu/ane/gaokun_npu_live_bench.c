/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * gaokun-npu-live-bench: Real macOS End-to-End CoreML MIL + IOSurface Zero-Copy
 * Benchmark & Verification Runner for SC8280XP Hexagon v68 CDSP0 (GaokunCdsp).
 *
 * Exercises the full 4-layer stack on real macOS IOSurfaces:
 *   CoreML model.mil + weights/weight.bin (2-layer Transformer FFN)
 *     -> gaokun_aned_core (compile/load + H11ANEIn sel 2 async 3152 B tunnel)
 *     -> gaokun_ane_npu_bridge (IOSurface zero-copy + resident RO weight DMA)
 *     -> gaokun_npu_runtime (MIL compiler + SHA-256 .gknpu cache + 3-pass DualProbe)
 *     -> libgaokun_cdsprpc (IOKit GaokunCdsp + Unsigned PD + apps_std listener)
 *     -> libgaokun_htp_v68_skel.so (Hexagon v68 GKGR VM + FWHT+W8A8 + c31:30 pcycles)
 *
 * Build on macOS:
 *   clang -std=c11 -O2 -Wall -Wextra -Werror \
 *     -I tools/cdsp-npu/ane -I tools/cdsp-npu/dsp \
 *     -I tools/cdsp-npu/host -I tools/cdsp-npu/rpc \
 *     tools/cdsp-npu/ane/gaokun_npu_live_bench.c \
 *     tools/cdsp-npu/ane/gaokun_ane_npu_bridge.c \
 *     tools/cdsp-npu/ane/gaokun_aned_core.c \
 *     tools/cdsp-npu/host/gaokun_npu_runtime.c \
 *     tools/cdsp-npu/host/gaokun_mil_frontend.c \
 *     tools/cdsp-npu/host/gaokun_fastrpc_runner.c \
 *     tools/cdsp-npu/host/gaokun_npu_builder.c \
 *     tools/cdsp-npu/rpc/libgaokun_cdsprpc.c \
 *     tools/cdsp-npu/rpc/gaokun_apps_std_vfs.c \
 *     tools/cdsp-npu/dsp/npu_v68_skel.c \
 *     -framework IOKit -framework CoreFoundation -framework IOSurface \
 *     -pthread -lm -o gaokun-npu-live-bench
 */
#include "gaokun_ane_npu_bridge.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#if defined(__APPLE__)
#include <CoreFoundation/CoreFoundation.h>
#include <IOSurface/IOSurface.h>
#include <mach/mach_time.h>
#else
#error "gaokun_npu_live_bench.c requires macOS (CoreFoundation/IOSurface/IOKit)"
#endif

static const char *kDefaultSkelUri =
    "file:///libgaokun_htp_v68_skel.so?gaokun_htp_v68_skel_invoke&_modver=1.0&_dom=cdsp";

static void usage(const char *prog) {
    fprintf(stderr,
            "Usage: %s [options]\n"
            "  --live                 Run against live GaokunCdsp Hexagon v68 silicon (default)\n"
            "  --self-test            Run offline self-test with real macOS IOSurface + host v68 skel\n"
            "  --preset <NAME>        small (1x32->64), ffn (1x256->1024, default), large (4x256->1024)\n"
            "  --iters <N>            Post-promotion PROMOTED_NPU benchmark iterations (default: 20)\n"
            "  --dsp-dir <DIR>        Sandboxed DSP library dir (default: %s)\n"
            "  --skel <URI>           FastRPC skel URI (default: %s)\n"
            "  --require-root-owned   Enforce root:wheel ownership on dsp-dir\n"
            "  --json                 Emit structured JSON benchmark summary\n"
            "  -h, --help             Show this help\n",
            prog, GK_APPS_STD_DEFAULT_ROOT, kDefaultSkelUri);
}

static uint64_t monotonic_now_ns(void) {
    static mach_timebase_info_data_t tb = {0, 0};
    if (tb.denom == 0) {
        mach_timebase_info(&tb);
    }
    const uint64_t t = mach_absolute_time();
    return (t / tb.denom) * tb.numer + ((t % tb.denom) * tb.numer) / tb.denom;
}

static int cmp_u64(const void *a, const void *b) {
    const uint64_t va = *(const uint64_t *)a;
    const uint64_t vb = *(const uint64_t *)b;
    return (va < vb) ? -1 : ((va > vb) ? 1 : 0);
}

static int cmp_double(const void *a, const void *b) {
    const double va = *(const double *)a;
    const double vb = *(const double *)b;
    return (va < vb) ? -1 : ((va > vb) ? 1 : 0);
}

static float ref_gelu(float x) {
    const float k = 0.7978845608f;
    return 0.5f * x * (1.0f + tanhf(k * (x + 0.044715f * x * x * x)));
}

static void compute_metrics(const float *got, const float *ref, uint32_t n,
                            double *out_cos, double *out_max_abs) {
    double dot = 0.0, na = 0.0, nb = 0.0, max_abs = 0.0;
    for (uint32_t i = 0u; i < n; ++i) {
        const double g = (double)got[i];
        const double r = (double)ref[i];
        const double d = fabs(g - r);
        if (d > max_abs) max_abs = d;
        dot += g * r;
        na += g * g;
        nb += r * r;
    }
    *out_cos = (na > 0.0 && nb > 0.0) ? (dot / (sqrt(na) * sqrt(nb))) : 0.0;
    *out_max_abs = max_abs;
}

static int write_file_all(const char *path, const void *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_NOFOLLOW, 0640);
    if (fd < 0) return 0;
    size_t done = 0u;
    while (done < len) {
        ssize_t w = write(fd, (const uint8_t *)data + done, len - done);
        if (w < 0) {
            if (errno == EINTR) continue;
            (void)close(fd);
            return 0;
        }
        done += (size_t)w;
    }
    return close(fd) == 0 ? 1 : 0;
}

/* =========================================================================
 * Apple MILBlob v2 Writer + 2-Layer Transformer FFN Bundle Generator
 * ========================================================================= */
typedef struct {
    uint8_t *buf;
    uint32_t used;
    uint32_t cap;
    uint32_t count;
} mil_blob_writer_t;

static int mbw_init(mil_blob_writer_t *w, uint32_t cap) {
    w->buf = (uint8_t *)calloc(1u, cap);
    if (!w->buf) return 0;
    w->cap = cap;
    w->used = 64u;
    w->count = 0u;
    uint32_t ver = GK_BLOB_STORAGE_VERSION;
    memcpy(w->buf + 4u, &ver, 4u);
    return 1;
}

static int mbw_append(mil_blob_writer_t *w, uint32_t dtype,
                      const void *data, uint64_t bytes, uint64_t *out_off) {
    const uint32_t off = (w->used + 63u) & ~63u;
    const uint64_t need = (uint64_t)off + 64ULL + bytes;
    if (need > (uint64_t)w->cap) return 0;
    const uint32_t sentinel = GK_BLOB_METADATA_SENTINEL;
    const uint64_t data_off = (uint64_t)off + 64ULL;
    memcpy(w->buf + off + 0u,  &sentinel, 4u);
    memcpy(w->buf + off + 4u,  &dtype,    4u);
    memcpy(w->buf + off + 8u,  &bytes,    8u);
    memcpy(w->buf + off + 16u, &data_off, 8u);
    if (bytes > 0u) memcpy(w->buf + data_off, data, (size_t)bytes);
    w->used = (uint32_t)need;
    w->count++;
    memcpy(w->buf + 0u, &w->count, 4u);
    *out_off = (uint64_t)off;
    return 1;
}

/* =========================================================================
 * Real macOS IOSurface Adapter for gaokun_ane_npu_bridge
 * ========================================================================= */
#define MAX_LIVE_SURFACES 8u

typedef struct {
    IOSurfaceRef ref;
    uint32_t     surface_id;
    size_t       alloc_size;
} live_surf_slot_t;

typedef struct {
    gk_cdsp_session_t *cdsp_sess; /* NULL in --self-test */
    live_surf_slot_t   slots[MAX_LIVE_SURFACES];
    uint32_t           count;
    uint64_t           import_errors;
} live_surf_ctx_t;

typedef struct {
    IOSurfaceRef  ref;
    gk_cdsp_buf_t cdsp_buf;
    int           has_cdsp_buf;
} live_surf_tok_t;

static IOSurfaceRef create_page_aligned_iosurface(size_t min_bytes, size_t *out_alloc_sz) {
    size_t nbytes = (min_bytes < GAOKUN_CDSP_PAGE_ALIGN) ? GAOKUN_CDSP_PAGE_ALIGN : min_bytes;
    nbytes = (nbytes + GAOKUN_CDSP_PAGE_ALIGN - 1u) & ~(size_t)(GAOKUN_CDSP_PAGE_ALIGN - 1u);
    const int bpr = 4096;
    const int height = (int)(nbytes / (size_t)bpr);
    const int bpe = 1;

    CFStringRef keys[3] = { kIOSurfaceWidth, kIOSurfaceHeight, kIOSurfaceBytesPerElement };
    CFTypeRef vals[3] = {
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bpr),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &height),
        CFNumberCreate(kCFAllocatorDefault, kCFNumberIntType, &bpe),
    };
    CFDictionaryRef props = CFDictionaryCreate(
        kCFAllocatorDefault, (const void **)keys, (const void **)vals, 3,
        &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    for (int i = 0; i < 3; ++i) {
        if (vals[i]) CFRelease(vals[i]);
    }
    if (!props) return NULL;

    IOSurfaceRef surf = IOSurfaceCreate(props);
    CFRelease(props);
    if (!surf) return NULL;

    const size_t got = IOSurfaceGetAllocSize(surf);
    if (got < min_bytes || IOSurfaceGetID(surf) == 0u) {
        CFRelease(surf);
        return NULL;
    }
    if (out_alloc_sz) *out_alloc_sz = got;
    return surf;
}

static int live_acquire_surface(void *vctx,
                                uint32_t surface_id,
                                size_t min_bytes,
                                int read_only,
                                gaokun_ane_surface_map_t *out_map) {
    live_surf_ctx_t *sc = (live_surf_ctx_t *)vctx;
    if (!sc || !out_map || surface_id == 0u) return 0;

    IOSurfaceRef ref = NULL;
    for (uint32_t i = 0u; i < sc->count; ++i) {
        if (sc->slots[i].surface_id == surface_id) {
            ref = sc->slots[i].ref;
            break;
        }
    }
    if (!ref) return 0;

    const IOSurfaceLockOptions lock_opt = read_only ? kIOSurfaceLockReadOnly : 0;
    uint32_t seed = 0u;
    if (IOSurfaceLock(ref, lock_opt, &seed) != kIOReturnSuccess) return 0;

    void *base = IOSurfaceGetBaseAddress(ref);
    const size_t alloc_sz = IOSurfaceGetAllocSize(ref);
    if (!base || alloc_sz < min_bytes) {
        (void)IOSurfaceUnlock(ref, lock_opt, NULL);
        return 0;
    }

    live_surf_tok_t *tok = (live_surf_tok_t *)calloc(1u, sizeof(*tok));
    if (!tok) {
        (void)IOSurfaceUnlock(ref, lock_opt, NULL);
        return 0;
    }
    tok->ref = ref;

    memset(out_map, 0, sizeof(*out_map));
    out_map->surface_id = surface_id;
    out_map->seed = seed;
    out_map->cpu_ptr = base;
    out_map->byte_size = alloc_sz;
    out_map->read_only = read_only ? 1 : 0;
    out_map->opaque = tok;

    if (sc->cdsp_sess) {
        const int irc = gk_cdsp_import_iosurface(sc->cdsp_sess, surface_id, seed,
                                                 (uint64_t)alloc_sz, read_only ? 1 : 0,
                                                 &tok->cdsp_buf);
        if (irc == 0) {
            tok->has_cdsp_buf = 1;
            out_map->cdsp_buf_handle = tok->cdsp_buf.buf_handle;
            out_map->cdsp_offset = 0u;
        } else {
            sc->import_errors++;
            if (irc != -EBUSY) {
                fprintf(stderr,
                        "gaokun-npu-live-bench: gk_cdsp_import_iosurface(id=%u ro=%d) failed: %d (%s)\n",
                        surface_id, read_only, irc, strerror(-irc));
            }
        }
    }
    return 1;
}

static void live_release_surface(void *vctx, gaokun_ane_surface_map_t *map) {
    live_surf_ctx_t *sc = (live_surf_ctx_t *)vctx;
    if (!map || !map->opaque) return;
    live_surf_tok_t *tok = (live_surf_tok_t *)map->opaque;
    if (tok->has_cdsp_buf && sc && sc->cdsp_sess) {
        (void)gk_cdsp_unmap_buf(sc->cdsp_sess, &tok->cdsp_buf);
    }
    const IOSurfaceLockOptions lock_opt = map->read_only ? kIOSurfaceLockReadOnly : 0;
    if (tok->ref) {
        (void)IOSurfaceUnlock(tok->ref, lock_opt, NULL);
    }
    free(tok);
    map->opaque = NULL;
}

static void dispatch_async_ffn(gaokun_aned_core_t *core,
                               uint32_t pid,
                               uint64_t prog_handle,
                               uint64_t trans_handle,
                               uint32_t in_sid,
                               uint32_t out_sid,
                               uint64_t now_ns,
                               gaokun_ane_uc_tunnel_resp_t *resp_out) {
    ANEProgramRequestArgs args;
    memset(&args, 0, sizeof(args));
    args.programHandle = prog_handle;
    args.transactionHandle = trans_handle;
    args.requestType = 1u;
    args.qos = 0x21u; /* QOS_CLASS_USER_INTERACTIVE -> TURBO */
    args.numInputs = 1u;
    args.numOutputs = 1u;
    args.surfaceIDs[0] = in_sid;
    args.surfaceIDs[1] = out_sid;
    args.symbolIndices[0] = 0u;
    args.symbolIndices[1] = 0u;

    gaokun_ane_uc_tunnel_req_t treq;
    memset(&treq, 0, sizeof(treq));
    treq.req_id = trans_handle;
    treq.client_pid = pid;
    treq.selector = GAOKUN_ANE_SEL_PROGRAM_CREATE_OR_SEND;
    treq.is_async = 1u;
    treq.struct_in_sz = GAOKUN_ANE_UC_REQ_FULL_BYTES;
    treq.struct_out_cap = GAOKUN_ANE_UC_CALLBACK_BYTES;
    memcpy(treq.struct_in, &args, sizeof(args));

    gaokun_aned_handle_tunnel_req(core, &treq, now_ns, resp_out);
}

int main(int argc, char **argv) {
    int self_test = 0;
    int as_json = 0;
    int require_root = 0;
    uint32_t iters = 20u;
    const char *preset = "ffn";
    const char *dsp_dir = GK_APPS_STD_DEFAULT_ROOT;
    const char *skel_uri = kDefaultSkelUri;

    for (int i = 1; i < argc; ++i) {
        if (strcmp(argv[i], "--live") == 0) {
            self_test = 0;
        } else if (strcmp(argv[i], "--self-test") == 0) {
            self_test = 1;
        } else if (strcmp(argv[i], "--preset") == 0 && i + 1 < argc) {
            preset = argv[++i];
        } else if (strcmp(argv[i], "--iters") == 0 && i + 1 < argc) {
            const char *arg = argv[++i];
            char *endp = NULL;
            errno = 0;
            unsigned long v = strtoul(arg, &endp, 0);
            if (!arg[0] || !endp || *endp != '\0' || errno == ERANGE || v == 0ul || v > 10000ul) {
                fprintf(stderr, "gaokun-npu-live-bench: invalid --iters '%s'\n", arg);
                return 2;
            }
            iters = (uint32_t)v;
        } else if (strcmp(argv[i], "--dsp-dir") == 0 && i + 1 < argc) {
            dsp_dir = argv[++i];
        } else if (strcmp(argv[i], "--skel") == 0 && i + 1 < argc) {
            skel_uri = argv[++i];
        } else if (strcmp(argv[i], "--require-root-owned") == 0) {
            require_root = 1;
        } else if (strcmp(argv[i], "--json") == 0) {
            as_json = 1;
        } else if (strcmp(argv[i], "-h") == 0 || strcmp(argv[i], "--help") == 0) {
            usage(argv[0]);
            return 0;
        } else {
            usage(argv[0]);
            return 2;
        }
    }

    uint32_t S = 1u, D = 256u, H = 1024u;
    if (strcmp(preset, "small") == 0) {
        S = 1u; D = 32u; H = 64u;
    } else if (strcmp(preset, "ffn") == 0) {
        S = 1u; D = 256u; H = 1024u;
    } else if (strcmp(preset, "large") == 0) {
        S = 4u; D = 256u; H = 1024u;
    } else {
        fprintf(stderr, "gaokun-npu-live-bench: unknown --preset '%s' (use small|ffn|large)\n", preset);
        return 2;
    }

    /* 1. Prepare clean temporary model bundle & cache directory (no system() calls) */
    char tmp_tmpl[] = "/tmp/gaokun_npu_bench_XXXXXX";
    char *tmp_root = mkdtemp(tmp_tmpl);
    if (!tmp_root) {
        perror("mkdtemp");
        return 1;
    }

    char cache_dir[512], bypass_path[512], model_dir[512], weights_dir[512];
    char mil_path[640], blob_path[640], cache_file[640];
    snprintf(cache_dir,   sizeof(cache_dir),   "%s/cache",             tmp_root);
    snprintf(bypass_path, sizeof(bypass_path), "%s/gaokun-ane-disabled", tmp_root);
    snprintf(model_dir,   sizeof(model_dir),   "%s/ffn.mlmodelc",      tmp_root);
    snprintf(weights_dir, sizeof(weights_dir), "%s/weights",           model_dir);
    snprintf(mil_path,    sizeof(mil_path),    "%s/model.mil",         model_dir);
    snprintf(blob_path,   sizeof(blob_path),   "%s/weight.bin",        weights_dir);
    cache_file[0] = '\0';

    int exit_code = 1;
    float *ln_g = NULL, *ln_b = NULL, *w1 = NULL, *b1 = NULL, *w2 = NULL, *b2 = NULL;
    uint16_t *w1_f16 = NULL, *w2_f16 = NULL;
    float *x_host = NULL, *y_ref = NULL, *y_got = NULL;
    double *lat_us = NULL;
    uint64_t *pcyc = NULL;
    mil_blob_writer_t bw;
    memset(&bw, 0, sizeof(bw));

    gk_cdsp_session_t *cdsp_sess = NULL;
    int listener_started = 0;
    uint64_t skel_handle = 0ULL;
    gaokun_cdsp_session_init_resp_t pd_resp;
    memset(&pd_resp, 0, sizeof(pd_resp));
    gk_cdsp_skel_caps_t caps;
    memset(&caps, 0, sizeof(caps));
    gaokun_cdsp_info_t cdsp_before, cdsp_after;
    memset(&cdsp_before, 0, sizeof(cdsp_before));
    memset(&cdsp_after, 0, sizeof(cdsp_after));

    IOSurfaceRef in_surf = NULL;
    IOSurfaceRef out_surf = NULL;
    gaokun_aned_core_t core;
    gaokun_ane_npu_bridge_t bridge;
    int bridge_ready = 0;
    uint64_t client_id = 0ULL;
    uint64_t prog_handle = 0ULL;

    if (mkdir(model_dir, 0750) != 0 || mkdir(weights_dir, 0750) != 0) {
        perror("mkdir");
        goto cleanup;
    }

    /* 2. Synthesize deterministic Transformer FFN weights + Apple MILBlob v2 weight.bin */
    ln_g   = (float *)malloc((size_t)D * sizeof(float));
    ln_b   = (float *)malloc((size_t)D * sizeof(float));
    w1     = (float *)malloc((size_t)H * D * sizeof(float));
    b1     = (float *)malloc((size_t)H * sizeof(float));
    w2     = (float *)malloc((size_t)D * H * sizeof(float));
    b2     = (float *)malloc((size_t)D * sizeof(float));
    w1_f16 = (uint16_t *)malloc((size_t)H * D * sizeof(uint16_t));
    w2_f16 = (uint16_t *)malloc((size_t)D * H * sizeof(uint16_t));
    x_host = (float *)malloc((size_t)S * D * sizeof(float));
    y_ref  = (float *)malloc((size_t)S * D * sizeof(float));
    y_got  = (float *)malloc((size_t)S * D * sizeof(float));
    lat_us = (double *)calloc(iters, sizeof(double));
    pcyc   = (uint64_t *)calloc(iters, sizeof(uint64_t));
    if (!ln_g || !ln_b || !w1 || !b1 || !w2 || !b2 || !w1_f16 || !w2_f16 ||
        !x_host || !y_ref || !y_got || !lat_us || !pcyc) {
        fprintf(stderr, "gaokun-npu-live-bench: OOM\n");
        goto cleanup;
    }

    for (uint32_t i = 0u; i < D; ++i) {
        ln_g[i] = 0.85f + 0.002f * (float)(i & 63u);
        ln_b[i] = -0.04f + 0.001f * (float)(i & 63u);
        b2[i] = 0.01f * sinf((float)i * 0.17f);
    }
    const float w_scale = 1.0f / sqrtf((float)D);
    for (uint32_t o = 0u; o < H; ++o) {
        b1[o] = 0.02f * sinf((float)o * 0.13f);
        for (uint32_t i = 0u; i < D; ++i) {
            float v = w_scale * cosf((float)(o * 7u + i * 3u) * 0.19f);
            w1_f16[o * D + i] = gk_f32_to_f16(v);
            w1[o * D + i] = gk_f16_to_f32(w1_f16[o * D + i]);
        }
    }
    const float w2_scale = 1.0f / sqrtf((float)H);
    for (uint32_t o = 0u; o < D; ++o) {
        for (uint32_t i = 0u; i < H; ++i) {
            float v = w2_scale * sinf((float)(o * 5u + i * 11u) * 0.11f);
            w2_f16[o * H + i] = gk_f32_to_f16(v);
            w2[o * H + i] = gk_f16_to_f32(w2_f16[o * H + i]);
        }
    }

    const uint32_t blob_cap = (uint32_t)(2u * (size_t)H * D * 2u + (size_t)(3u * D + H) * 4u + 8192u);
    if (!mbw_init(&bw, blob_cap)) {
        fprintf(stderr, "gaokun-npu-live-bench: blob OOM\n");
        goto cleanup;
    }
    uint64_t off_g = 0, off_b = 0, off_w1 = 0, off_b1 = 0, off_w2 = 0, off_b2 = 0;
    if (!mbw_append(&bw, GK_BLOB_DTYPE_FP32, ln_g,   (uint64_t)D * 4ULL,        &off_g)  ||
        !mbw_append(&bw, GK_BLOB_DTYPE_FP32, ln_b,   (uint64_t)D * 4ULL,        &off_b)  ||
        !mbw_append(&bw, GK_BLOB_DTYPE_FP16, w1_f16, (uint64_t)H * D * 2ULL,    &off_w1) ||
        !mbw_append(&bw, GK_BLOB_DTYPE_FP32, b1,     (uint64_t)H * 4ULL,        &off_b1) ||
        !mbw_append(&bw, GK_BLOB_DTYPE_FP16, w2_f16, (uint64_t)D * H * 2ULL,    &off_w2) ||
        !mbw_append(&bw, GK_BLOB_DTYPE_FP32, b2,     (uint64_t)D * 4ULL,        &off_b2)) {
        fprintf(stderr, "gaokun-npu-live-bench: blob append failed\n");
        goto cleanup;
    }

    char mil_src[4096];
    int mlen = snprintf(mil_src, sizeof(mil_src),
        "program(1.3) {\n"
        "  func main<ios18>(tensor<fp32, [%u, %u]> x) {\n"
        "    tensor<fp32, [%u]> g = const()[val = tensor<fp32, [%u]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [%u]> b = const()[val = tensor<fp32, [%u]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%u, %u]> w1 = const()[val = tensor<fp16, [%u, %u]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [%u]> b1 = const()[val = tensor<fp32, [%u]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%u, %u]> w2 = const()[val = tensor<fp16, [%u, %u]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [%u]> b2 = const()[val = tensor<fp32, [%u]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp32, [%u, %u]> n = layer_norm(x = x, axes = [-1], gamma = g, beta = b, epsilon = 1e-5);\n"
        "    tensor<fp32, [%u, %u]> h1 = linear(x = n, weight = w1, bias = b1);\n"
        "    tensor<fp32, [%u, %u]> a1 = gelu(x = h1);\n"
        "    tensor<fp32, [%u, %u]> h2 = linear(x = a1, weight = w2, bias = b2);\n"
        "    tensor<fp32, [%u, %u]> y = add(x = x, y = h2);\n"
        "  } -> (y);\n"
        "}\n",
        S, D,
        D, D, (unsigned long long)off_g,
        D, D, (unsigned long long)off_b,
        H, D, H, D, (unsigned long long)off_w1,
        H, H, (unsigned long long)off_b1,
        D, H, D, H, (unsigned long long)off_w2,
        D, D, (unsigned long long)off_b2,
        S, D, S, H, S, H, S, D, S, D);
    if (mlen <= 0 || (size_t)mlen >= sizeof(mil_src) ||
        !write_file_all(mil_path, mil_src, (size_t)mlen) ||
        !write_file_all(blob_path, bw.buf, bw.used)) {
        fprintf(stderr, "gaokun-npu-live-bench: failed staging model.mil/weight.bin\n");
        goto cleanup;
    }

    /* Independent analytical FP32 reference for exact cosine & max_abs verification */
    {
        float *norm = (float *)malloc((size_t)D * sizeof(float));
        float *h1   = (float *)malloc((size_t)H * sizeof(float));
        if (!norm || !h1) {
            free(norm); free(h1);
            goto cleanup;
        }
        for (uint32_t s = 0u; s < S; ++s) {
            float mean = 0.0f, var = 0.0f;
            for (uint32_t i = 0u; i < D; ++i) {
                x_host[s * D + i] = 0.65f * sinf((float)(s * 31u + i) * 0.29f) - 0.12f;
                mean += x_host[s * D + i];
            }
            mean /= (float)D;
            for (uint32_t i = 0u; i < D; ++i) {
                float d = x_host[s * D + i] - mean;
                var += d * d;
            }
            float inv = 1.0f / sqrtf(var / (float)D + 1e-5f);
            for (uint32_t i = 0u; i < D; ++i) {
                norm[i] = (x_host[s * D + i] - mean) * inv * ln_g[i] + ln_b[i];
            }
            for (uint32_t o = 0u; o < H; ++o) {
                float acc = b1[o];
                for (uint32_t i = 0u; i < D; ++i) acc += norm[i] * w1[o * D + i];
                h1[o] = ref_gelu(acc);
            }
            for (uint32_t o = 0u; o < D; ++o) {
                float acc = b2[o];
                for (uint32_t i = 0u; i < H; ++i) acc += h1[i] * w2[o * H + i];
                y_ref[s * D + o] = x_host[s * D + o] + acc;
            }
        }
        free(norm);
        free(h1);
    }

    /* 3. Create real 16 KiB-aligned macOS IOSurfaces for zero-copy input & output */
    const size_t tensor_bytes = (size_t)S * D * sizeof(float);
    size_t in_alloc = 0u, out_alloc = 0u;
    in_surf  = create_page_aligned_iosurface(tensor_bytes, &in_alloc);
    out_surf = create_page_aligned_iosurface(tensor_bytes, &out_alloc);
    if (!in_surf || !out_surf) {
        fprintf(stderr, "gaokun-npu-live-bench: IOSurfaceCreate failed\n");
        goto cleanup;
    }

    if (IOSurfaceLock(in_surf, 0, NULL) != kIOReturnSuccess) goto cleanup;
    memcpy(IOSurfaceGetBaseAddress(in_surf), x_host, tensor_bytes);
    (void)IOSurfaceUnlock(in_surf, 0, NULL);

    if (IOSurfaceLock(out_surf, 0, NULL) != kIOReturnSuccess) goto cleanup;
    memset(IOSurfaceGetBaseAddress(out_surf), 0, out_alloc);
    (void)IOSurfaceUnlock(out_surf, 0, NULL);

    const uint32_t in_sid = IOSurfaceGetID(in_surf);
    const uint32_t out_sid = IOSurfaceGetID(out_surf);

    /* 4. Open live GaokunCdsp (or bind local host skel in --self-test) */
    if (!self_test) {
        gk_cdsp_open_opts_t open_opts;
        memset(&open_opts, 0, sizeof(open_opts));
        open_opts.dsp_dir = dsp_dir;
        open_opts.require_root_owned = require_root;
        int orc = gk_cdsp_open(&open_opts, &cdsp_sess);
        if (orc != 0 || !cdsp_sess) {
            fprintf(stderr, "gaokun-npu-live-bench: gk_cdsp_open failed: %d (%s)\n",
                    orc, strerror(-orc));
            goto cleanup;
        }
        (void)gk_cdsp_get_info(cdsp_sess, &cdsp_before);

        int irc = gk_cdsp_init_unsigned_pd(cdsp_sess, GK_CDSP_DEFAULT_SHELL, &pd_resp);
        if (irc != 0) {
            fprintf(stderr, "gaokun-npu-live-bench: gk_cdsp_init_unsigned_pd failed: %d (%s)\n",
                    irc, strerror(-irc));
            goto cleanup;
        }
        int lrc = gk_cdsp_listener_start(cdsp_sess);
        if (lrc != 0) {
            fprintf(stderr, "gaokun-npu-live-bench: gk_cdsp_listener_start failed: %d (%s)\n",
                    lrc, strerror(-lrc));
            goto cleanup;
        }
        listener_started = 1;

        char dlerr[256];
        memset(dlerr, 0, sizeof(dlerr));
        int hrc = gk_remote_handle64_open(cdsp_sess, skel_uri, &skel_handle, dlerr, sizeof(dlerr));
        if (hrc != 0 || skel_handle == 0ULL) {
            fprintf(stderr, "gaokun-npu-live-bench: remote_handle64_open(%s) failed: %d (%s) dlerr='%s'\n",
                    skel_uri, hrc, strerror(-hrc), dlerr);
            goto cleanup;
        }
        int32_t caps_rv = 0;
        int crc = gk_cdsp_skel_get_caps(cdsp_sess, skel_handle, &caps, &caps_rv);
        if (crc != 0) {
            fprintf(stderr, "gaokun-npu-live-bench: GET_CAPS failed: %d (dsp_rv=%d)\n", crc, caps_rv);
            goto cleanup;
        }
    } else {
        gk_frpc_client_t local_c = { gk_frpc_local_invoke, NULL };
        gk_frpc_caps_t lcaps;
        if (gk_frpc_run_get_caps(&local_c, &lcaps) == GK_AEE_SUCCESS) {
            caps.arch_version = lcaps.arch_version;
            caps.hvx_width_bytes = lcaps.hvx_width_bytes;
            caps.hvx_threads = lcaps.hvx_threads;
            caps.hmx_supported = lcaps.hmx_supported;
            caps.vtcm_scratch_bytes = lcaps.vtcm_scratch_bytes;
            caps.pcycles_now = lcaps.pcycles_now;
        }
    }

    /* 5. Wire gaokun_aned_core + gaokun_ane_npu_bridge */
    live_surf_ctx_t surf_ctx;
    memset(&surf_ctx, 0, sizeof(surf_ctx));
    surf_ctx.cdsp_sess = cdsp_sess;
    surf_ctx.slots[0] = (live_surf_slot_t){ in_surf, in_sid, in_alloc };
    surf_ctx.slots[1] = (live_surf_slot_t){ out_surf, out_sid, out_alloc };
    surf_ctx.count = 2u;

    gaokun_aned_config_t aned_cfg;
    memset(&aned_cfg, 0, sizeof(aned_cfg));
    aned_cfg.bypass_flag_path = bypass_path;
    aned_cfg.cache_dir = cache_dir;
    aned_cfg.idle_reap_ns = 60ULL * 1000000000ULL;
    if (!gaokun_aned_core_init(&core, &aned_cfg)) {
        fprintf(stderr, "gaokun-npu-live-bench: gaokun_aned_core_init failed\n");
        goto cleanup;
    }
    gaokun_aned_disable_self_ane_routing(&core);

    gk_frpc_client_t local_client = { gk_frpc_local_invoke, NULL };
    gaokun_ane_bridge_config_t bcfg;
    memset(&bcfg, 0, sizeof(bcfg));
    bcfg.core = &core;
    bcfg.cdsp_sess = cdsp_sess;
    bcfg.skel_handle = skel_handle;
    bcfg.rpc_timeout_ms = 5000u;
    bcfg.custom_client = self_test ? &local_client : NULL;
    bcfg.surface_ops.ctx = &surf_ctx;
    bcfg.surface_ops.acquire_surface = live_acquire_surface;
    bcfg.surface_ops.release_surface = live_release_surface;
    bcfg.persist_probe_state = 1;
    if (!gaokun_ane_bridge_init(&bridge, &bcfg)) {
        fprintf(stderr, "gaokun-npu-live-bench: gaokun_ane_bridge_init failed\n");
        goto cleanup;
    }
    bridge_ready = 1;
    gaokun_ane_bridge_attach_core(&bridge, &core);

    /* 6. Compile & Load CoreML model.mil + weights/weight.bin */
    client_id = gaokun_aned_alloc_client_id(&core);
    const uint32_t my_pid = (uint32_t)getpid();
    const uint64_t t_comp0 = monotonic_now_ns();
    gaokun_aned_result_t load_res;
    gaokun_aned_load(&core, client_id, my_pid, model_dir, "live_ffn_bench", 0x21u, t_comp0, &load_res);
    const double compile_ms = (double)(monotonic_now_ns() - t_comp0) / 1e6;
    if (!load_res.ok) {
        fprintf(stderr, "gaokun-npu-live-bench: compile/load failed (ane_err=%d detail='%s')\n",
                load_res.ane_err_code, load_res.detail);
        goto cleanup;
    }
    prog_handle = load_res.program_handle;
    (void)gaokun_aned_cache_file_path(&core, "live_ffn_bench", cache_file, sizeof(cache_file));

    /* 7. Execute 3-Pass DualProbe -> PROMOTED_NPU */
    double probe_us[3] = {0.0, 0.0, 0.0};
    for (uint32_t pass = 1u; pass <= 3u; ++pass) {
        const uint64_t t0 = monotonic_now_ns();
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_ffn(&core, my_pid, prog_handle, 0x100ULL + pass, in_sid, out_sid, t0, &resp);
        probe_us[pass - 1u] = (double)(monotonic_now_ns() - t0) / 1e3;
        if (resp.kr != GAOKUN_ANE_KR_SUCCESS || resp.send_async != 1u ||
            resp.async_status != GAOKUN_ANE_KR_SUCCESS) {
            fprintf(stderr, "gaokun-npu-live-bench: DualProbe pass %u failed (kr=0x%x async=%d)\n",
                    pass, (unsigned)resp.kr, resp.async_status);
            goto cleanup;
        }
    }

    gaokun_ane_bridge_prog_status_t pst_after_probe;
    if (!gaokun_ane_bridge_query_program(&bridge, prog_handle, &pst_after_probe)) {
        fprintf(stderr, "gaokun-npu-live-bench: query_program failed after probe\n");
        goto cleanup;
    }

    /* 8. Benchmark `iters` post-promotion fast-path inferences */
    for (uint32_t k = 0u; k < iters; ++k) {
        const uint64_t t0 = monotonic_now_ns();
        gaokun_ane_uc_tunnel_resp_t resp;
        dispatch_async_ffn(&core, my_pid, prog_handle, 0x200ULL + k, in_sid, out_sid, t0, &resp);
        lat_us[k] = (double)(monotonic_now_ns() - t0) / 1e3;
        if (resp.kr != GAOKUN_ANE_KR_SUCCESS || resp.send_async != 1u ||
            resp.async_status != GAOKUN_ANE_KR_SUCCESS) {
            fprintf(stderr, "gaokun-npu-live-bench: iter %u failed (kr=0x%x async=%d)\n",
                    k, (unsigned)resp.kr, resp.async_status);
            goto cleanup;
        }
        gaokun_ane_bridge_prog_status_t cur_st;
        if (gaokun_ane_bridge_query_program(&bridge, prog_handle, &cur_st)) {
            pcyc[k] = cur_st.last_total_pcycles;
        }
    }

    if (IOSurfaceLock(out_surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) goto cleanup;
    memcpy(y_got, IOSurfaceGetBaseAddress(out_surf), tensor_bytes);
    (void)IOSurfaceUnlock(out_surf, kIOSurfaceLockReadOnly, NULL);

    double cos_sim = 0.0, max_abs = 0.0;
    compute_metrics(y_got, y_ref, S * D, &cos_sim, &max_abs);

    gaokun_ane_bridge_prog_status_t pst_final;
    gaokun_ane_bridge_stats_t bstats;
    (void)gaokun_ane_bridge_query_program(&bridge, prog_handle, &pst_final);
    gaokun_ane_bridge_get_stats(&bridge, &bstats);
    if (cdsp_sess) (void)gk_cdsp_get_info(cdsp_sess, &cdsp_after);

    double lat_sum = 0.0;
    uint64_t pcyc_sum = 0ULL;
    for (uint32_t k = 0u; k < iters; ++k) {
        lat_sum += lat_us[k];
        pcyc_sum += pcyc[k];
    }
    qsort(lat_us, iters, sizeof(double), cmp_double);
    qsort(pcyc, iters, sizeof(uint64_t), cmp_u64);
    const double lat_min = lat_us[0];
    const double lat_med = lat_us[iters / 2u];
    const double lat_mean = lat_sum / (double)iters;
    const double lat_p95 = lat_us[(iters * 95u) / 100u < iters ? (iters * 95u) / 100u : iters - 1u];
    const uint64_t pcyc_med = pcyc[iters / 2u];
    const uint64_t pcyc_mean = pcyc_sum / (uint64_t)iters;

    const int promoted_ok = (pst_after_probe.probe_state == GK_PROBE_PROMOTED_NPU &&
                             pst_final.probe_state == GK_PROBE_PROMOTED_NPU &&
                             pst_final.ref_calls == 3u &&
                             pst_final.npu_fast_calls == (uint64_t)iters);
    const int accuracy_ok = (cos_sim >= 0.995);
    const int zc_ok = self_test ? 1 : (bstats.zero_copy_buf_hits > 0u);
    const int all_ok = promoted_ok && accuracy_ok && zc_ok;

    if (as_json) {
        printf("{\"ok\":%s,\"mode\":\"%s\",\"preset\":\"%s\",\"shape\":[%u,%u,%u],"
               "\"arch\":%u,\"hvx_threads\":%u,\"hmx\":%u,\"cb_reg\":%u,\"sid\":%u,"
               "\"compile_ms\":%.3f,\"probe_us\":[%.1f,%.1f,%.1f],"
               "\"probe_state\":%u,\"active_tier\":%u,\"ref_calls\":%" PRIu64 ","
               "\"npu_fast_calls\":%" PRIu64 ",\"iters\":%u,"
               "\"lat_us\":{\"min\":%.1f,\"median\":%.1f,\"mean\":%.1f,\"p95\":%.1f},"
               "\"pcycles\":{\"median\":%" PRIu64 ",\"mean\":%" PRIu64 "},"
               "\"cosine\":%.6f,\"max_abs_err\":%.6f,"
               "\"zero_copy_buf_hits\":%" PRIu64 ",\"dma_resident_stages\":%" PRIu64 ","
               "\"dma_dynamic_bounces\":%" PRIu64 ",\"iosurface_hits_delta\":%" PRIu64 "}\n",
               all_ok ? "true" : "false", self_test ? "self-test" : "live", preset, S, D, H,
               caps.arch_version, caps.hvx_threads, caps.hmx_supported, pd_resp.cb_reg, pd_resp.sid,
               compile_ms, probe_us[0], probe_us[1], probe_us[2],
               pst_final.probe_state, pst_final.active_tier, pst_final.ref_calls,
               pst_final.npu_fast_calls, iters,
               lat_min, lat_med, lat_mean, lat_p95,
               pcyc_med, pcyc_mean,
               cos_sim, max_abs,
               bstats.zero_copy_buf_hits, bstats.dma_resident_stages,
               bstats.dma_dynamic_bounces,
               (cdsp_after.iosurface_hits >= cdsp_before.iosurface_hits)
                   ? (cdsp_after.iosurface_hits - cdsp_before.iosurface_hits) : 0ULL);
    } else {
        printf("NPU_BENCH %s mode=%s preset=%s shape=%ux%u->%u arch=0x%x hvx=%u hmx=%u "
               "cb_reg=%u sid=0x%04x compile=%.2fms probe_state=%u(tier=%u) "
               "ref=%" PRIu64 " fast=%" PRIu64 "/%u "
               "lat_us(min/med/mean/p95)=%.1f/%.1f/%.1f/%.1f "
               "pcycles(med/mean)=%" PRIu64 "/%" PRIu64 " "
               "cosine=%.6f max_abs=%.6f zc_hits=%" PRIu64 " dma_res=%" PRIu64 " dma_bnc=%" PRIu64 "\n",
               all_ok ? "PASS" : "FAIL", self_test ? "self-test" : "live", preset, S, D, H,
               caps.arch_version, caps.hvx_threads, caps.hmx_supported,
               pd_resp.cb_reg, pd_resp.sid, compile_ms,
               pst_final.probe_state, pst_final.active_tier,
               pst_final.ref_calls, pst_final.npu_fast_calls, iters,
               lat_min, lat_med, lat_mean, lat_p95,
               pcyc_med, pcyc_mean,
               cos_sim, max_abs,
               bstats.zero_copy_buf_hits, bstats.dma_resident_stages, bstats.dma_dynamic_bounces);
    }

    exit_code = all_ok ? 0 : 1;

cleanup:
    if (prog_handle != 0ULL) {
        gaokun_aned_result_t ures;
        gaokun_aned_unload(&core, client_id, prog_handle, &ures);
        if (bridge_ready) gaokun_ane_bridge_sync_slots(&bridge);
    }
    if (bridge_ready) gaokun_ane_bridge_destroy(&bridge);
    if (skel_handle != 0ULL && cdsp_sess) (void)gk_remote_handle64_close(cdsp_sess, skel_handle);
    if (listener_started && cdsp_sess) gk_cdsp_listener_stop(cdsp_sess);
    if (cdsp_sess) gk_cdsp_close(cdsp_sess);
    if (out_surf) CFRelease(out_surf);
    if (in_surf) CFRelease(in_surf);

    free(pcyc);
    free(lat_us);
    free(y_got);
    free(y_ref);
    free(x_host);
    free(w2_f16);
    free(w1_f16);
    free(b2);
    free(w2);
    free(b1);
    free(w1);
    free(ln_b);
    free(ln_g);
    free(bw.buf);

    if (cache_file[0]) (void)unlink(cache_file);
    (void)unlink(blob_path);
    (void)unlink(mil_path);
    (void)rmdir(weights_dir);
    (void)rmdir(model_dir);
    (void)rmdir(cache_dir);
    (void)rmdir(tmp_root);
    return exit_code;
}
