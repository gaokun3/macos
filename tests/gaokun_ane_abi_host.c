/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * Host ASan/UBSan test suite for M2 H11ANEIn (ANEDriver) IOKit UserClient ABI
 * and gaokun-aned core state machine (kill-switch bypass, cache hygiene,
 * 24-slot LRU, client disconnect cleanup, 60 s idle reaper, sel 0..6 tunnel,
 * 13-arg FrameDone async completion, IOSurfaceID[255] bounds, BPR64 & QoS).
 */
#include "gaokun_ane_abi.h"
#include "gaokun_aned_core.h"

#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void write_file(const char *path, const uint8_t *data, size_t len) {
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    assert(fd >= 0);
    if (len > 0u) {
        ssize_t w = write(fd, data, len);
        assert(w == (ssize_t)len);
    }
    assert(close(fd) == 0);
}

static void make_dir(const char *path) {
    int rc = mkdir(path, 0755);
    assert(rc == 0 || errno == EEXIST);
}

/* =========================================================================
 * 1. H11ANEIn ABI layout, selector disambiguation, 13-arg FrameDone, bounds
 * ========================================================================= */
static void test_abi_and_send_request_validation(void) {
    assert(sizeof(ANEProgramRequestArgs) == 3152u);
    assert(sizeof(ANEReqCallbackData) == 64u);
    assert(sizeof(gaokun_ane_uc_tunnel_req_t) == 3248u);
    assert(sizeof(gaokun_ane_uc_tunnel_resp_t) == 416u);
    assert(sizeof(gaokun_aned_cache_hdr_t) == 32u);

    /* Valid selectors 0..6; invalid >= 7 */
    for (uint32_t s = 0u; s < 7u; ++s) {
        assert(gaokun_ane_selector_valid(s) == 1);
    }
    assert(gaokun_ane_selector_valid(7u) == 0);
    assert(gaokun_ane_selector_valid(0xffffffffu) == 0);

    /* Selector 2 disambiguation */
    uint64_t sc0[1] = { 0ULL };
    uint64_t sc1[1] = { 1ULL };
    assert(gaokun_ane_is_send_request(2u, 0u, 16u, 0u, NULL) == 0);      /* sync ProgramCreate */
    assert(gaokun_ane_is_send_request(2u, 0u, 16u, 1u, sc0) == 0);       /* sync ProgramCreate */
    assert(gaokun_ane_is_send_request(2u, 1u, 16u, 0u, NULL) == 1);      /* async SendRequest */
    assert(gaokun_ane_is_send_request(2u, 0u, 16u, 1u, sc1) == 1);       /* sync scalar=1 SendRequest */
    assert(gaokun_ane_is_send_request(2u, 0u, 0x820u, 0u, NULL) == 1);   /* full prefix SendRequest */
    assert(gaokun_ane_is_send_request(3u, 1u, 0xC50u, 1u, sc1) == 0);    /* sel 3 is never SendRequest */

    /* Async wakeup rule: ONLY when is_async && !(scalar_in_cnt > 0 && scalar_in[0] == 1) */
    assert(gaokun_ane_requires_async_wakeup(1u, 0u, NULL) == 1);
    assert(gaokun_ane_requires_async_wakeup(1u, 1u, sc0) == 1);
    assert(gaokun_ane_requires_async_wakeup(1u, 1u, sc1) == 0);
    assert(gaokun_ane_requires_async_wakeup(0u, 0u, NULL) == 0);

    /* 13-arg FrameDone asymmetric lo/hi encoding (Pitfall #7) */
    const uint64_t prog  = 0x474B334011223344ULL;
    const uint64_t trans = 0xCAFEBABE99887766ULL;
    uint64_t refs[GAOKUN_ANE_UC_ASYNC_REF_COUNT];
    gaokun_ane_encode_async_refs(refs, prog, trans, 1);
    assert(refs[0] == 0ULL);
    assert(refs[1] == 0x99887766ULL); /* trans LO */
    assert(refs[2] == 0xCAFEBABEULL); /* trans HI */
    assert(refs[3] == 0x474B3340ULL); /* prog  HI (reversed!) */
    assert(refs[4] == 0x11223344ULL); /* prog  LO */
    assert(refs[5] == 0ULL && refs[6] == 0ULL);
    assert(refs[7] == 4ULL);
    for (uint32_t i = 8u; i < 13u; ++i) assert(refs[i] == 0ULL);

    uint64_t dec_prog = 0ULL, dec_trans = 0ULL;
    int dec_ok = 0;
    assert(gaokun_ane_decode_async_refs(refs, 13u, &dec_prog, &dec_trans, &dec_ok) == 1);
    assert(dec_prog == prog && dec_trans == trans && dec_ok == 1);
    /* Wrong arg count rejected */
    assert(gaokun_ane_decode_async_refs(refs, 12u, &dec_prog, &dec_trans, &dec_ok) == 0);
    assert(gaokun_ane_decode_async_refs(refs, 14u, &dec_prog, &dec_trans, &dec_ok) == 0);

    /* Error path encoding */
    gaokun_ane_encode_async_refs(refs, prog, trans, 0);
    assert(refs[0] == 1ULL && refs[7] == 0ULL);
    assert(gaokun_ane_decode_async_refs(refs, 13u, &dec_prog, &dec_trans, &dec_ok) == 1);
    assert(dec_prog == prog && dec_trans == trans && dec_ok == 0);

    /* Sync 64 B callback data */
    ANEReqCallbackData cb;
    gaokun_ane_fill_sync_callback(&cb, prog, trans, 1);
    assert(cb.words[0] == prog && cb.words[1] == trans && cb.words[4] == 0ULL && cb.words[5] == 4ULL);
    gaokun_ane_fill_sync_callback(&cb, prog, trans, 0);
    assert(cb.words[0] == prog && cb.words[1] == trans &&
           cb.words[4] == 0xe00002bcULL && cb.words[5] == 0ULL);

    /* ANEProgramRequestArgs boundary & alias validation */
    ANEProgramRequestArgs raw;
    gaokun_ane_parsed_send_req_t parsed;
    memset(&raw, 0, sizeof(raw));
    raw.programHandle = prog;
    raw.transactionHandle = trans;
    raw.qos = 0x21u;
    raw.procedureIndex = 2u;
    raw.numInputs = 200u;
    raw.numOutputs = 55u; /* exact 255 ceiling! */
    for (uint32_t i = 0u; i < 255u; ++i) {
        raw.surfaceIDs[i] = 1000u + i;
        raw.symbolIndices[i] = i;
    }
    /* Both min prefix (0x820) and full struct (0xC50) must pass */
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_MIN_BYTES, &parsed) == 1);
    assert(parsed.num_inputs == 200u && parsed.num_outputs == 55u && parsed.procedure_index == 2u);
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 1);

    /* Inputs MAY share an IOSurfaceID (e.g. Q==K==V self-attention) */
    raw.surfaceIDs[1] = raw.surfaceIDs[0];
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 1);
    raw.surfaceIDs[1] = 1001u;

    /* Reject truncated (< 0x820) or oversized (> 0xC50) */
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_MIN_BYTES - 1u, &parsed) == 0);
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES + 1u, &parsed) == 0);

    /* Reject programHandle == 0 */
    raw.programHandle = 0ULL;
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 0);
    raw.programHandle = prog;

    /* Reject numInputs == 0, numOutputs == 0, sum == 256, and uint32 wraparound */
    raw.numInputs = 0u;
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 0);
    raw.numInputs = 200u; raw.numOutputs = 0u;
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 0);
    raw.numInputs = 200u; raw.numOutputs = 56u;
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 0);
    raw.numInputs = 0xffffffffu; raw.numOutputs = 2u;
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 0);
    raw.numInputs = 200u; raw.numOutputs = 55u;

    /* Reject null IOSurfaceID == 0 */
    raw.surfaceIDs[254] = 0u;
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 0);
    raw.surfaceIDs[254] = 1254u;

    /* Reject output aliasing input or output aliasing another output */
    raw.surfaceIDs[200] = raw.surfaceIDs[5];
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 0);
    raw.surfaceIDs[200] = 1200u;
    raw.surfaceIDs[254] = raw.surfaceIDs[200];
    assert(gaokun_ane_parse_send_request((const uint8_t *)&raw, GAOKUN_ANE_UC_REQ_FULL_BYTES, &parsed) == 0);

    /* BPR64 row-stride alignment (npu/02 §2: W=197 FP16 -> 394 B -> 448 B) */
    uint32_t stride = 0u;
    assert(gaokun_ane_bpr64_stride(1u, 2u, &stride) == 1 && stride == 64u);
    assert(gaokun_ane_bpr64_stride(7u, 2u, &stride) == 1 && stride == 64u);
    assert(gaokun_ane_bpr64_stride(31u, 2u, &stride) == 1 && stride == 64u);
    assert(gaokun_ane_bpr64_stride(32u, 2u, &stride) == 1 && stride == 64u);
    assert(gaokun_ane_bpr64_stride(33u, 2u, &stride) == 1 && stride == 128u);
    assert(gaokun_ane_bpr64_stride(197u, 2u, &stride) == 1 && stride == 448u);
    assert(gaokun_ane_bpr64_stride(0u, 2u, &stride) == 0);
    assert(gaokun_ane_bpr64_stride(16u, 3u, &stride) == 0);
    assert(gaokun_ane_bpr64_stride(0x80000000u, 2u, &stride) == 0);

    /* QoS thermal & SilentRunning policy (npu/05 §4) */
    uint32_t conc = 0u;
    assert(gaokun_ane_qos_power_cap(0x09u, 0, 0, &conc) == GAOKUN_ANE_POWER_SVS_L1 && conc == 1u);
    assert(gaokun_ane_qos_power_cap(0x11u, 0, 0, &conc) == GAOKUN_ANE_POWER_SVS_L1 && conc == 1u);
    assert(gaokun_ane_qos_power_cap(0x15u, 0, 0, &conc) == GAOKUN_ANE_POWER_NOM && conc == 2u);
    assert(gaokun_ane_qos_power_cap(0x21u, 0, 0, &conc) == GAOKUN_ANE_POWER_TURBO && conc == 2u);
    assert(gaokun_ane_qos_power_cap(0x21u, 1, 0, &conc) == GAOKUN_ANE_POWER_NOM && conc == 2u);
    assert(gaokun_ane_qos_power_cap(0x21u, 0, 1, &conc) == GAOKUN_ANE_POWER_SVS_L1 && conc == 1u);
}

