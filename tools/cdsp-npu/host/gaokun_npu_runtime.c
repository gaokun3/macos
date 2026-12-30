/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Unified L2 NPU Runtime: Dual-Tier MIL Compiler Driver, FIPS 180-4 SHA-256
 * Persistent `.gknpu` Disk Cache, and Stateful 3-Pass DualProbe Gate. */
#include "gaokun_npu_runtime.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

/* -------------------------------------------------------------------------
 * 1. Self-Contained FIPS 180-4 SHA-256 (Zero OpenSSL / CommonCrypto Deps)
 * ------------------------------------------------------------------------- */
typedef struct {
    uint32_t state[8];
    uint64_t bitcount;
    uint8_t  buf[64];
    uint32_t buflen;
} gk_sha256_ctx_t;

static const uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u,
    0x3956c25bu, 0x59f111f1u, 0x923f82a4u, 0xab1c5ed5u,
    0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u,
    0xe49b69c1u, 0xefbe4786u, 0x0fc19dc6u, 0x240ca1ccu,
    0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u,
    0xc6e00bf3u, 0xd5a79147u, 0x06ca6351u, 0x14292967u,
    0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u,
    0xa2bfe8a1u, 0xa81a664bu, 0xc24b8b70u, 0xc76c51a3u,
    0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u,
    0x391c0cb3u, 0x4ed8aa4au, 0x5b9cca4fu, 0x682e6ff3u,
    0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u,
};

static inline uint32_t sha_rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32u - n));
}

static void sha256_compress(gk_sha256_ctx_t *ctx, const uint8_t block[64]) {
    uint32_t w[64];
    for (uint32_t i = 0u; i < 16u; ++i) {
        w[i] = ((uint32_t)block[i * 4u] << 24) |
               ((uint32_t)block[i * 4u + 1u] << 16) |
               ((uint32_t)block[i * 4u + 2u] << 8) |
               ((uint32_t)block[i * 4u + 3u]);
    }
    for (uint32_t i = 16u; i < 64u; ++i) {
        uint32_t s0 = sha_rotr(w[i - 15u], 7u) ^ sha_rotr(w[i - 15u], 18u) ^ (w[i - 15u] >> 3);
        uint32_t s1 = sha_rotr(w[i - 2u], 17u) ^ sha_rotr(w[i - 2u], 19u) ^ (w[i - 2u] >> 10);
        w[i] = w[i - 16u] + s0 + w[i - 7u] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];
    for (uint32_t i = 0u; i < 64u; ++i) {
        uint32_t S1 = sha_rotr(e, 6u) ^ sha_rotr(e, 11u) ^ sha_rotr(e, 25u);
        uint32_t ch = (e & f) ^ ((~e) & g);
        uint32_t t1 = h + S1 + ch + kSha256K[i] + w[i];
        uint32_t S0 = sha_rotr(a, 2u) ^ sha_rotr(a, 13u) ^ sha_rotr(a, 22u);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t t2 = S0 + maj;
        h = g; g = f; f = e; e = d + t1;
        d = c; c = b; b = a; a = t1 + t2;
    }
    ctx->state[0] += a; ctx->state[1] += b; ctx->state[2] += c; ctx->state[3] += d;
    ctx->state[4] += e; ctx->state[5] += f; ctx->state[6] += g; ctx->state[7] += h;
}

static void sha256_init(gk_sha256_ctx_t *ctx) {
    ctx->state[0] = 0x6a09e667u; ctx->state[1] = 0xbb67ae85u;
    ctx->state[2] = 0x3c6ef372u; ctx->state[3] = 0xa54ff53au;
    ctx->state[4] = 0x510e527fu; ctx->state[5] = 0x9b05688cu;
    ctx->state[6] = 0x1f83d9abu; ctx->state[7] = 0x5be0cd19u;
    ctx->bitcount = 0ULL;
    ctx->buflen = 0u;
}

static void sha256_update(gk_sha256_ctx_t *ctx, const uint8_t *data, size_t len) {
    if (!data || len == 0u) return;
    ctx->bitcount += (uint64_t)len * 8ULL;
    size_t off = 0u;
    if (ctx->buflen > 0u) {
        size_t take = 64u - ctx->buflen;
        if (take > len) take = len;
        memcpy(ctx->buf + ctx->buflen, data, take);
        ctx->buflen += (uint32_t)take;
        off += take;
        if (ctx->buflen == 64u) {
            sha256_compress(ctx, ctx->buf);
            ctx->buflen = 0u;
        }
    }
    while (off + 64u <= len) {
        sha256_compress(ctx, data + off);
        off += 64u;
    }
    if (off < len) {
        size_t rem = len - off;
        memcpy(ctx->buf, data + off, rem);
        ctx->buflen = (uint32_t)rem;
    }
}

static void sha256_final(gk_sha256_ctx_t *ctx, uint8_t out[32]) {
    ctx->buf[ctx->buflen++] = 0x80u;
    if (ctx->buflen > 56u) {
        memset(ctx->buf + ctx->buflen, 0, 64u - ctx->buflen);
        sha256_compress(ctx, ctx->buf);
        ctx->buflen = 0u;
    }
    memset(ctx->buf + ctx->buflen, 0, 56u - ctx->buflen);
    for (uint32_t i = 0u; i < 8u; ++i) {
        ctx->buf[56u + i] = (uint8_t)((ctx->bitcount >> (56u - i * 8u)) & 0xFFu);
    }
    sha256_compress(ctx, ctx->buf);
    for (uint32_t i = 0u; i < 8u; ++i) {
        out[i * 4u]      = (uint8_t)((ctx->state[i] >> 24) & 0xFFu);
        out[i * 4u + 1u] = (uint8_t)((ctx->state[i] >> 16) & 0xFFu);
        out[i * 4u + 2u] = (uint8_t)((ctx->state[i] >> 8) & 0xFFu);
        out[i * 4u + 3u] = (uint8_t)(ctx->state[i] & 0xFFu);
    }
}

