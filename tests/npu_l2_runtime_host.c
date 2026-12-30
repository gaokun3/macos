/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* End-to-End Unified L2 NPU Runtime Verification (ASan + UBSan):
 *   CoreML model.mil + weight.bin (BLOBFILE) -> gaokun_mil_frontend ->
 *   gaokun_npu_builder -> gaokun_npu_runtime (DualProbe + .gknpu cache) ->
 *   gaokun_fastrpc_runner -> npu_v68_skel
 *
 * Scenarios verified:
 *   1. FIPS 180-4 SHA-256 official NIST test vectors ("", "abc")
 *   2. 3-Pass DualProbe HMX promotion (trivial zero skipped -> 3 non-zero passes
 *      -> PROMOTED_NPU -> pass #4 runs NPU fast path with 0 CPU ref calls!)
 *   3. Intentional HMX corruption -> zero user-visible output corruption +
 *      auto-downgrade HMX -> HVX_F16 -> 3 clean HVX passes -> PROMOTED_NPU(HVX)
 *   4. Persistent corruption -> HMX -> HVX_F16 -> DEMOTED_FALLBACK -> 0 NPU calls
 *   5. Post-promotion runtime DSP failure -> seamless CPU recovery + demotion
 *   6. Persistent `.gknpu` cache save/reload (preserves PROMOTED_NPU, skips probe)
 *      + integrity attacks (mutated MIL/blob hash, corrupt byte, truncation,
 *      bad ABI, symlink O_NOFOLLOW) + emergency kill-switch bypass */
#include <assert.h>
#include <fcntl.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "gaokun_npu_runtime.h"

static uint32_t g_rng = 0x91827364u;
static float rand_sym(void) {
    uint32_t x = g_rng;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    g_rng = x;
    return ((float)(int32_t)(x & 0xFFFFu) / 32768.0f) - 1.0f;
}

typedef struct {
    uint8_t *buf;
    uint32_t cap;
    uint32_t used;
    uint32_t count;
} blob_writer_t;

static void bw_init(blob_writer_t *bw, uint32_t cap) {
    bw->buf = (uint8_t *)calloc(1u, cap);
    assert(bw->buf);
    bw->cap = cap;
    bw->used = sizeof(gk_blob_storage_hdr_t);
    bw->count = 0u;
    gk_blob_storage_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.version = GK_BLOB_STORAGE_VERSION;
    memcpy(bw->buf, &hdr, sizeof(hdr));
}

static uint64_t bw_append(blob_writer_t *bw, uint32_t mil_dtype, const void *data, uint32_t nbytes) {
    uint32_t meta_off = (bw->used + 63u) & ~63u;
    uint32_t data_off = meta_off + (uint32_t)sizeof(gk_blob_metadata_t);
    uint32_t end_off  = (data_off + nbytes + 63u) & ~63u;
    assert(end_off <= bw->cap);
    gk_blob_metadata_t meta;
    memset(&meta, 0, sizeof(meta));
    meta.sentinel = GK_BLOB_METADATA_SENTINEL;
    meta.mil_dtype = mil_dtype;
    meta.size_in_bytes = nbytes;
    meta.data_offset = data_off;
    memcpy(bw->buf + meta_off, &meta, sizeof(meta));
    memcpy(bw->buf + data_off, data, nbytes);
    bw->used = end_off;
    bw->count++;
    gk_blob_storage_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.count = bw->count;
    hdr.version = GK_BLOB_STORAGE_VERSION;
    memcpy(bw->buf, &hdr, sizeof(hdr));
    return (uint64_t)meta_off;
}

/* Fault-injecting FastRPC transport wrapper over real gaokun_htp_v68_skel_invoke */
typedef struct {
    int corrupt_hmx_only; /* 1: corrupt output if plan uses GK_GOP_GEMM_FWHT_W8A8 */
    int corrupt_all;      /* 1: corrupt every EXEC_GRAPH output */
    int fail_rpc;         /* 1: return GK_AEE_EFAILED */
    uint32_t invoke_cnt;
} fault_transport_t;

static int plan_has_hmx_op(const uint8_t *plan, uint32_t plan_bytes) {
    if (!plan || plan_bytes < sizeof(gaokun_npu_graph_hdr_t)) return 0;
    const gaokun_npu_graph_hdr_t *hdr = (const gaokun_npu_graph_hdr_t *)plan;
    const gaokun_npu_op_t *ops =
        (const gaokun_npu_op_t *)(plan + sizeof(*hdr) + hdr->n_tensors * sizeof(gaokun_npu_tensor_t));
    for (uint32_t i = 0u; i < hdr->n_ops; ++i) {
        if (ops[i].opcode == GK_GOP_GEMM_FWHT_W8A8 || ops[i].opcode == GK_GOP_CONV2D_HMX) return 1;
    }
    return 0;
}

static int32_t fault_invoke(void *ctx, uint32_t sc, gk_remote_arg_t *pra) {
    fault_transport_t *ft = (fault_transport_t *)ctx;
    ++ft->invoke_cnt;
    if (ft->fail_rpc) return GK_AEE_EFAILED;
    int32_t rc = gaokun_htp_v68_skel_invoke(sc, pra);
    if (rc == GK_AEE_SUCCESS && GK_SC_METHOD(sc) == GK_FRPC_METHOD_EXEC_GRAPH) {
        uint32_t inbufs = GK_SC_INBUFS(sc);
        int is_hmx = plan_has_hmx_op((const uint8_t *)pra[1].buf.pv, (uint32_t)pra[1].buf.nLen);
        if (ft->corrupt_all || (ft->corrupt_hmx_only && is_hmx)) {
            /* Flip output values massively so DualProbe catches the numerical divergence */
            uint16_t *out_h = (uint16_t *)pra[inbufs + 1u].buf.pv;
            uint32_t n = (uint32_t)(pra[inbufs + 1u].buf.nLen / 2u);
            for (uint32_t i = 0u; i < n; ++i) out_h[i] = gk_f32_to_f16((i & 1u) ? -50.0f : 50.0f);
        }
    }
    return rc;
}

static void test_sha256_nist_vectors(void) {
    uint8_t h[32];
    const uint8_t exp_empty[32] = {
        0xe3,0xb0,0xc4,0x42,0x98,0xfc,0x1c,0x14,0x9a,0xfb,0xf4,0xc8,0x99,0x6f,0xb9,0x24,
        0x27,0xae,0x41,0xe4,0x64,0x9b,0x93,0x4c,0xa4,0x95,0x99,0x1b,0x78,0x52,0xb8,0x55
    };
    const uint8_t exp_abc[32] = {
        0xba,0x78,0x16,0xbf,0x8f,0x01,0xcf,0xea,0x41,0x41,0x40,0xde,0x5d,0xae,0x22,0x23,
        0xb0,0x03,0x61,0xa3,0x96,0x17,0x7a,0x9c,0xb4,0x10,0xff,0x61,0xf2,0x00,0x15,0xad
    };
    gk_npu_sha256((const uint8_t *)"", 0u, h);
    assert(memcmp(h, exp_empty, 32u) == 0);
    gk_npu_sha256((const uint8_t *)"abc", 3u, h);
    assert(memcmp(h, exp_abc, 32u) == 0);
}

static void test_full_e2e_runtime_dualprobe_and_cache(void) {
    enum { M = 6, D = 64, H = 128 };
    uint16_t g1_h[D], bt1_h[D], w1_h[H * D], b1_h[H], w2_h[D * H], b2_h[D];
    for (int i = 0; i < D; ++i) {
        g1_h[i] = gk_f32_to_f16(1.0f + 0.15f * rand_sym());
        bt1_h[i] = gk_f32_to_f16(0.05f * rand_sym());
        b2_h[i] = gk_f32_to_f16(0.05f * rand_sym());
    }
    for (int i = 0; i < H; ++i) b1_h[i] = gk_f32_to_f16(0.05f * rand_sym());
    for (int i = 0; i < H * D; ++i) w1_h[i] = gk_f32_to_f16(rand_sym() * 0.3f);
    for (int i = 0; i < D * H; ++i) w2_h[i] = gk_f32_to_f16(rand_sym() * 0.25f);

    blob_writer_t bw;
    bw_init(&bw, 65536u);
    uint64_t off_g1  = bw_append(&bw, GK_BLOB_DTYPE_FP16, g1_h, sizeof(g1_h));
    uint64_t off_bt1 = bw_append(&bw, GK_BLOB_DTYPE_FP16, bt1_h, sizeof(bt1_h));
    uint64_t off_w1  = bw_append(&bw, GK_BLOB_DTYPE_FP16, w1_h, sizeof(w1_h));
    uint64_t off_b1  = bw_append(&bw, GK_BLOB_DTYPE_FP16, b1_h, sizeof(b1_h));
    uint64_t off_w2  = bw_append(&bw, GK_BLOB_DTYPE_FP16, w2_h, sizeof(w2_h));
    uint64_t off_b2  = bw_append(&bw, GK_BLOB_DTYPE_FP16, b2_h, sizeof(b2_h));

    char mil[4096];
    int mlen = snprintf(mil, sizeof(mil),
        "program(1.3) {\n"
        "  func main<ios18>(tensor<fp16, [1, %d, %d]> x) {\n"
        "    tensor<fp16, [%d]> g1 = const()[val = tensor<fp16, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d]> bt1 = const()[val = tensor<fp16, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d, %d]> w1 = const()[val = tensor<fp16, [%d, %d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d]> b1 = const()[val = tensor<fp16, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d, %d]> w2 = const()[val = tensor<fp16, [%d, %d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [%d]> b2 = const()[val = tensor<fp16, [%d]>(BLOBFILE(path = string(\"@model_path/weights/weight.bin\"), offset = uint64(%llu)))];\n"
        "    tensor<fp16, [1, %d, %d]> ln = layer_norm(x = x, axes = [-1], gamma = g1, beta = bt1, epsilon = fp16(1e-5));\n"
        "    tensor<fp16, [1, %d, %d]> h1 = linear(x = ln, weight = w1, bias = b1);\n"
        "    tensor<fp16, [1, %d, %d]> act = gelu(x = h1);\n"
        "    tensor<fp16, [1, %d, %d]> p1 = linear(x = act, weight = w2, bias = b2);\n"
        "    tensor<fp16, [1, %d, %d]> res = add(x = x, y = p1);\n"
        "  } -> (res);\n"
        "}\n",
        M, D,
        D, D, (unsigned long long)off_g1,
        D, D, (unsigned long long)off_bt1,
        H, D, H, D, (unsigned long long)off_w1,
        H, H, (unsigned long long)off_b1,
        D, H, D, H, (unsigned long long)off_w2,
        D, D, (unsigned long long)off_b2,
        M, D, M, H, M, H, M, D, M, D);
    assert(mlen > 0 && mlen < (int)sizeof(mil));

    char tmpdir[] = "/tmp/gk_npu_rt_XXXXXX";
    assert(mkdtemp(tmpdir) != NULL);
    char cache_path[512], link_path[512], kill_path[512];
    snprintf(cache_path, sizeof(cache_path), "%s/ffn.gknpu", tmpdir);
    snprintf(link_path, sizeof(link_path), "%s/ffn_link.gknpu", tmpdir);
    snprintf(kill_path, sizeof(kill_path), "%s/gaokun-ane-disabled", tmpdir);

    gk_npu_runtime_opts_t opts = {128u, 16u * 1024u, kill_path};
    gk_npu_program_t *prog = NULL;
    int mil_rc = 0;
    char detail[GK_MIL_MAX_NAME];
    assert(gk_npu_runtime_compile_mil(mil, (uint32_t)mlen, bw.buf, bw.used, &opts,
                                      &prog, &mil_rc, detail) == GK_RT_OK);
    assert(prog && prog->probe.state == GK_PROBE_HMX);

    uint16_t x_buf[M * D], y_buf[M * D], y_ref_check[M * D];
    gaokun_npu_buf_view_t in_v[1] = {{(uint8_t *)x_buf, sizeof(x_buf)}};
    gaokun_npu_buf_view_t out_v[1] = {{(uint8_t *)y_buf, sizeof(y_buf)}};
    gaokun_npu_buf_view_t ref_v[1] = {{(uint8_t *)y_ref_check, sizeof(y_ref_check)}};

    /* Scenario 1: 3-pass HMX promotion + direct fast path (0 CPU ref calls on pass #4) */
    gk_frpc_client_t local_cli = {gk_frpc_local_invoke, NULL};
    gk_npu_exec_info_t info;
    for (int pass = 0; pass < 4; ++pass) {
        for (int i = 0; i < M * D; ++i) x_buf[i] = gk_f32_to_f16(rand_sym() * 0.7f);
        for (int m = 0; m < M; ++m) x_buf[m * D + 7] = gk_f32_to_f16(20.0f); /* 30x outlier */
        assert(gk_npu_runtime_exec(prog, &local_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
        if (pass < 2) {
            assert(info.probe_state_after == GK_PROBE_HMX && info.ran_ref == 1 && info.used_npu == 0);
        } else if (pass == 2) {
            assert(info.probe_state_after == GK_PROBE_PROMOTED_NPU && info.ran_ref == 1);
        } else {
            assert(info.probe_state_after == GK_PROBE_PROMOTED_NPU && info.ran_ref == 0 && info.used_npu == 1);
        }
    }
    assert(prog->npu_calls == 4u && prog->ref_calls == 3u && prog->npu_fast_calls == 1u);

    /* Scenario 2: Save promoted `.gknpu` cache, reload into fresh program -> instant fast path! */
    assert(gk_npu_cache_save(prog, cache_path) == GK_RT_OK);
    uint8_t exp_hash[32];
    gk_npu_sha256_model(mil, (uint32_t)mlen, bw.buf, bw.used, exp_hash);
    assert(memcmp(exp_hash, prog->model_sha256, 32u) == 0);

    gk_npu_program_t *loaded = NULL;
    assert(gk_npu_cache_load(cache_path, exp_hash, &opts, &loaded) == GK_RT_OK);
    assert(loaded && loaded->probe.state == GK_PROBE_PROMOTED_NPU && loaded->probe.active_tier == GK_PROBE_HMX);
    assert(gk_npu_runtime_exec(loaded, &local_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
    assert(info.used_npu == 1 && info.ran_ref == 0 && loaded->ref_calls == 0u && loaded->npu_fast_calls == 1u);

    /* Scenario 3: Post-promotion runtime DSP error -> seamless CPU recovery + demotion! */
    fault_transport_t ft_err = {0, 0, /*fail_rpc=*/1, 0};
    gk_frpc_client_t err_cli = {fault_invoke, &ft_err};
    assert(gk_npu_runtime_exec(loaded, &err_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
    assert(info.probe_state_after == GK_PROBE_DEMOTED_FALLBACK && info.ran_ref == 1 && info.used_npu == 0);
    /* Subsequent call after demotion must make ZERO NPU calls */
    uint32_t before_cnt = ft_err.invoke_cnt;
    assert(gk_npu_runtime_exec(loaded, &err_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
    assert(ft_err.invoke_cnt == before_cnt && info.ran_ref == 1 && info.used_npu == 0);
    gk_npu_program_destroy(loaded);

    /* Scenario 4: Intentional HMX corruption -> zero user corruption + auto-downgrade to HVX -> PROMOTED_NPU(HVX) */
    gk_npu_program_t *p_hvx = NULL;
    assert(gk_npu_runtime_compile_mil(mil, (uint32_t)mlen, bw.buf, bw.used, &opts,
                                      &p_hvx, &mil_rc, detail) == GK_RT_OK);
    fault_transport_t ft_hmx_bad = {/*corrupt_hmx_only=*/1, 0, 0, 0};
    gk_frpc_client_t hmx_bad_cli = {fault_invoke, &ft_hmx_bad};

    /* Compute reference baseline via client=NULL for exact comparison */
    assert(gk_npu_runtime_exec(p_hvx, NULL, in_v, 1u, ref_v, 1u, &info) == GK_RT_OK);
    /* Pass 1 with corrupted HMX: caller STILL gets exact y_ref_check, state downgrades to HVX_F16! */
    assert(gk_npu_runtime_exec(p_hvx, &hmx_bad_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
    assert(memcmp(y_buf, y_ref_check, sizeof(y_buf)) == 0);
    assert(info.probe_state_after == GK_PROBE_HVX_F16 && info.active_tier_after == GK_PROBE_HVX_F16);
    /* 3 clean HVX passes -> promote to PROMOTED_NPU on active_tier == GK_PROBE_HVX_F16! */
    for (int k = 0; k < 3; ++k) {
        assert(gk_npu_runtime_exec(p_hvx, &hmx_bad_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
    }
    assert(p_hvx->probe.state == GK_PROBE_PROMOTED_NPU && p_hvx->probe.active_tier == GK_PROBE_HVX_F16);
    /* Next pass runs direct HVX fast path (0 CPU ref)! */
    assert(gk_npu_runtime_exec(p_hvx, &hmx_bad_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
    assert(info.used_npu == 1 && info.ran_ref == 0);
    gk_npu_program_destroy(p_hvx);

    /* Scenario 5: Persistent corruption on BOTH tiers -> DEMOTED_FALLBACK with 0 user corruption */
    gk_npu_program_t *p_bad = NULL;
    assert(gk_npu_runtime_compile_mil(mil, (uint32_t)mlen, bw.buf, bw.used, &opts,
                                      &p_bad, &mil_rc, detail) == GK_RT_OK);
    fault_transport_t ft_all_bad = {0, /*corrupt_all=*/1, 0, 0};
    gk_frpc_client_t all_bad_cli = {fault_invoke, &ft_all_bad};
    assert(gk_npu_runtime_exec(p_bad, &all_bad_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
    assert(memcmp(y_buf, y_ref_check, sizeof(y_buf)) == 0);
    assert(info.probe_state_after == GK_PROBE_HVX_F16);
    assert(gk_npu_runtime_exec(p_bad, &all_bad_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
    assert(memcmp(y_buf, y_ref_check, sizeof(y_buf)) == 0);
    assert(info.probe_state_after == GK_PROBE_DEMOTED_FALLBACK);
    uint32_t bad_inv = ft_all_bad.invoke_cnt;
    assert(gk_npu_runtime_exec(p_bad, &all_bad_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_OK);
    assert(ft_all_bad.invoke_cnt == bad_inv); /* 0 NPU calls once demoted */
    gk_npu_program_destroy(p_bad);

    /* Scenario 6: Cache integrity & security rejections + kill-switch bypass */
    uint8_t wrong_hash[32];
    memcpy(wrong_hash, exp_hash, 32u);
    wrong_hash[0] ^= 0x01u;
    assert(gk_npu_cache_load(cache_path, wrong_hash, &opts, &loaded) == GK_RT_ERR_CACHE_INVALID);

    /* Symlink rejected via O_NOFOLLOW */
    assert(symlink(cache_path, link_path) == 0);
    assert(gk_npu_cache_load(link_path, exp_hash, &opts, &loaded) == GK_RT_ERR_CACHE_INVALID);
    (void)unlink(link_path);

    /* Single flipped payload byte rejected via payload_sha256 */
    {
        FILE *f = fopen(cache_path, "r+b");
        assert(f && fseek(f, 140L, SEEK_SET) == 0);
        int ch = fgetc(f);
        assert(ch != EOF && fseek(f, 140L, SEEK_SET) == 0);
        assert(fputc(ch ^ 0xFF, f) != EOF);
        fclose(f);
        assert(gk_npu_cache_load(cache_path, exp_hash, &opts, &loaded) == GK_RT_ERR_CACHE_INVALID);
    }

    /* Truncated file rejected */
    assert(truncate(cache_path, 64) == 0);
    assert(gk_npu_cache_load(cache_path, exp_hash, &opts, &loaded) == GK_RT_ERR_CACHE_INVALID);

    /* Emergency kill-switch file blocks compile, cache load, and exec cleanly */
    int kfd = open(kill_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    assert(kfd >= 0);
    close(kfd);
    assert(gk_npu_runtime_compile_mil(mil, (uint32_t)mlen, bw.buf, bw.used, &opts,
                                      &loaded, &mil_rc, detail) == GK_RT_ERR_DISABLED);
    assert(gk_npu_cache_load(cache_path, exp_hash, &opts, &loaded) == GK_RT_ERR_DISABLED);
    assert(gk_npu_runtime_exec(prog, &local_cli, in_v, 1u, out_v, 1u, &info) == GK_RT_ERR_DISABLED);

    /* Scenario 7: Weightless model (0 bytes of weights -> 64B dummy EXT_BUF[0]) + unsupported op rejection */
    {
        const char *wl_mil =
            "program(1.3) { func main<ios18>(tensor<fp32, [1, 4]> x) { "
            "tensor<fp32, [1, 4]> y = relu(x = x); } -> (y); }";
        gk_npu_program_t *pwl = NULL;
        assert(gk_npu_runtime_compile_mil(wl_mil, (uint32_t)strlen(wl_mil), NULL, 0u, NULL,
                                          &pwl, &mil_rc, detail) == GK_RT_OK);
        float wx[4] = {-2.0f, 3.0f, -1.0f, 5.0f}, wy[4] = {0};
        gaokun_npu_buf_view_t wi[1] = {{(uint8_t *)wx, sizeof(wx)}};
        gaokun_npu_buf_view_t wo[1] = {{(uint8_t *)wy, sizeof(wy)}};
        for (int s = 0; s < 4; ++s) {
            assert(gk_npu_runtime_exec(pwl, &local_cli, wi, 1u, wo, 1u, &info) == GK_RT_OK);
            assert(wy[0] == 0.0f && wy[1] == 3.0f && wy[2] == 0.0f && wy[3] == 5.0f);
        }
        assert(pwl->probe.state == GK_PROBE_PROMOTED_NPU && pwl->npu_fast_calls == 1u);
        /* Overlapping input/output rejected cleanly */
        assert(gk_npu_runtime_exec(pwl, &local_cli, wi, 1u, wi, 1u, &info) == GK_RT_ERR_ARG);

        /* Cached plan carrying profiling flag (bit 0 writes into RO EXT_BUF[0]) MUST be rejected */
        {
            char prof_cache[256];
            snprintf(prof_cache, sizeof(prof_cache), "%s/prof_flag.gknpu", tmpdir);
            gaokun_npu_graph_hdr_t *gh = (gaokun_npu_graph_hdr_t *)pwl->hmx_plan;
            gh->flags = 1u;
            gh->prof_buf_offset = 0u;
            assert(gk_npu_cache_save(pwl, prof_cache) == GK_RT_OK);
            gh->flags = 0u;
            gk_npu_program_t *bad_prof = NULL;
            assert(gk_npu_cache_load(prof_cache, pwl->model_sha256, NULL, &bad_prof) ==
                   GK_RT_ERR_CACHE_INVALID);
            assert(bad_prof == NULL);
            (void)unlink(prof_cache);
        }
        gk_npu_program_destroy(pwl);

        const char *bad_mil =
            "program(1.3) { func main<ios18>(tensor<fp16, [1, is0, 4]> x) { "
            "tensor<fp16, [1, is0, 4]> y = relu(x = x); } -> (y); }";
        assert(gk_npu_runtime_compile_mil(bad_mil, (uint32_t)strlen(bad_mil), NULL, 0u, NULL,
                                          &pwl, &mil_rc, detail) == GK_RT_ERR_COMPILE);
        assert(mil_rc == GK_MIL_ERR_DYNAMIC_SHAPE && strcmp(detail, "is0") == 0);

        /* 16-input + 16-output = 33 EXT_BUFs (> GK_FRPC_MAX_EXT_BUFS=32) MUST fail at compile time */
        const char *too_many_io =
            "program(1.3) { func main<ios18>("
            "tensor<fp32, [1, 2]> i0, tensor<fp32, [1, 2]> i1, tensor<fp32, [1, 2]> i2, tensor<fp32, [1, 2]> i3,"
            "tensor<fp32, [1, 2]> i4, tensor<fp32, [1, 2]> i5, tensor<fp32, [1, 2]> i6, tensor<fp32, [1, 2]> i7,"
            "tensor<fp32, [1, 2]> i8, tensor<fp32, [1, 2]> i9, tensor<fp32, [1, 2]> i10, tensor<fp32, [1, 2]> i11,"
            "tensor<fp32, [1, 2]> i12, tensor<fp32, [1, 2]> i13, tensor<fp32, [1, 2]> i14, tensor<fp32, [1, 2]> i15) {"
            "tensor<fp32, [1, 2]> o0 = relu(x = i0);"
            "} -> (o0, o0, o0, o0, o0, o0, o0, o0, o0, o0, o0, o0, o0, o0, o0, o0); }";
        assert(gk_npu_runtime_compile_mil(too_many_io, (uint32_t)strlen(too_many_io), NULL, 0u, NULL,
                                          &pwl, &mil_rc, detail) == GK_RT_ERR_COMPILE);
        assert(mil_rc == GK_MIL_ERR_LIMIT && strcmp(detail, "ext_buf_limit") == 0);
    }

    (void)unlink(kill_path);
    (void)unlink(cache_path);
    (void)rmdir(tmpdir);
    gk_npu_program_destroy(prog);
    free(bw.buf);
}

int main(void) {
    test_sha256_nist_vectors();
    test_full_e2e_runtime_dualprobe_and_cache();
    puts("PASS npu_l2_runtime_host (SHA-256 NIST, MIL+BLOBFILE->Builder->Runtime DualProbe 3-pass/downgrade/demote/recovery, .gknpu cache integrity, kill-switch)");
    return 0;
}