/* =========================================================================
 * 2. Mock backend callbacks for exercising gaokun_aned_core end-to-end
 * ========================================================================= */
typedef struct {
    int      allow_compile;
    int      allow_eval;
    uint32_t compile_in;
    uint32_t compile_out;
    int8_t   compile_qdepth;
    uint32_t last_eval_power_cap;
    uint32_t last_voted_power_cap;
    uint32_t power_vote_calls;
    uint32_t eval_calls;
} MockBackend;

static int mock_compile(void *ctx, const char *model_dir, gaokun_aned_model_format_t fmt,
                        uint32_t qos, gaokun_aned_compile_out_t *out) {
    (void)model_dir; (void)fmt; (void)qos;
    MockBackend *mb = (MockBackend *)ctx;
    if (!mb->allow_compile) {
        out->ane_err_code = GAOKUN_ANE_ERR_NOT_SUPPORTED;
        snprintf(out->detail, sizeof(out->detail), "unsupported dynamic op: while_loop");
        return 0;
    }
    static const uint8_t fake_plan[16] = { 'G', 'K', 'G', 'R', 0, 0, 1, 0, 1, 2, 3, 4, 5, 6, 7, 8 };
    out->num_inputs = mb->compile_in;
    out->num_outputs = mb->compile_out;
    out->queue_depth = mb->compile_qdepth;
    out->plan_data = fake_plan;
    out->plan_bytes = (uint32_t)sizeof(fake_plan);
    return 1;
}