void gk_npu_sha256(const uint8_t *data, size_t len, uint8_t out_hash[32]) {
    gk_sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, out_hash);
}

static void sha256_u32_le(gk_sha256_ctx_t *ctx, uint32_t v) {
    uint8_t b[4] = {
        (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8) & 0xFFu),
        (uint8_t)((v >> 16) & 0xFFu), (uint8_t)((v >> 24) & 0xFFu),
    };
    sha256_update(ctx, b, 4u);
}

void gk_npu_sha256_model(const char *mil_src, uint32_t mil_len,
                         const uint8_t *blob_data, uint32_t blob_bytes,
                         uint8_t out_hash[32]) {
    gk_sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_u32_le(&ctx, GK_NPU_CACHE_ABI_VERSION);
    sha256_u32_le(&ctx, GAOKUN_NPU_GRAPH_VERSION);
    sha256_u32_le(&ctx, mil_len);
    if (mil_src && mil_len > 0u) sha256_update(&ctx, (const uint8_t *)mil_src, mil_len);
    sha256_u32_le(&ctx, blob_bytes);
    if (blob_data && blob_bytes > 0u) sha256_update(&ctx, blob_data, blob_bytes);
    sha256_final(&ctx, out_hash);
}

static int ct_memeq32(const uint8_t a[32], const uint8_t b[32]) {
    uint8_t diff = 0u;
    for (uint32_t i = 0u; i < 32u; ++i) diff |= (uint8_t)(a[i] ^ b[i]);
    return diff == 0u;
}

static int kill_switch_active(const char *path) {
    return (path && path[0] != '\0' && access(path, F_OK) == 0);
}

static void copy_kill_switch(char dst[GK_NPU_KILL_SWITCH_MAX], const gk_npu_runtime_opts_t *opts) {
    dst[0] = '\0';
    if (!opts || !opts->kill_switch_path || opts->kill_switch_path[0] == '\0') return;
    size_t n = strlen(opts->kill_switch_path);
    if (n >= GK_NPU_KILL_SWITCH_MAX) n = GK_NPU_KILL_SWITCH_MAX - 1u;
    memcpy(dst, opts->kill_switch_path, n);
    dst[n] = '\0';
}

/* -------------------------------------------------------------------------
 * 2. Dual-Tier Compilation (HMX FWHT+W8A8 + HVX/CPU Reference)
 * ------------------------------------------------------------------------- */
static int compile_one_tier(const char *mil_src, uint32_t mil_len,
                            const uint8_t *blob_data, uint32_t blob_bytes,
                            const gk_npu_runtime_opts_t *opts,
                            int use_hmx_fwht,
                            uint8_t **plan_out, uint32_t *plan_bytes_out,
                            uint8_t **weights_out, uint32_t *weight_bytes_out,
                            gk_mil_compile_result_t *res_out,
                            int *mil_rc_out) {
    uint64_t w_cap = (uint64_t)blob_bytes * 2ULL + 65536ULL;
    uint64_t p_cap = (uint64_t)mil_len * 4ULL + 16384ULL;
    if (w_cap > GK_NPU_CACHE_MAX_BYTES) w_cap = GK_NPU_CACHE_MAX_BYTES;
    if (p_cap > GK_NPU_CACHE_MAX_BYTES) p_cap = GK_NPU_CACHE_MAX_BYTES;

    gk_mil_compile_opts_t mopts;
    mopts.vtcm_align = opts ? opts->vtcm_align : 0u;
    mopts.vtcm_budget = opts ? opts->vtcm_budget : 0u;
    mopts.use_hmx_fwht = use_hmx_fwht;

    for (int attempt = 0; attempt < 3; ++attempt) {
        uint8_t *wbuf = (uint8_t *)calloc(1u, (size_t)w_cap);
        uint8_t *pbuf = (uint8_t *)calloc(1u, (size_t)p_cap);
        if (!wbuf || !pbuf) {
            free(wbuf);
            free(pbuf);
            return GK_RT_ERR_NOMEM;
        }
        int mrc = gk_mil_compile(mil_src, mil_len, blob_data, blob_bytes, &mopts,
                                 wbuf, (uint32_t)w_cap, pbuf, (uint32_t)p_cap, res_out);
        if (mil_rc_out) *mil_rc_out = mrc;
        if (mrc == GK_MIL_OK) {
            /* Shrink to exact used capacity (at least 64 B for weight buffer so EXT_BUF[0] is valid) */
            const uint32_t p_used = res_out->plan_bytes;
            const uint32_t w_used = res_out->weight_bytes_used ? res_out->weight_bytes_used : 64u;
            uint8_t *p_exact = (uint8_t *)malloc(p_used);
            uint8_t *w_exact = (uint8_t *)calloc(1u, w_used);
            if (!p_exact || !w_exact) {
                free(p_exact); free(w_exact); free(wbuf); free(pbuf);
                return GK_RT_ERR_NOMEM;
            }
            memcpy(p_exact, pbuf, p_used);
            if (res_out->weight_bytes_used > 0u) memcpy(w_exact, wbuf, res_out->weight_bytes_used);
            free(wbuf);
            free(pbuf);
            *plan_out = p_exact;
            *plan_bytes_out = p_used;
            *weights_out = w_exact;
            *weight_bytes_out = w_used;
            return GK_RT_OK;
        }
        free(wbuf);
        free(pbuf);
        if (mrc != GK_MIL_ERR_BUF_SMALL) return GK_RT_ERR_COMPILE;
        if (w_cap < GK_NPU_CACHE_MAX_BYTES) w_cap = (w_cap * 2ULL <= GK_NPU_CACHE_MAX_BYTES) ? (w_cap * 2ULL) : GK_NPU_CACHE_MAX_BYTES;
        if (p_cap < GK_NPU_CACHE_MAX_BYTES) p_cap = (p_cap * 2ULL <= GK_NPU_CACHE_MAX_BYTES) ? (p_cap * 2ULL) : GK_NPU_CACHE_MAX_BYTES;
    }
    return GK_RT_ERR_COMPILE;
}

int gk_npu_runtime_compile_mil(const char *mil_src,
                               uint32_t mil_len,
                               const uint8_t *blob_data,
                               uint32_t blob_bytes,
                               const gk_npu_runtime_opts_t *opts,
                               gk_npu_program_t **prog_out,
                               int *mil_rc_out,
                               char err_detail_out[GK_MIL_MAX_NAME]) {
    if (mil_rc_out) *mil_rc_out = GK_MIL_OK;
    if (err_detail_out) err_detail_out[0] = '\0';
    if (!mil_src || !prog_out) return GK_RT_ERR_NULL;
    *prog_out = NULL;
    if (opts && kill_switch_active(opts->kill_switch_path)) return GK_RT_ERR_DISABLED;

    gk_npu_program_t *prog = (gk_npu_program_t *)calloc(1u, sizeof(*prog));
    if (!prog) return GK_RT_ERR_NOMEM;
    copy_kill_switch(prog->kill_switch_path, opts);
    gk_npu_sha256_model(mil_src, mil_len, blob_data, blob_bytes, prog->model_sha256);

    gk_mil_compile_result_t hmx_res, hvx_res;
    memset(&hmx_res, 0, sizeof(hmx_res));
    memset(&hvx_res, 0, sizeof(hvx_res));
    int mrc = GK_MIL_OK;
    int rc = compile_one_tier(mil_src, mil_len, blob_data, blob_bytes, opts, 1,
                              &prog->hmx_plan, &prog->hmx_plan_bytes,
                              &prog->hmx_weights, &prog->hmx_weight_bytes,
                              &hmx_res, &mrc);
    if (rc != GK_RT_OK) {
        if (mil_rc_out) *mil_rc_out = mrc;
        if (err_detail_out) memcpy(err_detail_out, hmx_res.err_detail, GK_MIL_MAX_NAME);
        gk_npu_program_destroy(prog);
        return rc;
    }

    rc = compile_one_tier(mil_src, mil_len, blob_data, blob_bytes, opts, 0,
                          &prog->hvx_plan, &prog->hvx_plan_bytes,
                          &prog->hvx_weights, &prog->hvx_weight_bytes,
                          &hvx_res, &mrc);
    if (rc != GK_RT_OK) {
        if (mil_rc_out) *mil_rc_out = mrc;
        if (err_detail_out) memcpy(err_detail_out, hvx_res.err_detail, GK_MIL_MAX_NAME);
        gk_npu_program_destroy(prog);
        return rc;
    }

    if (hmx_res.n_inputs != hvx_res.n_inputs || hmx_res.n_outputs != hvx_res.n_outputs ||
        1u + hmx_res.n_inputs + hmx_res.n_outputs > GK_FRPC_MAX_EXT_BUFS ||
        (hmx_res.n_inputs > 0u &&
         memcmp(hmx_res.inputs, hvx_res.inputs, hmx_res.n_inputs * sizeof(gk_mil_io_desc_t)) != 0) ||
        (hmx_res.n_outputs > 0u &&
         memcmp(hmx_res.outputs, hvx_res.outputs, hmx_res.n_outputs * sizeof(gk_mil_io_desc_t)) != 0)) {
        if (1u + hmx_res.n_inputs + hmx_res.n_outputs > GK_FRPC_MAX_EXT_BUFS) {
            if (mil_rc_out) *mil_rc_out = GK_MIL_ERR_LIMIT;
            if (err_detail_out) {
                const char *msg = "ext_buf_limit";
                memcpy(err_detail_out, msg, strlen(msg) + 1u);
            }
        }
        gk_npu_program_destroy(prog);
        return GK_RT_ERR_COMPILE;
    }
    prog->n_inputs = hmx_res.n_inputs;
    prog->n_outputs = hmx_res.n_outputs;
    memcpy(prog->inputs, hmx_res.inputs, sizeof(prog->inputs));
    memcpy(prog->outputs, hmx_res.outputs, sizeof(prog->outputs));
    prog->hmx_vtcm_bytes = hmx_res.build_stats.vtcm_arena_bytes;
    prog->hvx_vtcm_bytes = hvx_res.build_stats.vtcm_arena_bytes;
    gk_dual_probe_init(&prog->probe);

    *prog_out = prog;
    return GK_RT_OK;
}

void gk_npu_program_destroy(gk_npu_program_t *prog) {
    if (!prog) return;
    free(prog->hmx_plan);
    free(prog->hmx_weights);
    free(prog->hvx_plan);
    free(prog->hvx_weights);
    free(prog);
}

/* -------------------------------------------------------------------------
 * 3. Atomic Integrity-Verified `.gknpu` Disk Cache Save & Load
 * ------------------------------------------------------------------------- */
static int write_all_fd(int fd, const uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = write(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (n == 0) return 0;
        off += (size_t)n;
    }
    return 1;
}

static int read_all_fd(int fd, uint8_t *buf, size_t len) {
    size_t off = 0u;
    while (off < len) {
        ssize_t n = read(fd, buf + off, len - off);
        if (n < 0) {
            if (errno == EINTR) continue;
            return 0;
        }
        if (n == 0) return 0;
        off += (size_t)n;
    }
    return 1;
}