static int mock_eval(void *ctx, const gaokun_ane_parsed_send_req_t *req, uint32_t power_cap) {
    (void)req;
    MockBackend *mb = (MockBackend *)ctx;
    mb->eval_calls++;
    mb->last_eval_power_cap = power_cap;
    return mb->allow_eval;
}

static void mock_power_vote(void *ctx, uint32_t power_cap) {
    MockBackend *mb = (MockBackend *)ctx;
    mb->power_vote_calls++;
    mb->last_voted_power_cap = power_cap;
}

static void test_aned_core_lifecycle_bypass_and_tunnel(void) {
    char tmp_template[] = "/tmp/gaokun_aned_test_XXXXXX";
    char *tmp_root = mkdtemp(tmp_template);
    assert(tmp_root != NULL);

    char bypass_path[512];
    char cache_dir[512];
    char mil_dir[512];
    char esp_dir[512];
    char empty_dir[512];
    char file_buf[512];
    snprintf(bypass_path, sizeof(bypass_path), "%s/gaokun-ane-disabled", tmp_root);
    snprintf(cache_dir, sizeof(cache_dir), "%s/gaokun-ane-cache", tmp_root);
    snprintf(mil_dir, sizeof(mil_dir), "%s/model_mil.mlmodelc", tmp_root);
    snprintf(esp_dir, sizeof(esp_dir), "%s/model_esp.mlmodelc", tmp_root);
    snprintf(empty_dir, sizeof(empty_dir), "%s/model_empty.mlmodelc", tmp_root);
    make_dir(mil_dir);
    make_dir(esp_dir);
    make_dir(empty_dir);
    snprintf(file_buf, sizeof(file_buf), "%s/model.mil", mil_dir);
    write_file(file_buf, (const uint8_t *)"program(1.3) {}", 15u);
    snprintf(file_buf, sizeof(file_buf), "%s/model.espresso.net", esp_dir);
    write_file(file_buf, (const uint8_t *)"{}", 2u);

    /* Relative config paths rejected */
    gaokun_aned_core_t bad_core;
    gaokun_aned_config_t bad_cfg = { "rel/bypass", cache_dir, 0ULL, NULL, NULL, NULL, NULL };
    assert(gaokun_aned_core_init(&bad_core, &bad_cfg) == 0);

    /* Cache ID traversal / injection rejection */
    assert(gaokun_aned_valid_cache_id("valid_model-1.0") == 1);
    assert(gaokun_aned_valid_cache_id("") == 0);
    assert(gaokun_aned_valid_cache_id(".hidden") == 0);
    assert(gaokun_aned_valid_cache_id("../escape") == 0);
    assert(gaokun_aned_valid_cache_id("a..b") == 0);
    assert(gaokun_aned_valid_cache_id("dir/sub") == 0);
    assert(gaokun_aned_valid_cache_id("a\\b") == 0);
    assert(gaokun_aned_valid_cache_id("bad space") == 0);

    /* Model format detection */
    assert(gaokun_aned_detect_model_format(mil_dir) == GAOKUN_ANED_FMT_MLPROGRAM);
    assert(gaokun_aned_detect_model_format(esp_dir) == GAOKUN_ANED_FMT_ESPRESSO);
    assert(gaokun_aned_detect_model_format(empty_dir) == GAOKUN_ANED_FMT_UNKNOWN);

    /* A. Default offline scaffold (NULL backend) MUST fail closed with NotSupported (25) */
    gaokun_aned_core_t offline_core;
    gaokun_aned_config_t offline_cfg = { bypass_path, cache_dir, 0ULL, NULL, NULL, NULL, NULL };
    assert(gaokun_aned_core_init(&offline_core, &offline_cfg) == 1);
    gaokun_aned_disable_self_ane_routing(&offline_core);
    assert(offline_core.self_routing_disabled == 1);
    assert(strcmp(getenv("GAOKUN_ANE_DISABLE_SELF_ROUTE"), "1") == 0);

    gaokun_aned_result_t res;
    gaokun_aned_compile(&offline_core, mil_dir, "m_offline", 0x19u, 1000ULL, &res);
    assert(res.ok == 0 && res.ane_err_code == GAOKUN_ANE_ERR_NOT_SUPPORTED);
    gaokun_aned_compile(&offline_core, empty_dir, "m_empty", 0x19u, 1000ULL, &res);
    assert(res.ok == 0 && res.ane_err_code == GAOKUN_ANE_ERR_FILE_NOT_FOUND);
    gaokun_aned_compile(&offline_core, mil_dir, "../bad", 0x19u, 1000ULL, &res);
    assert(res.ok == 0 && res.ane_err_code == GAOKUN_ANE_ERR_BAD_ARGUMENT);

    /* B. Full lifecycle with mock backend */
    MockBackend mb = { 0, 1, 2u, 1u, 4, 0u, 0u, 0u, 0u };
    gaokun_aned_core_t core;
    gaokun_aned_config_t cfg = {
        bypass_path, cache_dir, 60ULL * 1000000000ULL,
        mock_compile, mock_eval, mock_power_vote, &mb
    };
    assert(gaokun_aned_core_init(&core, &cfg) == 1);

    /* Unsupported op returns NotSupported (25) for CoreML MLComputePlan fallback */
    gaokun_aned_compile(&core, mil_dir, "m_unsupported", 0x19u, 1000ULL, &res);
    assert(res.ok == 0 && res.ane_err_code == GAOKUN_ANE_ERR_NOT_SUPPORTED);
    assert(gaokun_aned_compiled_exists(&core, "m_unsupported") == 0);

    /* Enable compiler -> compile -> disk cache verified -> load -> reload from disk preserves (2, 1, qdepth=4) */
    mb.allow_compile = 1;
    gaokun_aned_compile(&core, mil_dir, "vit_b16_v1", 0x21u, 2000ULL, &res);
    assert(res.ok == 1 && res.num_inputs == 2u && res.num_outputs == 1u && res.queue_depth == 4);
    assert(gaokun_aned_compiled_exists(&core, "vit_b16_v1") == 1);

    /* Load from disk cache ONLY (model_dir == NULL) restores exact metadata */
    gaokun_aned_load(&core, 101ULL, 4242u, NULL, "vit_b16_v1", 0x21u, 3000ULL, &res);
    assert(res.ok == 1 && res.program_handle == GAOKUN_ANE_PROGRAM_HANDLE_BASE);
    assert(res.num_inputs == 2u && res.num_outputs == 1u && res.queue_depth == 4);
    uint64_t h1 = res.program_handle;
    assert(gaokun_aned_resident_count(&core) == 1u);

    /* C. Zero-reboot bypass flag (/private/var/db/gaokun-ane-disabled equivalent) */
    write_file(bypass_path, (const uint8_t *)"1", 1u);
    assert(gaokun_aned_is_bypassed(&core) == 1);
    assert(gaokun_aned_compiled_exists(&core, "vit_b16_v1") == 0);
    gaokun_aned_compile(&core, mil_dir, "vit_b16_v2", 0x21u, 4000ULL, &res);
    assert(res.ok == 0 && res.ane_err_code == GAOKUN_ANE_ERR_NOT_SUPPORTED);
    gaokun_aned_load(&core, 101ULL, 4242u, NULL, "vit_b16_v1", 0x21u, 4000ULL, &res);
    assert(res.ok == 0 && res.ane_err_code == GAOKUN_ANE_ERR_NOT_SUPPORTED);

    /* Tunnel sel 2 async SendRequest while bypassed -> pre-exec rejection:
     * MUST fail synchronously ONLY (kr != 0, send_async == 0, ZERO double-completion!). */
    gaokun_ane_uc_tunnel_req_t treq;
    gaokun_ane_uc_tunnel_resp_t tresp;
    memset(&treq, 0, sizeof(treq));
    treq.req_id = 1ULL;
    treq.client_pid = 4242u;
    treq.selector = GAOKUN_ANE_SEL_PROGRAM_CREATE_OR_SEND;
    treq.is_async = 1u;
    treq.struct_in_sz = GAOKUN_ANE_UC_REQ_FULL_BYTES;
    treq.struct_out_cap = 256u;
    ANEProgramRequestArgs *pargs = (ANEProgramRequestArgs *)treq.struct_in;
    pargs->programHandle = h1;
    pargs->transactionHandle = 0x1122334455667788ULL;
    pargs->qos = 0x21u;
    pargs->numInputs = 2u;
    pargs->numOutputs = 1u;
    pargs->surfaceIDs[0] = 10u;
    pargs->surfaceIDs[1] = 11u;
    pargs->surfaceIDs[2] = 12u;

    gaokun_aned_handle_tunnel_req(&core, &treq, 5000ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_UNSUPPORTED && tresp.send_async == 0u &&
           tresp.async_ref_cnt == 0u && mb.eval_calls == 0u);

    /* Remove bypass flag -> instant resume without daemon restart! */
    assert(unlink(bypass_path) == 0);
    assert(gaokun_aned_is_bypassed(&core) == 0);
    assert(gaokun_aned_compiled_exists(&core, "vit_b16_v1") == 1);

    /* D. Full H11ANEIn sel 0..6 tunnel verification */
    /* sel 0: ANEDeviceOpen echoes prefix */
    gaokun_ane_uc_tunnel_req_t open_req;
    memset(&open_req, 0, sizeof(open_req));
    open_req.req_id = 2ULL; open_req.client_pid = 4242u; open_req.selector = 0u;
    open_req.struct_in_sz = 16u; open_req.struct_out_cap = 64u;
    memcpy(open_req.struct_in, "GAOKUN3_OPEN_MSG", 16u);
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6000ULL, &tresp);
    assert(tresp.kr == 0 && tresp.struct_out_sz == 16u &&
           memcmp(tresp.struct_out, "GAOKUN3_OPEN_MSG", 16u) == 0);

    /* sel 1: ANEDeviceClose -> 0 B */
    open_req.selector = 1u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6100ULL, &tresp);
    assert(tresp.kr == 0 && tresp.struct_out_sz == 0u);

    /* sel 2 (sync create): rejects client_pid==0, allocates tracked slot bound to client_pid, Prepare + Destroy work */
    open_req.selector = 2u; open_req.client_pid = 0u; open_req.struct_in_sz = 8u; open_req.struct_out_cap = 8u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6190ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_BAD_ARGUMENT);
    open_req.client_pid = 4242u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6200ULL, &tresp);
    assert(tresp.kr == 0 && tresp.struct_out_sz == 8u && tresp.send_async == 0u);
    uint64_t created_h = 0ULL;
    memcpy(&created_h, tresp.struct_out, 8u);
    assert(created_h > h1 && gaokun_aned_resident_count(&core) == 2u);
    /* Immediate Prepare + Destroy on created_h succeed for owning PID, fail for PID 0 / foreign PID */
    open_req.selector = 4u; open_req.struct_in_sz = 8u; open_req.struct_out_cap = 64u;
    memcpy(open_req.struct_in, &created_h, 8u);
    open_req.client_pid = 0u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6210ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_NOT_PERMITTED);
    open_req.client_pid = 4242u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6220ULL, &tresp);
    assert(tresp.kr == 0 && tresp.struct_out_sz == 8u);
    open_req.selector = 6u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6230ULL, &tresp);
    assert(tresp.kr == 0 && gaokun_aned_resident_count(&core) == 1u);

    /* sel 4: ANE_ProgramPrepare succeeds for owning PID, rejects foreign PID, PID 0 & unknown handle */
    open_req.selector = 4u; open_req.client_pid = 4242u; open_req.struct_in_sz = 8u; open_req.struct_out_cap = 64u;
    memcpy(open_req.struct_in, &h1, 8u);
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6300ULL, &tresp);
    assert(tresp.kr == 0 && tresp.struct_out_sz == 8u);
    open_req.client_pid = 9999u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6320ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_NOT_PERMITTED);
    open_req.client_pid = 0u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6325ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_NOT_PERMITTED);
    /* sel 6: Destroy by foreign PID or PID 0 must fail NOT_PERMITTED and keep h1 resident */
    open_req.selector = 6u; open_req.client_pid = 9999u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6330ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_NOT_PERMITTED && gaokun_aned_resident_count(&core) == 1u);
    open_req.client_pid = 0u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6335ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_NOT_PERMITTED && gaokun_aned_resident_count(&core) == 1u);
    /* XPC unload with client_id == 0 cannot bypass client 101's slot */
    gaokun_aned_unload(&core, 0ULL, h1, &res);
    assert(res.ok == 0 && res.ane_err_code == GAOKUN_ANE_ERR_ENTITLEMENT && gaokun_aned_resident_count(&core) == 1u);
    open_req.selector = 4u; open_req.client_pid = 4242u;
    uint64_t unknown_h = 0xdeadbeefULL;
    memcpy(open_req.struct_in, &unknown_h, 8u);
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6350ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_NOT_FOUND);

    /* Reject malformed tunnel envelopes (oversized struct_in_sz or scalar_in_cnt > 8) */
    open_req.struct_in_sz = GAOKUN_ANE_UC_REQ_FULL_BYTES + 1u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6360ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_BAD_ARGUMENT);
    open_req.struct_in_sz = 8u; open_req.scalar_in_cnt = 9u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6370ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_BAD_ARGUMENT);
    open_req.scalar_in_cnt = 0u;

    /* sel 5: ANE_ProgramMemoryMapRequest */
    open_req.selector = 5u; open_req.struct_in_sz = 32u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 6400ULL, &tresp);
    assert(tresp.kr == 0);

    /* sel 2 async SendRequest: succeeds, fills 64 B sync cb AND exact 13-arg FrameDone async_refs */
    treq.req_id = 10ULL;
    gaokun_aned_handle_tunnel_req(&core, &treq, 7000ULL, &tresp);
    assert(tresp.kr == 0 && tresp.struct_out_sz == 64u && tresp.send_async == 1u &&
           tresp.async_ref_cnt == 13u && tresp.async_status == 0);
    assert(mb.eval_calls == 1u && mb.last_eval_power_cap == GAOKUN_ANE_POWER_TURBO);
    uint64_t dec_p = 0ULL, dec_t = 0ULL;
    int dec_ok = 0;
    assert(gaokun_ane_decode_async_refs(tresp.async_refs, tresp.async_ref_cnt, &dec_p, &dec_t, &dec_ok) == 1);
    assert(dec_p == h1 && dec_t == 0x1122334455667788ULL && dec_ok == 1);

    /* sel 2 async SendRequest where eval_fn executes and returns failure ->
     * kr == KR_SUCCESS + single async FrameDone error (NO double-completion!). */
    mb.allow_eval = 0;
    treq.req_id = 101ULL;
    gaokun_aned_handle_tunnel_req(&core, &treq, 7050ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_SUCCESS && tresp.send_async == 1u &&
           tresp.async_ref_cnt == 13u && tresp.async_status == GAOKUN_ANE_KR_ERROR &&
           tresp.async_refs[0] == 1ULL && tresp.async_refs[7] == 0ULL && mb.eval_calls == 2u);
    mb.allow_eval = 1;

    /* Foreign PID or PID 0 SendRequest rejected synchronously (NO async double-completion) */
    treq.client_pid = 9999u;
    gaokun_aned_handle_tunnel_req(&core, &treq, 7100ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_NOT_PERMITTED && tresp.send_async == 0u && mb.eval_calls == 2u);
    treq.client_pid = 0u;
    gaokun_aned_handle_tunnel_req(&core, &treq, 7110ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_NOT_PERMITTED && tresp.send_async == 0u && mb.eval_calls == 2u);
    treq.client_pid = 4242u;

    /* sel 2 sync scalar[0]==1 SendRequest: succeeds, NO async wakeup */
    treq.req_id = 11ULL;
    treq.is_async = 1u;
    treq.scalar_in_cnt = 1u;
    treq.scalar_in[0] = 1ULL;
    pargs->qos = 0x09u; /* background -> SVS_L1 */
    gaokun_aned_handle_tunnel_req(&core, &treq, 7500ULL, &tresp);
    assert(tresp.kr == 0 && tresp.send_async == 0u && tresp.async_ref_cnt == 0u &&
           tresp.struct_out_sz == 64u && mb.last_eval_power_cap == GAOKUN_ANE_POWER_SVS_L1);

    /* Mismatched input/output count vs loaded model fails closed synchronously (send_async == 0) */
    treq.scalar_in_cnt = 0u;
    pargs->numInputs = 1u;
    pargs->surfaceIDs[1] = 12u;
    gaokun_aned_handle_tunnel_req(&core, &treq, 7600ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_BAD_ARGUMENT && tresp.send_async == 0u);

    /* Invalid selector 7 rejected */
    open_req.selector = 7u;
    gaokun_aned_handle_tunnel_req(&core, &open_req, 7700ULL, &tresp);
    assert(tresp.kr == GAOKUN_ANE_KR_UNSUPPORTED);

    /* E. Corrupt on-disk .gknpu rejected fail-closed */
    char cpath[512];
    assert(gaokun_aned_cache_file_path(&core, "vit_b16_v1", cpath, sizeof(cpath)) == 1);
    write_file(cpath, (const uint8_t *)"CORRUPT", 7u);
    assert(gaokun_aned_compiled_exists(&core, "vit_b16_v1") == 0);

    /* Restore clean cache artifact, test 24-slot LRU eviction, client disconnect & 60 s idle reaper */
    gaokun_aned_compile(&core, mil_dir, "vit_b16_v1", 0x19u, 8000ULL, &res);
    assert(res.ok == 1);
    /* Fill remaining 23 slots + trigger 2 LRU evictions */
    for (uint32_t i = 0u; i < 25u; ++i) {
        gaokun_aned_load(&core, 200ULL + (i % 2u), 5000u + (i % 2u), NULL, "vit_b16_v1", 0x19u, 10000ULL + i * 100ULL, &res);
        assert(res.ok == 1);
    }
    assert(gaokun_aned_resident_count(&core) == GAOKUN_ANE_MAX_RESIDENT_MODELS);
    assert(core.stats.lru_evictions == 2u);

    /* Client 200 disconnects -> all its handles released automatically */
    uint32_t freed = gaokun_aned_client_disconnected(&core, 200ULL);
    assert(freed > 0u && gaokun_aned_resident_count(&core) == GAOKUN_ANE_MAX_RESIDENT_MODELS - freed);

    /* Protect inflight slot during unload, disconnect, and 60 s idle reap, then drop power to SLEEP */
    int pinned_idx = -1;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (core.slots[i].in_use) {
            core.slots[i].inflight = 1u;
            pinned_idx = (int)i;
            break;
        }
    }
    assert(pinned_idx >= 0);
    uint64_t pinned_h = core.slots[pinned_idx].program_handle;
    uint64_t pinned_cid = core.slots[pinned_idx].client_id;
    /* Unload & client_disconnected MUST refuse/defer freeing an in-flight slot */
    gaokun_aned_unload(&core, pinned_cid, pinned_h, &res);
    assert(res.ok == 0 && res.ane_err_code == GAOKUN_ANE_ERR_REQUEST_CANCELLED &&
           core.slots[pinned_idx].in_use == 1);
    (void)gaokun_aned_client_disconnected(&core, pinned_cid);
    assert(core.slots[pinned_idx].in_use == 1 && core.slots[pinned_idx].pending_release == 1);

    uint64_t after_60s = 10000ULL + 25ULL * 100ULL + 60ULL * 1000000000ULL + 1ULL;
    uint32_t reaped1 = gaokun_aned_reap_idle(&core, after_60s);
    assert(gaokun_aned_resident_count(&core) == 1u);
    assert(core.slots[pinned_idx].in_use == 1);
    (void)reaped1;
    /* Release inflight -> reap immediately cleans pending_release slot and votes SLEEP */
    core.slots[pinned_idx].inflight = 0u;
    uint32_t reaped2 = gaokun_aned_reap_idle(&core, after_60s);
    assert(reaped2 == 1u && gaokun_aned_resident_count(&core) == 0u);
    assert(core.current_power_cap == GAOKUN_ANE_POWER_SLEEP && mb.last_voted_power_cap == GAOKUN_ANE_POWER_SLEEP);
    assert(gaokun_aned_compiled_exists(&core, "vit_b16_v1") == 1);

    /* Shared client_id allocator across listeners always yields unique non-zero IDs */
    uint64_t c1 = gaokun_aned_alloc_client_id(&core);
    uint64_t c2 = gaokun_aned_alloc_client_id(&core);
    uint64_t c3 = gaokun_aned_alloc_client_id(&core);
    assert(c1 != 0ULL && c2 == c1 + 1ULL && c3 == c2 + 1ULL);

    /* Purge removes disk artifact cleanly */
    assert(gaokun_aned_purge_cache_id(&core, "vit_b16_v1") == 1);
    assert(gaokun_aned_compiled_exists(&core, "vit_b16_v1") == 0);

    /* Cleanup temp directory */
    snprintf(file_buf, sizeof(file_buf), "%s/model.mil", mil_dir); unlink(file_buf); rmdir(mil_dir);
    snprintf(file_buf, sizeof(file_buf), "%s/model.espresso.net", esp_dir); unlink(file_buf); rmdir(esp_dir);
    rmdir(empty_dir);
    rmdir(cache_dir);
    rmdir(tmp_root);
}

int main(void) {
    test_abi_and_send_request_validation();
    test_aned_core_lifecycle_bypass_and_tunnel();
    puts("PASS gaokun_ane_abi_host");
    return 0;
}