int gk_npu_cache_save(const gk_npu_program_t *prog, const char *cache_path) {
    if (!prog || !cache_path || cache_path[0] == '\0') return GK_RT_ERR_NULL;
    if (!prog->hmx_plan || !prog->hmx_weights || !prog->hvx_plan || !prog->hvx_weights)
        return GK_RT_ERR_ARG;

    const uint64_t io_bytes = (uint64_t)(prog->n_inputs + prog->n_outputs) * sizeof(gk_mil_io_desc_t);
    const uint64_t total64 = (uint64_t)sizeof(gk_npu_cache_hdr_t) + io_bytes +
                             (uint64_t)prog->hmx_plan_bytes + (uint64_t)prog->hmx_weight_bytes +
                             (uint64_t)prog->hvx_plan_bytes + (uint64_t)prog->hvx_weight_bytes;
    if (total64 > GK_NPU_CACHE_MAX_BYTES) return GK_RT_ERR_IO;

    uint8_t *blob = (uint8_t *)malloc((size_t)total64);
    if (!blob) return GK_RT_ERR_NOMEM;

    gk_npu_cache_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = GK_NPU_CACHE_MAGIC;
    hdr.cache_abi = GK_NPU_CACHE_ABI_VERSION;
    hdr.graph_abi = GAOKUN_NPU_GRAPH_VERSION;
    memcpy(hdr.model_sha256, prog->model_sha256, 32u);
    hdr.probe_state = prog->probe.state;
    hdr.probe_active_tier = prog->probe.active_tier;
    hdr.probe_pass_streak = prog->probe.pass_streak;
    hdr.probe_total_checks = prog->probe.total_checks;
    hdr.probe_demotions = prog->probe.demotions;
    hdr.n_inputs = prog->n_inputs;
    hdr.n_outputs = prog->n_outputs;
    hdr.hmx_plan_bytes = prog->hmx_plan_bytes;
    hdr.hmx_weight_bytes = prog->hmx_weight_bytes;
    hdr.hmx_vtcm_bytes = prog->hmx_vtcm_bytes;
    hdr.hvx_plan_bytes = prog->hvx_plan_bytes;
    hdr.hvx_weight_bytes = prog->hvx_weight_bytes;
    hdr.hvx_vtcm_bytes = prog->hvx_vtcm_bytes;

    size_t off = sizeof(hdr);
    if (prog->n_inputs > 0u) {
        size_t sz = (size_t)prog->n_inputs * sizeof(gk_mil_io_desc_t);
        memcpy(blob + off, prog->inputs, sz); off += sz;
    }
    if (prog->n_outputs > 0u) {
        size_t sz = (size_t)prog->n_outputs * sizeof(gk_mil_io_desc_t);
        memcpy(blob + off, prog->outputs, sz); off += sz;
    }
    memcpy(blob + off, prog->hmx_plan, prog->hmx_plan_bytes); off += prog->hmx_plan_bytes;
    memcpy(blob + off, prog->hmx_weights, prog->hmx_weight_bytes); off += prog->hmx_weight_bytes;
    memcpy(blob + off, prog->hvx_plan, prog->hvx_plan_bytes); off += prog->hvx_plan_bytes;
    memcpy(blob + off, prog->hvx_weights, prog->hvx_weight_bytes); off += prog->hvx_weight_bytes;
    memcpy(blob, &hdr, sizeof(hdr));

    /* Integrity SHA-256 covers everything after payload_sha256 field (offset 0x4C .. total64) */
    const size_t hash_start = offsetof(gk_npu_cache_hdr_t, probe_state);
    gk_npu_sha256(blob + hash_start, (size_t)total64 - hash_start, hdr.payload_sha256);
    memcpy(blob + offsetof(gk_npu_cache_hdr_t, payload_sha256), hdr.payload_sha256, 32u);

    /* Atomic write via unique per-call temp path (O_CREAT|O_EXCL|O_NOFOLLOW) + rename() */
    static uint64_t g_tmp_seq = 0ULL;
    const uint64_t seq = __atomic_add_fetch(&g_tmp_seq, 1ULL, __ATOMIC_RELAXED);
    char tmp_path[1024];
    int n = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%ld.%llu",
                     cache_path, (long)getpid(), (unsigned long long)seq);
    if (n <= 0 || (size_t)n >= sizeof(tmp_path)) {
        free(blob);
        return GK_RT_ERR_IO;
    }
    (void)unlink(tmp_path);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0600);
    if (fd < 0) {
        free(blob);
        return GK_RT_ERR_IO;
    }
    int ok = write_all_fd(fd, blob, (size_t)total64);
    if (close(fd) != 0) ok = 0;
    free(blob);
    if (!ok) {
        (void)unlink(tmp_path);
        return GK_RT_ERR_IO;
    }
    if (rename(tmp_path, cache_path) != 0) {
        (void)unlink(tmp_path);
        return GK_RT_ERR_IO;
    }
    return GK_RT_OK;
}

static int valid_io_desc(const gk_mil_io_desc_t *d, uint32_t expected_ext_idx) {
    if (d->ext_idx != expected_ext_idx) return 0;
    if (d->dtype != GK_DTYPE_FP16 && d->dtype != GK_DTYPE_FP32) return 0;
    if (d->rank > 4u) return 0;
    uint32_t eb = gk_npu_dtype_elem_bytes(d->dtype);
    uint64_t n = 1ULL;
    for (uint32_t k = 0u; k < 4u; ++k) {
        if (d->dims[k] == 0u) return 0;
        n *= (uint64_t)d->dims[k];
        if (n > 0xFFFFFFFFULL) return 0;
    }
    uint64_t bytes64 = n * (uint64_t)eb;
    if (bytes64 == 0ULL || bytes64 != (uint64_t)d->byte_size || bytes64 > GK_NPU_CACHE_MAX_BYTES)
        return 0;
    return 1;
}

static int validate_loaded_plan(const uint8_t *plan, uint32_t plan_bytes,
                                uint8_t *weights, uint32_t weight_bytes,
                                uint32_t vtcm_bytes,
                                const gk_mil_io_desc_t *inputs, uint32_t n_in,
                                const gk_mil_io_desc_t *outputs, uint32_t n_out) {
    if (plan_bytes < sizeof(gaokun_npu_graph_hdr_t)) return 0;
    const uint32_t total_ext = 1u + n_in + n_out;
    if (total_ext > GK_FRPC_MAX_EXT_BUFS) return 0;

    /* Validate IO descriptors & cumulative scratch budget before allocating validation buffers */
    uint64_t total_io_bytes = 0ULL;
    for (uint32_t i = 0u; i < n_in; ++i) {
        if (!valid_io_desc(&inputs[i], 1u + i)) return 0;
        total_io_bytes += inputs[i].byte_size;
    }
    for (uint32_t i = 0u; i < n_out; ++i) {
        if (!valid_io_desc(&outputs[i], 1u + n_in + i)) return 0;
        total_io_bytes += outputs[i].byte_size;
    }
    if (total_io_bytes > GK_NPU_CACHE_MAX_BYTES) return 0;

    gaokun_npu_buf_view_t views[GK_FRPC_MAX_EXT_BUFS];
    memset(views, 0, sizeof(views));
    uint8_t *dummies[GK_FRPC_MAX_EXT_BUFS];
    memset(dummies, 0, sizeof(dummies));
    views[0].data = weights;
    views[0].size = weight_bytes;

    int ok = 1;
    for (uint32_t i = 0u; i < n_in && ok; ++i) {
        dummies[1u + i] = (uint8_t *)malloc(inputs[i].byte_size);
        if (!dummies[1u + i]) { ok = 0; break; }
        views[1u + i].data = dummies[1u + i];
        views[1u + i].size = inputs[i].byte_size;
    }
    for (uint32_t i = 0u; i < n_out && ok; ++i) {
        uint32_t idx = 1u + n_in + i;
        dummies[idx] = (uint8_t *)malloc(outputs[i].byte_size);
        if (!dummies[idx]) { ok = 0; break; }
        views[idx].data = dummies[idx];
        views[idx].size = outputs[i].byte_size;
    }
    uint8_t *vtcm_dummy = NULL;
    if (ok && vtcm_bytes > 0u) {
        if (vtcm_bytes > GK_NPU_DEFAULT_VTCM_BUDGET) {
            ok = 0;
        } else {
            vtcm_dummy = (uint8_t *)malloc(vtcm_bytes);
            if (!vtcm_dummy) ok = 0;
        }
    }
    if (ok) {
        gaokun_npu_exec_ctx_t ctx = {views, total_ext, vtcm_dummy, vtcm_bytes};
        if (gk_npu_validate_graph(plan, plan_bytes, &ctx) != GK_GRAPH_OK) ok = 0;
        if (ok) {
            const gaokun_npu_graph_hdr_t *hdr = (const gaokun_npu_graph_hdr_t *)plan;
            const gaokun_npu_tensor_t *tensors =
                (const gaokun_npu_tensor_t *)(plan + sizeof(*hdr));
            const gaokun_npu_op_t *ops =
                (const gaokun_npu_op_t *)(plan + sizeof(*hdr) +
                                          hdr->n_tensors * sizeof(gaokun_npu_tensor_t));
            if (hdr->vtcm_arena_bytes != vtcm_bytes || hdr->flags != 0u) ok = 0;
            for (uint32_t i = 0u; ok && i < hdr->n_ops; ++i) {
                const gaokun_npu_tensor_t *tout = &tensors[ops[i].out];
                if (tout->loc == GK_TLOC_EXT_BUF && tout->ext_idx < 1u + n_in) ok = 0;
            }
        }
    }
    free(vtcm_dummy);
    for (uint32_t i = 1u; i < total_ext; ++i) free(dummies[i]);
    return ok;
}

int gk_npu_cache_load(const char *cache_path,
                      const uint8_t expected_model_sha256[32],
                      const gk_npu_runtime_opts_t *opts,
                      gk_npu_program_t **prog_out) {
    if (!cache_path || !expected_model_sha256 || !prog_out) return GK_RT_ERR_NULL;
    *prog_out = NULL;
    if (opts && kill_switch_active(opts->kill_switch_path)) return GK_RT_ERR_DISABLED;

    int fd = open(cache_path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return (errno == ELOOP) ? GK_RT_ERR_CACHE_INVALID : GK_RT_ERR_IO;

    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) ||
        st.st_size < (off_t)sizeof(gk_npu_cache_hdr_t) ||
        (uint64_t)st.st_size > GK_NPU_CACHE_MAX_BYTES) {
        (void)close(fd);
        return GK_RT_ERR_CACHE_INVALID;
    }

    const size_t file_sz = (size_t)st.st_size;
    uint8_t *blob = (uint8_t *)malloc(file_sz);
    if (!blob) {
        (void)close(fd);
        return GK_RT_ERR_NOMEM;
    }
    int rok = read_all_fd(fd, blob, file_sz);
    (void)close(fd);
    if (!rok) {
        free(blob);
        return GK_RT_ERR_IO;
    }

    gk_npu_cache_hdr_t hdr;
    memcpy(&hdr, blob, sizeof(hdr));
    if (hdr.magic != GK_NPU_CACHE_MAGIC ||
        hdr.cache_abi != GK_NPU_CACHE_ABI_VERSION ||
        hdr.graph_abi != GAOKUN_NPU_GRAPH_VERSION ||
        !ct_memeq32(hdr.model_sha256, expected_model_sha256)) {
        free(blob);
        return GK_RT_ERR_CACHE_INVALID;
    }
    if (hdr.n_inputs > GK_MIL_MAX_IO || hdr.n_outputs == 0u || hdr.n_outputs > GK_MIL_MAX_IO ||
        hdr.probe_state > GK_PROBE_DEMOTED_FALLBACK || hdr.probe_active_tier > GK_PROBE_HVX_F16 ||
        (hdr.probe_state == GK_PROBE_HMX && (hdr.probe_active_tier != GK_PROBE_HMX || hdr.probe_pass_streak >= 3u)) ||
        (hdr.probe_state == GK_PROBE_HVX_F16 && (hdr.probe_active_tier != GK_PROBE_HVX_F16 || hdr.probe_pass_streak >= 3u)) ||
        hdr.hmx_plan_bytes == 0u || hdr.hmx_weight_bytes == 0u ||
        hdr.hvx_plan_bytes == 0u || hdr.hvx_weight_bytes == 0u) {
        free(blob);
        return GK_RT_ERR_CACHE_INVALID;
    }

    const uint64_t io_bytes = (uint64_t)(hdr.n_inputs + hdr.n_outputs) * sizeof(gk_mil_io_desc_t);
    const uint64_t expected_sz = (uint64_t)sizeof(hdr) + io_bytes +
                                 (uint64_t)hdr.hmx_plan_bytes + (uint64_t)hdr.hmx_weight_bytes +
                                 (uint64_t)hdr.hvx_plan_bytes + (uint64_t)hdr.hvx_weight_bytes;
    if (expected_sz != (uint64_t)file_sz) {
        free(blob);
        return GK_RT_ERR_CACHE_INVALID;
    }

    const size_t hash_start = offsetof(gk_npu_cache_hdr_t, probe_state);
    uint8_t calc_hash[32];
    gk_npu_sha256(blob + hash_start, file_sz - hash_start, calc_hash);
    if (!ct_memeq32(calc_hash, hdr.payload_sha256)) {
        free(blob);
        return GK_RT_ERR_CACHE_INVALID;
    }

    gk_npu_program_t *prog = (gk_npu_program_t *)calloc(1u, sizeof(*prog));
    if (!prog) {
        free(blob);
        return GK_RT_ERR_NOMEM;
    }
    copy_kill_switch(prog->kill_switch_path, opts);
    memcpy(prog->model_sha256, hdr.model_sha256, 32u);
    prog->n_inputs = hdr.n_inputs;
    prog->n_outputs = hdr.n_outputs;
    prog->hmx_plan_bytes = hdr.hmx_plan_bytes;
    prog->hmx_weight_bytes = hdr.hmx_weight_bytes;
    prog->hmx_vtcm_bytes = hdr.hmx_vtcm_bytes;
    prog->hvx_plan_bytes = hdr.hvx_plan_bytes;
    prog->hvx_weight_bytes = hdr.hvx_weight_bytes;
    prog->hvx_vtcm_bytes = hdr.hvx_vtcm_bytes;
    gk_dual_probe_init(&prog->probe);
    prog->probe.state = hdr.probe_state;
    prog->probe.active_tier = hdr.probe_active_tier;
    prog->probe.pass_streak = hdr.probe_pass_streak;
    prog->probe.total_checks = hdr.probe_total_checks;
    prog->probe.demotions = hdr.probe_demotions;

    size_t off = sizeof(hdr);
    if (hdr.n_inputs > 0u) {
        size_t sz = (size_t)hdr.n_inputs * sizeof(gk_mil_io_desc_t);
        memcpy(prog->inputs, blob + off, sz); off += sz;
    }
    {
        size_t sz = (size_t)hdr.n_outputs * sizeof(gk_mil_io_desc_t);
        memcpy(prog->outputs, blob + off, sz); off += sz;
    }
    for (uint32_t i = 0u; i < prog->n_inputs; ++i) prog->inputs[i].name[GK_MIL_MAX_NAME - 1u] = '\0';
    for (uint32_t i = 0u; i < prog->n_outputs; ++i) prog->outputs[i].name[GK_MIL_MAX_NAME - 1u] = '\0';

    prog->hmx_plan = (uint8_t *)malloc(hdr.hmx_plan_bytes);
    prog->hmx_weights = (uint8_t *)malloc(hdr.hmx_weight_bytes);
    prog->hvx_plan = (uint8_t *)malloc(hdr.hvx_plan_bytes);
    prog->hvx_weights = (uint8_t *)malloc(hdr.hvx_weight_bytes);
    if (!prog->hmx_plan || !prog->hmx_weights || !prog->hvx_plan || !prog->hvx_weights) {
        free(blob);
        gk_npu_program_destroy(prog);
        return GK_RT_ERR_NOMEM;
    }
    memcpy(prog->hmx_plan, blob + off, hdr.hmx_plan_bytes); off += hdr.hmx_plan_bytes;
    memcpy(prog->hmx_weights, blob + off, hdr.hmx_weight_bytes); off += hdr.hmx_weight_bytes;
    memcpy(prog->hvx_plan, blob + off, hdr.hvx_plan_bytes); off += hdr.hvx_plan_bytes;
    memcpy(prog->hvx_weights, blob + off, hdr.hvx_weight_bytes); off += hdr.hvx_weight_bytes;
    free(blob);

    if (!validate_loaded_plan(prog->hmx_plan, prog->hmx_plan_bytes,
                              prog->hmx_weights, prog->hmx_weight_bytes, prog->hmx_vtcm_bytes,
                              prog->inputs, prog->n_inputs, prog->outputs, prog->n_outputs) ||
        !validate_loaded_plan(prog->hvx_plan, prog->hvx_plan_bytes,
                              prog->hvx_weights, prog->hvx_weight_bytes, prog->hvx_vtcm_bytes,
                              prog->inputs, prog->n_inputs, prog->outputs, prog->n_outputs)) {
        gk_npu_program_destroy(prog);
        return GK_RT_ERR_CACHE_INVALID;
    }

    *prog_out = prog;
    return GK_RT_OK;
}

/* -------------------------------------------------------------------------
 * 4. Stateful 3-Pass DualProbe Execution Engine
 * ------------------------------------------------------------------------- */
static int exec_local_cpu_ref(gk_npu_program_t *prog,
                              const gaokun_npu_buf_view_t *inputs,
                              const gaokun_npu_buf_view_t *outputs,
                              int32_t *graph_rc_out) {
    const uint32_t total_ext = 1u + prog->n_inputs + prog->n_outputs;
    if (total_ext > GK_FRPC_MAX_EXT_BUFS) return GK_RT_ERR_ARG;

    gaokun_npu_buf_view_t views[GK_FRPC_MAX_EXT_BUFS];
    views[0].data = prog->hvx_weights;
    views[0].size = prog->hvx_weight_bytes;
    for (uint32_t i = 0u; i < prog->n_inputs; ++i) views[1u + i] = inputs[i];
    for (uint32_t i = 0u; i < prog->n_outputs; ++i) views[1u + prog->n_inputs + i] = outputs[i];

    uint8_t *vtcm = NULL;
    if (prog->hvx_vtcm_bytes > 0u) {
        void *vp = NULL;
        if (posix_memalign(&vp, 128u, prog->hvx_vtcm_bytes) != 0 || !vp) return GK_RT_ERR_NOMEM;
        vtcm = (uint8_t *)vp;
    }
    gaokun_npu_exec_ctx_t ctx = {views, total_ext, vtcm, prog->hvx_vtcm_bytes};
    int32_t grc = gk_npu_v68_exec_graph(prog->hvx_plan, prog->hvx_plan_bytes, &ctx);
    free(vtcm);
    if (graph_rc_out) *graph_rc_out = grc;
    ++prog->ref_calls;
    return (grc == GK_GRAPH_OK) ? GK_RT_OK : GK_RT_ERR_EXEC;
}

static int exec_npu_tier(gk_npu_program_t *prog,
                         const gk_frpc_client_t *client,
                         uint32_t tier,
                         const gaokun_npu_buf_view_t *inputs,
                         const gaokun_npu_buf_view_t *outputs,
                         int32_t *frpc_rc_out,
                         gk_frpc_exec_resp_t *resp_out) {
    const uint8_t *plan = (tier == GK_PROBE_HMX) ? prog->hmx_plan : prog->hvx_plan;
    const uint32_t plan_bytes = (tier == GK_PROBE_HMX) ? prog->hmx_plan_bytes : prog->hvx_plan_bytes;
    uint8_t *weights = (tier == GK_PROBE_HMX) ? prog->hmx_weights : prog->hvx_weights;
    const uint32_t weight_bytes = (tier == GK_PROBE_HMX) ? prog->hmx_weight_bytes : prog->hvx_weight_bytes;
    const uint32_t vtcm_bytes = (tier == GK_PROBE_HMX) ? prog->hmx_vtcm_bytes : prog->hvx_vtcm_bytes;

    gaokun_npu_buf_view_t in_views[GK_MIL_MAX_IO + 1u];
    in_views[0].data = weights;
    in_views[0].size = weight_bytes;
    for (uint32_t i = 0u; i < prog->n_inputs; ++i) in_views[1u + i] = inputs[i];

    uint8_t *caller_vtcm = NULL;
    uint32_t caller_vtcm_sz = 0u;
    if (vtcm_bytes > GK_FRPC_STATIC_VTCM_BYTES) {
        void *vp = NULL;
        if (posix_memalign(&vp, 128u, vtcm_bytes) != 0 || !vp) return GK_RT_ERR_NOMEM;
        caller_vtcm = (uint8_t *)vp;
        caller_vtcm_sz = vtcm_bytes;
    }

    int32_t frc = gk_frpc_run_exec_graph(client, plan, plan_bytes,
                                         in_views, 1u + prog->n_inputs,
                                         outputs, prog->n_outputs,
                                         caller_vtcm, caller_vtcm_sz,
                                         0u, resp_out);
    free(caller_vtcm);
    ++prog->npu_calls;
    if (frpc_rc_out) *frpc_rc_out = frc;
    return (frc == GK_AEE_SUCCESS && resp_out->graph_rc == GK_GRAPH_OK) ? 1 : 0;
}

static uint32_t decode_outputs_to_f32(const gk_npu_program_t *prog,
                                      const gaokun_npu_buf_view_t *views,
                                      float *dst) {
    uint32_t pos = 0u;
    for (uint32_t i = 0u; i < prog->n_outputs; ++i) {
        const gk_mil_io_desc_t *d = &prog->outputs[i];
        const uint32_t eb = gk_npu_dtype_elem_bytes(d->dtype);
        const uint32_t n = d->byte_size / eb;
        for (uint32_t k = 0u; k < n; ++k) {
            if (d->dtype == GK_DTYPE_FP32) {
                float v = 0.0f;
                memcpy(&v, views[i].data + (size_t)k * 4u, 4u);
                dst[pos++] = v;
            } else if (d->dtype == GK_DTYPE_FP16) {
                uint16_t h = 0u;
                memcpy(&h, views[i].data + (size_t)k * 2u, 2u);
                dst[pos++] = gk_f16_to_f32(h);
            }
        }
    }
    return pos;
}

int gk_npu_runtime_exec(gk_npu_program_t *prog,
                        const gk_frpc_client_t *client,
                        const gaokun_npu_buf_view_t *inputs, uint32_t n_inputs,
                        const gaokun_npu_buf_view_t *outputs, uint32_t n_outputs,
                        gk_npu_exec_info_t *info_out) {
    if (!prog || !outputs || (n_inputs > 0u && !inputs)) return GK_RT_ERR_NULL;
    if (kill_switch_active(prog->kill_switch_path)) return GK_RT_ERR_DISABLED;
    if (n_inputs != prog->n_inputs || n_outputs != prog->n_outputs) return GK_RT_ERR_ARG;

    for (uint32_t i = 0u; i < n_inputs; ++i) {
        uint32_t al = gk_npu_dtype_align(prog->inputs[i].dtype);
        if (!inputs[i].data || inputs[i].size < prog->inputs[i].byte_size ||
            al == 0u || ((uintptr_t)inputs[i].data & (uintptr_t)(al - 1u)) != 0u)
            return GK_RT_ERR_ARG;
    }
    uint64_t total_out_elems64 = 0ULL;
    for (uint32_t i = 0u; i < n_outputs; ++i) {
        uint32_t al = gk_npu_dtype_align(prog->outputs[i].dtype);
        uint32_t eb = gk_npu_dtype_elem_bytes(prog->outputs[i].dtype);
        if (!outputs[i].data || outputs[i].size < prog->outputs[i].byte_size ||
            al == 0u || eb == 0u || ((uintptr_t)outputs[i].data & (uintptr_t)(al - 1u)) != 0u)
            return GK_RT_ERR_ARG;
        total_out_elems64 += (uint64_t)(prog->outputs[i].byte_size / eb);
        /* Reject any output overlapping inputs or other outputs */
        for (uint32_t j = 0u; j < n_inputs; ++j) {
            if (gk_npu_ranges_overlap((uint64_t)(uintptr_t)outputs[i].data, outputs[i].size,
                                      (uint64_t)(uintptr_t)inputs[j].data, inputs[j].size))
                return GK_RT_ERR_ARG;
        }
        for (uint32_t j = i + 1u; j < n_outputs; ++j) {
            if (gk_npu_ranges_overlap((uint64_t)(uintptr_t)outputs[i].data, outputs[i].size,
                                      (uint64_t)(uintptr_t)outputs[j].data, outputs[j].size))
                return GK_RT_ERR_ARG;
        }
    }
    if (total_out_elems64 == 0ULL || total_out_elems64 > 0x0FFFFFFFULL) return GK_RT_ERR_ARG;

    gk_npu_exec_info_t info;
    memset(&info, 0, sizeof(info));

    /* Case 1: Already demoted (or no NPU client) -> pure CPU reference, 0 NPU calls */
    if (prog->probe.state == GK_PROBE_DEMOTED_FALLBACK || !client || !client->invoke) {
        int rrc = exec_local_cpu_ref(prog, inputs, outputs, &info.graph_rc);
        info.used_npu = 0;
        info.ran_ref = 1;
        info.probe_state_after = prog->probe.state;
        info.active_tier_after = prog->probe.active_tier;
        if (info_out) *info_out = info;
        return rrc;
    }

    /* Case 2: Promoted NPU fast path -> direct NPU execution, 0 CPU reference calls */
    if (prog->probe.state == GK_PROBE_PROMOTED_NPU) {
        gk_frpc_exec_resp_t resp;
        memset(&resp, 0, sizeof(resp));
        int ok = exec_npu_tier(prog, client, prog->probe.active_tier,
                               inputs, outputs, &info.frpc_rc, &resp);
        if (ok < 0) return ok;
        info.graph_rc = resp.graph_rc;
        info.total_pcycles = resp.total_pcycles;
        prog->last_total_pcycles = resp.total_pcycles;
        if (ok == 1) {
            ++prog->npu_fast_calls;
            info.used_npu = 1;
            info.ran_ref = 0;
            info.probe_state_after = prog->probe.state;
            info.active_tier_after = prog->probe.active_tier;
            if (info_out) *info_out = info;
            return GK_RT_OK;
        }
        /* Runtime DSP failure after promotion: demote & recover frame cleanly via CPU ref */
        (void)gk_dual_probe_observe(&prog->probe, NULL, NULL, 0u, 0);
        int rrc = exec_local_cpu_ref(prog, inputs, outputs, &info.graph_rc);
        info.used_npu = 0;
        info.ran_ref = 1;
        info.probe_state_after = prog->probe.state;
        info.active_tier_after = prog->probe.active_tier;
        if (info_out) *info_out = info;
        return rrc;
    }

    /* Case 3: Zero-risk probing (GK_PROBE_HMX or GK_PROBE_HVX_F16):
     *   - Run NPU into private candidate buffers
     *   - Run exact CPU reference directly into caller outputs (zero user-visible corruption!)
     *   - Compare via 3-pass DualProbe to promote or auto-downgrade */
    gaokun_npu_buf_view_t cand_views[GK_MIL_MAX_IO];
    memset(cand_views, 0, sizeof(cand_views));
    int alloc_ok = 1;
    for (uint32_t i = 0u; i < n_outputs; ++i) {
        cand_views[i].data = (uint8_t *)calloc(1u, prog->outputs[i].byte_size);
        cand_views[i].size = prog->outputs[i].byte_size;
        if (!cand_views[i].data) { alloc_ok = 0; break; }
    }
    const uint32_t total_elems = (uint32_t)total_out_elems64;
    float *ref_f32 = alloc_ok ? (float *)malloc((size_t)total_elems * sizeof(float)) : NULL;
    float *cand_f32 = alloc_ok ? (float *)malloc((size_t)total_elems * sizeof(float)) : NULL;
    if (!alloc_ok || !ref_f32 || !cand_f32) {
        free(ref_f32); free(cand_f32);
        for (uint32_t i = 0u; i < n_outputs; ++i) free(cand_views[i].data);
        return GK_RT_ERR_NOMEM;
    }

    gk_frpc_exec_resp_t resp;
    memset(&resp, 0, sizeof(resp));
    int npu_ok = exec_npu_tier(prog, client, prog->probe.active_tier,
                               inputs, cand_views, &info.frpc_rc, &resp);
    if (npu_ok < 0) {
        free(ref_f32); free(cand_f32);
        for (uint32_t i = 0u; i < n_outputs; ++i) free(cand_views[i].data);
        return npu_ok;
    }
    info.total_pcycles = resp.total_pcycles;
    prog->last_total_pcycles = resp.total_pcycles;

    int rrc = exec_local_cpu_ref(prog, inputs, outputs, &info.graph_rc);
    if (rrc == GK_RT_OK) {
        if (npu_ok == 1) {
            uint32_t nr = decode_outputs_to_f32(prog, outputs, ref_f32);
            uint32_t nc = decode_outputs_to_f32(prog, cand_views, cand_f32);
            (void)gk_dual_probe_observe(&prog->probe, ref_f32, cand_f32,
                                        (nr == nc) ? nr : 0u, (nr == nc) ? 1 : 0);
        } else {
            (void)gk_dual_probe_observe(&prog->probe, NULL, NULL, 0u, 0);
            info.graph_rc = resp.graph_rc;
        }
    }

    free(ref_f32);
    free(cand_f32);
    for (uint32_t i = 0u; i < n_outputs; ++i) free(cand_views[i].data);

    info.used_npu = 0;
    info.ran_ref = 1;
    info.probe_state_after = prog->probe.state;
    info.active_tier_after = prog->probe.active_tier;
    if (info_out) *info_out = info;
    return rrc;
}
