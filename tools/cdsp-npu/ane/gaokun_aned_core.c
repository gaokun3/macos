/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "gaokun_aned_core.h"

#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static void set_detail(char dst[GAOKUN_ANED_MAX_DETAIL], const char *msg) {
    if (!dst) return;
    if (!msg) {
        dst[0] = '\0';
        return;
    }
    snprintf(dst, GAOKUN_ANED_MAX_DETAIL, "%s", msg);
}

static void set_fail(gaokun_aned_result_t *out, int32_t code, const char *detail) {
    memset(out, 0, sizeof(*out));
    out->ok = 0;
    out->ane_err_code = code;
    set_detail(out->detail, detail);
}

static int ensure_dir_exists(const char *path) {
    if (!path || path[0] == '\0') return 0;
    struct stat st;
    if (stat(path, &st) == 0) {
        return S_ISDIR(st.st_mode) ? 1 : 0;
    }
    if (mkdir(path, 0750) == 0) {
        return 1;
    }
    return errno == EEXIST;
}

static uint64_t g_atomic_tmp_seq = 0ULL;

static int write_cache_file_atomic(const char *path,
                                   const gaokun_aned_cache_hdr_t *hdr,
                                   const uint8_t *plan,
                                   size_t plan_len) {
    char tmp[GAOKUN_ANED_MAX_PATH + 48u];
    uint64_t seq = __atomic_add_fetch(&g_atomic_tmp_seq, 1ULL, __ATOMIC_RELAXED);
    int n = snprintf(tmp, sizeof(tmp), "%s.tmp.%ld.%llu",
                     path, (long)getpid(), (unsigned long long)seq);
    if (n < 0 || (size_t)n >= sizeof(tmp)) {
        return 0;
    }
    int fd = open(tmp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW, 0640);
    if (fd < 0) {
        return 0;
    }
    const uint8_t *parts[2] = { (const uint8_t *)hdr, plan };
    const size_t lens[2] = { sizeof(*hdr), plan_len };
    for (int p = 0; p < 2; ++p) {
        size_t off = 0u;
        while (off < lens[p]) {
            ssize_t w = write(fd, parts[p] + off, lens[p] - off);
            if (w < 0) {
                if (errno == EINTR) continue;
                close(fd);
                unlink(tmp);
                return 0;
            }
            off += (size_t)w;
        }
    }
    if (close(fd) != 0) {
        unlink(tmp);
        return 0;
    }
    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return 0;
    }
    return 1;
}

static int read_cache_header(const char *path, gaokun_aned_cache_hdr_t *out_hdr) {
    if (!path || !out_hdr) return 0;
    int fd = open(path, O_RDONLY | O_NOFOLLOW);
    if (fd < 0) return 0;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < (off_t)sizeof(*out_hdr)) {
        close(fd);
        return 0;
    }
    gaokun_aned_cache_hdr_t hdr;
    size_t got = 0u;
    while (got < sizeof(hdr)) {
        ssize_t r = read(fd, ((uint8_t *)&hdr) + got, sizeof(hdr) - got);
        if (r < 0) {
            if (errno == EINTR) continue;
            close(fd);
            return 0;
        }
        if (r == 0) {
            close(fd);
            return 0;
        }
        got += (size_t)r;
    }
    close(fd);

    if (hdr.magic != GAOKUN_ANED_CACHE_MAGIC || hdr.version != GAOKUN_ANED_CACHE_VERSION) {
        return 0;
    }
    if (hdr.num_inputs == 0u || hdr.num_outputs == 0u ||
        (uint64_t)hdr.num_inputs + (uint64_t)hdr.num_outputs > GAOKUN_ANE_UC_MAX_SURFACES ||
        hdr.queue_depth <= 0) {
        return 0;
    }
    uint64_t expected_size = (uint64_t)sizeof(hdr) + (uint64_t)hdr.plan_bytes;
    if ((uint64_t)st.st_size != expected_size) {
        return 0;
    }
    *out_hdr = hdr;
    return 1;
}

static void vote_power(gaokun_aned_core_t *core, uint32_t cap) {
    core->current_power_cap = cap;
    if (core->power_vote_fn) {
        core->power_vote_fn(core->backend_ctx, cap);
    }
}

void gaokun_aned_disable_self_ane_routing(gaokun_aned_core_t *core) {
    /* Pitfall #8: prevent any in-process CoreML/Espresso CPU reference check
     * from routing back into gaokun-aned over XPC/H11ANEIn. */
    setenv("GAOKUN_ANE_DISABLE_SELF_ROUTE", "1", 1);
    setenv("ESPRESSO_DISABLE_ANE", "1", 1);
    if (core) {
        core->self_routing_disabled = 1;
    }
}

int gaokun_aned_core_init(gaokun_aned_core_t *core, const gaokun_aned_config_t *cfg) {
    if (!core) return 0;
    memset(core, 0, sizeof(*core));

    const char *bypass = (cfg && cfg->bypass_flag_path && cfg->bypass_flag_path[0])
                             ? cfg->bypass_flag_path
                             : GAOKUN_ANE_BYPASS_FLAG_PATH;
    const char *cache = (cfg && cfg->cache_dir && cfg->cache_dir[0])
                            ? cfg->cache_dir
                            : GAOKUN_ANE_CACHE_DIR;

    if (bypass[0] != '/' || cache[0] != '/') {
        return 0;
    }

    int nb = snprintf(core->bypass_flag_path, sizeof(core->bypass_flag_path), "%s", bypass);
    int nc = snprintf(core->cache_dir, sizeof(core->cache_dir), "%s", cache);
    if (nb <= 0 || (size_t)nb >= sizeof(core->bypass_flag_path) ||
        nc <= 0 || (size_t)nc >= sizeof(core->cache_dir)) {
        return 0;
    }

    core->idle_reap_ns = (cfg && cfg->idle_reap_ns != 0ULL)
                             ? cfg->idle_reap_ns
                             : GAOKUN_ANE_IDLE_REAP_NS;
    core->next_program_handle = GAOKUN_ANE_PROGRAM_HANDLE_BASE;
    core->next_client_id = 1ULL;
    core->current_power_cap = GAOKUN_ANE_POWER_SLEEP;
    if (cfg) {
        core->compile_fn    = cfg->compile_fn;
        core->eval_fn       = cfg->eval_fn;
        core->power_vote_fn = cfg->power_vote_fn;
        core->backend_ctx   = cfg->backend_ctx;
    }

    /* Best-effort creation for custom test cache dirs; non-fatal if /private/var/db is unprivileged. */
    (void)ensure_dir_exists(core->cache_dir);
    return 1;
}

uint64_t gaokun_aned_alloc_client_id(gaokun_aned_core_t *core) {
    if (!core) return 0ULL;
    uint64_t cid = __atomic_fetch_add(&core->next_client_id, 1ULL, __ATOMIC_RELAXED);
    if (cid == 0ULL) {
        cid = __atomic_fetch_add(&core->next_client_id, 1ULL, __ATOMIC_RELAXED);
    }
    return cid;
}

int gaokun_aned_is_bypassed(const gaokun_aned_core_t *core) {
    if (!core || core->bypass_flag_path[0] == '\0') return 1;
    return access(core->bypass_flag_path, F_OK) == 0 ? 1 : 0;
}

int gaokun_aned_valid_cache_id(const char *cache_id) {
    if (!cache_id || cache_id[0] == '\0' || cache_id[0] == '.') {
        return 0;
    }
    size_t len = 0u;
    for (const unsigned char *p = (const unsigned char *)cache_id; *p != '\0'; ++p) {
        unsigned char c = *p;
        int ok = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                 (c >= '0' && c <= '9') || c == '_' || c == '-' || c == '.';
        if (!ok) return 0;
        if (c == '.' && p[1] == '.') return 0;
        len++;
        if (len > GAOKUN_ANED_MAX_CACHE_ID) return 0;
    }
    return len > 0u;
}

int gaokun_aned_cache_file_path(const gaokun_aned_core_t *core,
                                const char *cache_id,
                                char *out_path,
                                size_t out_cap) {
    if (!core || !out_path || out_cap == 0u || !gaokun_aned_valid_cache_id(cache_id)) {
        return 0;
    }
    int n = snprintf(out_path, out_cap, "%s/%s.gknpu", core->cache_dir, cache_id);
    return (n > 0 && (size_t)n < out_cap) ? 1 : 0;
}

gaokun_aned_model_format_t gaokun_aned_detect_model_format(const char *model_dir) {
    if (!model_dir || model_dir[0] == '\0') {
        return GAOKUN_ANED_FMT_UNKNOWN;
    }
    char probe[GAOKUN_ANED_MAX_PATH];
    struct stat st;
    int n = snprintf(probe, sizeof(probe), "%s/model.mil", model_dir);
    if (n > 0 && (size_t)n < sizeof(probe) && stat(probe, &st) == 0 && S_ISREG(st.st_mode)) {
        return GAOKUN_ANED_FMT_MLPROGRAM;
    }
    n = snprintf(probe, sizeof(probe), "%s/model.espresso.net", model_dir);
    if (n > 0 && (size_t)n < sizeof(probe) && stat(probe, &st) == 0 && S_ISREG(st.st_mode)) {
        return GAOKUN_ANED_FMT_ESPRESSO;
    }
    return GAOKUN_ANED_FMT_UNKNOWN;
}

/* Simple deterministic FNV-1a 64-bit hash to synthesize safe cache IDs when omitted. */
static void derive_cache_id(const char *model_dir, char out[GAOKUN_ANED_MAX_CACHE_ID + 1u]) {
    uint64_t h = 14695981039346656037ULL;
    for (const unsigned char *p = (const unsigned char *)model_dir; p && *p; ++p) {
        h ^= (uint64_t)(*p);
        h *= 1099511628211ULL;
    }
    snprintf(out, GAOKUN_ANED_MAX_CACHE_ID + 1u, "gk3_%016llx", (unsigned long long)h);
}

static gaokun_aned_resident_slot_t *find_slot_by_handle(gaokun_aned_core_t *core,
                                                        uint64_t program_handle) {
    if (!core || program_handle == 0ULL) return NULL;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (core->slots[i].in_use && core->slots[i].program_handle == program_handle) {
            return &core->slots[i];
        }
    }
    return NULL;
}

static gaokun_aned_resident_slot_t *alloc_resident_slot(gaokun_aned_core_t *core) {
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (!core->slots[i].in_use) {
            return &core->slots[i];
        }
    }
    /* LRU eviction among non-inflight slots. */
    gaokun_aned_resident_slot_t *victim = NULL;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (core->slots[i].inflight != 0u) continue;
        if (!victim || core->slots[i].last_used_ns < victim->last_used_ns) {
            victim = &core->slots[i];
        }
    }
    if (victim) {
        memset(victim, 0, sizeof(*victim));
        core->stats.lru_evictions++;
    }
    return victim;
}

void gaokun_aned_compile(gaokun_aned_core_t *core,
                         const char *model_dir,
                         const char *requested_cache_id,
                         uint32_t qos,
                         uint64_t now_ns,
                         gaokun_aned_result_t *out) {
    if (!core || !out) return;
    if (gaokun_aned_is_bypassed(core)) {
        core->stats.compile_bypassed++;
        set_fail(out, GAOKUN_ANE_ERR_NOT_SUPPORTED, "gaokun-ane bypassed via disable flag");
        return;
    }
    if (!model_dir || model_dir[0] == '\0') {
        core->stats.compile_fail++;
        set_fail(out, GAOKUN_ANE_ERR_INVALID_MODEL, "missing model directory");
        return;
    }

    char cache_id[GAOKUN_ANED_MAX_CACHE_ID + 1u];
    if (requested_cache_id && requested_cache_id[0] != '\0') {
        if (!gaokun_aned_valid_cache_id(requested_cache_id)) {
            core->stats.compile_fail++;
            set_fail(out, GAOKUN_ANE_ERR_BAD_ARGUMENT, "invalid cache identifier");
            return;
        }
        snprintf(cache_id, sizeof(cache_id), "%s", requested_cache_id);
    } else {
        derive_cache_id(model_dir, cache_id);
    }

    gaokun_aned_model_format_t fmt = gaokun_aned_detect_model_format(model_dir);
    if (fmt == GAOKUN_ANED_FMT_UNKNOWN) {
        core->stats.compile_fail++;
        set_fail(out, GAOKUN_ANE_ERR_FILE_NOT_FOUND, "no model.mil or model.espresso.net found");
        return;
    }

    if (!core->compile_fn) {
        /* Fail-closed M2 offline scaffold: forces CoreML MLComputePlan to fall back cleanly. */
        core->stats.compile_fail++;
        set_fail(out, GAOKUN_ANE_ERR_NOT_SUPPORTED,
                 "gaokun-aned offline scaffold: compiler backend not attached");
        return;
    }

    gaokun_aned_compile_out_t comp;
    memset(&comp, 0, sizeof(comp));
    int ok = core->compile_fn(core->backend_ctx, model_dir, fmt, qos, &comp);
    if (!ok || comp.num_inputs == 0u || comp.num_outputs == 0u ||
        (uint64_t)comp.num_inputs + (uint64_t)comp.num_outputs > GAOKUN_ANE_UC_MAX_SURFACES) {
        core->stats.compile_fail++;
        int32_t err = comp.ane_err_code ? comp.ane_err_code : GAOKUN_ANE_ERR_NOT_SUPPORTED;
        set_fail(out, err, comp.detail[0] ? comp.detail : "model rejected by NPU compiler");
        return;
    }

    char cache_path[GAOKUN_ANED_MAX_PATH];
    if (!ensure_dir_exists(core->cache_dir) ||
        !gaokun_aned_cache_file_path(core, cache_id, cache_path, sizeof(cache_path))) {
        core->stats.compile_fail++;
        set_fail(out, GAOKUN_ANE_ERR_FILE_ACCESS, "unable to prepare cache path");
        return;
    }
    int8_t qdepth = comp.queue_depth > 0 ? comp.queue_depth : 1;
    gaokun_aned_cache_hdr_t hdr;
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = GAOKUN_ANED_CACHE_MAGIC;
    hdr.version = GAOKUN_ANED_CACHE_VERSION;
    hdr.num_inputs = comp.num_inputs;
    hdr.num_outputs = comp.num_outputs;
    hdr.queue_depth = qdepth;
    const uint8_t *payload = (comp.plan_data && comp.plan_bytes > 0u) ? comp.plan_data : NULL;
    size_t payload_len = payload ? (size_t)comp.plan_bytes : 0u;
    hdr.plan_bytes = (uint32_t)payload_len;
    if (!write_cache_file_atomic(cache_path, &hdr, payload, payload_len)) {
        core->stats.compile_fail++;
        set_fail(out, GAOKUN_ANE_ERR_FILE_ACCESS, "failed writing compiled cache artifact");
        return;
    }

    memset(out, 0, sizeof(*out));
    out->ok = 1;
    out->num_inputs = comp.num_inputs;
    out->num_outputs = comp.num_outputs;
    out->queue_depth = qdepth;
    snprintf(out->cache_id, sizeof(out->cache_id), "%s", cache_id);
    core->last_activity_ns = now_ns;
    core->stats.compile_ok++;
}

void gaokun_aned_load(gaokun_aned_core_t *core,
                      uint64_t client_id,
                      uint32_t owner_pid,
                      const char *model_dir,
                      const char *cache_id,
                      uint32_t qos,
                      uint64_t now_ns,
                      gaokun_aned_result_t *out) {
    if (!core || !out) return;
    if (gaokun_aned_is_bypassed(core)) {
        core->stats.load_fail++;
        set_fail(out, GAOKUN_ANE_ERR_NOT_SUPPORTED, "gaokun-ane bypassed via disable flag");
        return;
    }

    char resolved_id[GAOKUN_ANED_MAX_CACHE_ID + 1u];
    resolved_id[0] = '\0';
    uint32_t num_in = 1u;
    uint32_t num_out = 1u;
    int8_t qdepth = 1;

    if (cache_id && cache_id[0] != '\0') {
        if (!gaokun_aned_valid_cache_id(cache_id)) {
            core->stats.load_fail++;
            set_fail(out, GAOKUN_ANE_ERR_BAD_ARGUMENT, "invalid cache identifier");
            return;
        }
        snprintf(resolved_id, sizeof(resolved_id), "%s", cache_id);
    }

    int have_cache = 0;
    if (resolved_id[0] != '\0') {
        char cpath[GAOKUN_ANED_MAX_PATH];
        gaokun_aned_cache_hdr_t chdr;
        if (gaokun_aned_cache_file_path(core, resolved_id, cpath, sizeof(cpath)) &&
            read_cache_header(cpath, &chdr)) {
            have_cache = 1;
            num_in = chdr.num_inputs;
            num_out = chdr.num_outputs;
            qdepth = chdr.queue_depth;
        }
    }
    if (!have_cache) {
        if (!model_dir || model_dir[0] == '\0') {
            core->stats.load_fail++;
            set_fail(out, GAOKUN_ANE_ERR_MODEL_ID_NOT_FOUND, "compiled model not cached");
            return;
        }
        gaokun_aned_result_t cres;
        gaokun_aned_compile(core, model_dir, resolved_id[0] ? resolved_id : NULL, qos, now_ns, &cres);
        if (!cres.ok) {
            core->stats.load_fail++;
            *out = cres;
            return;
        }
        snprintf(resolved_id, sizeof(resolved_id), "%s", cres.cache_id);
        num_in = cres.num_inputs;
        num_out = cres.num_outputs;
        qdepth = cres.queue_depth;
    }

    gaokun_aned_resident_slot_t *slot = alloc_resident_slot(core);
    if (!slot) {
        core->stats.load_fail++;
        set_fail(out, GAOKUN_ANE_ERR_PROGRAM_LOAD, "all resident model slots busy");
        return;
    }

    uint64_t handle = core->next_program_handle++;
    if (handle == 0ULL) handle = core->next_program_handle++;

    memset(slot, 0, sizeof(*slot));
    slot->in_use = 1;
    slot->program_handle = handle;
    slot->client_id = client_id;
    slot->owner_pid = owner_pid;
    slot->last_used_ns = now_ns;
    slot->num_inputs = num_in;
    slot->num_outputs = num_out;
    slot->queue_depth = qdepth;
    snprintf(slot->cache_id, sizeof(slot->cache_id), "%s", resolved_id);

    core->last_activity_ns = now_ns;
    core->stats.load_ok++;

    memset(out, 0, sizeof(*out));
    out->ok = 1;
    out->program_handle = handle;
    out->intermediate_buffer_handle = 0ULL;
    out->num_inputs = num_in;
    out->num_outputs = num_out;
    out->queue_depth = qdepth;
    snprintf(out->cache_id, sizeof(out->cache_id), "%s", resolved_id);
}

void gaokun_aned_unload(gaokun_aned_core_t *core,
                        uint64_t client_id,
                        uint64_t program_handle,
                        gaokun_aned_result_t *out) {
    if (!core || !out) return;
    gaokun_aned_resident_slot_t *slot = find_slot_by_handle(core, program_handle);
    if (!slot) {
        set_fail(out, GAOKUN_ANE_ERR_MODEL_ID_NOT_FOUND, "programHandle not found");
        return;
    }
    if (slot->client_id != 0ULL && slot->client_id != client_id) {
        set_fail(out, GAOKUN_ANE_ERR_ENTITLEMENT, "programHandle owned by another client");
        return;
    }
    if (slot->inflight != 0u) {
        set_fail(out, GAOKUN_ANE_ERR_REQUEST_CANCELLED, "programHandle has in-flight requests");
        return;
    }
    memset(slot, 0, sizeof(*slot));
    core->stats.unload_count++;
    memset(out, 0, sizeof(*out));
    out->ok = 1;
}

int gaokun_aned_compiled_exists(const gaokun_aned_core_t *core, const char *cache_id) {
    if (!core || gaokun_aned_is_bypassed(core)) return 0;
    char path[GAOKUN_ANED_MAX_PATH];
    gaokun_aned_cache_hdr_t hdr;
    if (!gaokun_aned_cache_file_path(core, cache_id, path, sizeof(path))) {
        return 0;
    }
    return read_cache_header(path, &hdr);
}

int gaokun_aned_purge_cache_id(gaokun_aned_core_t *core, const char *cache_id) {
    if (!core || !gaokun_aned_valid_cache_id(cache_id)) return 0;
    char path[GAOKUN_ANED_MAX_PATH];
    if (!gaokun_aned_cache_file_path(core, cache_id, path, sizeof(path))) {
        return 0;
    }
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (core->slots[i].in_use && core->slots[i].inflight == 0u &&
            strcmp(core->slots[i].cache_id, cache_id) == 0) {
            memset(&core->slots[i], 0, sizeof(core->slots[i]));
        }
    }
    return unlink(path) == 0 ? 1 : 0;
}

uint32_t gaokun_aned_client_disconnected(gaokun_aned_core_t *core, uint64_t client_id) {
    if (!core || client_id == 0ULL) return 0u;
    uint32_t freed = 0u;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (core->slots[i].in_use && core->slots[i].client_id == client_id) {
            if (core->slots[i].inflight != 0u) {
                /* Defer teardown until active eval finishes (zero UAF). */
                core->slots[i].pending_release = 1;
            } else {
                memset(&core->slots[i], 0, sizeof(core->slots[i]));
                freed++;
            }
        }
    }
    core->stats.client_disconnect_cleanups += freed;
    return freed;
}

uint32_t gaokun_aned_reap_idle(gaokun_aned_core_t *core, uint64_t now_ns) {
    if (!core) return 0u;
    uint32_t reaped = 0u;
    uint32_t total_inflight = 0u;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        gaokun_aned_resident_slot_t *s = &core->slots[i];
        if (!s->in_use) continue;
        total_inflight += s->inflight;
        if (s->inflight == 0u &&
            (s->pending_release ||
             (now_ns >= s->last_used_ns && (now_ns - s->last_used_ns) >= core->idle_reap_ns))) {
            memset(s, 0, sizeof(*s));
            reaped++;
        }
    }
    core->stats.idle_reaps += reaped;
    if (total_inflight == 0u && now_ns >= core->last_activity_ns &&
        (now_ns - core->last_activity_ns) >= core->idle_reap_ns &&
        core->current_power_cap != GAOKUN_ANE_POWER_SLEEP) {
        vote_power(core, GAOKUN_ANE_POWER_SLEEP);
    }
    return reaped;
}

uint32_t gaokun_aned_resident_count(const gaokun_aned_core_t *core) {
    if (!core) return 0u;
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < GAOKUN_ANE_MAX_RESIDENT_MODELS; ++i) {
        if (core->slots[i].in_use) n++;
    }
    return n;
}

void gaokun_aned_handle_tunnel_req(gaokun_aned_core_t *core,
                                   const gaokun_ane_uc_tunnel_req_t *req,
                                   uint64_t now_ns,
                                   gaokun_ane_uc_tunnel_resp_t *resp) {
    if (!core || !req || !resp) return;
    memset(resp, 0, sizeof(*resp));
    resp->req_id = req->req_id;
    core->stats.tunnel_requests++;

    if (!gaokun_ane_selector_valid(req->selector)) {
        resp->kr = GAOKUN_ANE_KR_UNSUPPORTED;
        core->stats.tunnel_errors++;
        return;
    }
    if (req->struct_in_sz > sizeof(req->struct_in) || req->scalar_in_cnt > 8u) {
        resp->kr = GAOKUN_ANE_KR_BAD_ARGUMENT;
        core->stats.tunnel_errors++;
        return;
    }

    uint32_t scalar_cnt = req->scalar_in_cnt;
    uint64_t scalars[8];
    memcpy(scalars, req->scalar_in, sizeof(scalars));

    switch (req->selector) {
    case GAOKUN_ANE_SEL_DEVICE_OPEN: {
        uint32_t copy_sz = req->struct_in_sz;
        if (copy_sz > req->struct_out_cap) copy_sz = req->struct_out_cap;
        if (copy_sz > sizeof(resp->struct_out)) copy_sz = (uint32_t)sizeof(resp->struct_out);
        if (copy_sz > sizeof(req->struct_in)) copy_sz = (uint32_t)sizeof(req->struct_in);
        if (copy_sz > 0u) {
            memcpy(resp->struct_out, req->struct_in, copy_sz);
        }
        resp->struct_out_sz = copy_sz;
        resp->kr = GAOKUN_ANE_KR_SUCCESS;
        return;
    }

    case GAOKUN_ANE_SEL_DEVICE_CLOSE:
        resp->struct_out_sz = 0u;
        resp->kr = GAOKUN_ANE_KR_SUCCESS;
        return;

    case GAOKUN_ANE_SEL_PROGRAM_CREATE_OR_SEND:
        if (gaokun_ane_is_send_request(req->selector, req->is_async, req->struct_in_sz,
                                       scalar_cnt, scalars)) {
            int want_async = gaokun_ane_requires_async_wakeup(req->is_async, scalar_cnt, scalars);
            gaokun_ane_parsed_send_req_t parsed;
            if (!gaokun_ane_parse_send_request(req->struct_in, req->struct_in_sz, &parsed)) {
                resp->kr = GAOKUN_ANE_KR_BAD_ARGUMENT;
                core->stats.tunnel_errors++;
                core->stats.eval_fail++;
                return;
            }

            int eval_ran = 0;
            int eval_ok = 0;
            int32_t fail_kr = GAOKUN_ANE_KR_ERROR;

            if (gaokun_aned_is_bypassed(core)) {
                fail_kr = GAOKUN_ANE_KR_UNSUPPORTED;
            } else {
                gaokun_aned_resident_slot_t *slot = find_slot_by_handle(core, parsed.program_handle);
                if (slot == NULL || slot->pending_release) {
                    fail_kr = GAOKUN_ANE_KR_NOT_FOUND;
                } else if (slot->owner_pid != 0u && req->client_pid != slot->owner_pid) {
                    /* Fail-closed: client_pid == 0 CANNOT bypass a PID-owned slot. */
                    fail_kr = GAOKUN_ANE_KR_NOT_PERMITTED;
                } else if (core->eval_fn == NULL) {
                    fail_kr = GAOKUN_ANE_KR_UNSUPPORTED;
                } else if (slot->num_inputs == 0u || slot->num_outputs == 0u ||
                           parsed.num_inputs != slot->num_inputs ||
                           parsed.num_outputs != slot->num_outputs) {
                    fail_kr = GAOKUN_ANE_KR_BAD_ARGUMENT;
                } else {
                    uint32_t pwr = gaokun_ane_qos_power_cap(parsed.qos, core->thermal_throttled,
                                                            core->silent_running, NULL);
                    vote_power(core, pwr);
                    slot->inflight++;
                    eval_ran = 1;
                    eval_ok = core->eval_fn(core->backend_ctx, &parsed, pwr) ? 1 : 0;
                    slot->inflight--;
                    slot->last_used_ns = now_ns;
                    core->last_activity_ns = now_ns;
                    if (slot->pending_release && slot->inflight == 0u) {
                        memset(slot, 0, sizeof(*slot));
                        core->stats.client_disconnect_cleanups++;
                    }
                }
            }

            ANEReqCallbackData cb;
            gaokun_ane_fill_sync_callback(&cb, parsed.program_handle, parsed.transaction_handle, eval_ok);
            if (req->struct_out_cap >= sizeof(cb)) {
                memcpy(resp->struct_out, &cb, sizeof(cb));
                resp->struct_out_sz = (uint32_t)sizeof(cb);
            }

            /*
             * Strict mutual exclusion against IOKit double-completion:
             *  - Pre-execution rejection -> sync error ONLY (kr = fail_kr, send_async = 0).
             *  - Async execution ran     -> kr = KR_SUCCESS + FrameDone async callback
             *                               (async_status = ok ? 0 : KR_ERROR, 13 refs).
             *  - Sync execution ran      -> kr = ok ? 0 : KR_ERROR, send_async = 0.
             */
            if (want_async && eval_ran) {
                uint64_t refs[GAOKUN_ANE_UC_ASYNC_REF_COUNT];
                gaokun_ane_encode_async_refs(refs, parsed.program_handle, parsed.transaction_handle, eval_ok);
                memcpy(resp->async_refs, refs, sizeof(refs));
                resp->async_ref_cnt = GAOKUN_ANE_UC_ASYNC_REF_COUNT;
                resp->send_async = 1u;
                resp->async_status = eval_ok ? GAOKUN_ANE_KR_SUCCESS : GAOKUN_ANE_KR_ERROR;
                resp->kr = GAOKUN_ANE_KR_SUCCESS;
                if (eval_ok) {
                    core->stats.eval_ok++;
                } else {
                    core->stats.eval_fail++;
                    core->stats.tunnel_errors++;
                }
            } else if (eval_ok) {
                resp->kr = GAOKUN_ANE_KR_SUCCESS;
                core->stats.eval_ok++;
            } else {
                resp->kr = fail_kr;
                resp->send_async = 0u;
                resp->async_ref_cnt = 0u;
                core->stats.eval_fail++;
                core->stats.tunnel_errors++;
            }
            return;
        }
        /* fall through to sync ANE_ProgramCreate */
        /* FALLTHROUGH */
    case GAOKUN_ANE_SEL_PROGRAM_CREATE_ALT: {
        if (gaokun_aned_is_bypassed(core)) {
            resp->kr = GAOKUN_ANE_KR_UNSUPPORTED;
            core->stats.tunnel_errors++;
            return;
        }
        if (req->struct_out_cap < sizeof(uint64_t) || req->client_pid == 0u) {
            resp->kr = GAOKUN_ANE_KR_BAD_ARGUMENT;
            core->stats.tunnel_errors++;
            return;
        }
        gaokun_aned_resident_slot_t *slot = alloc_resident_slot(core);
        if (!slot) {
            resp->kr = GAOKUN_ANE_KR_ERROR;
            core->stats.tunnel_errors++;
            return;
        }
        uint64_t h = core->next_program_handle++;
        if (h == 0ULL) h = core->next_program_handle++;
        memset(slot, 0, sizeof(*slot));
        slot->in_use = 1;
        slot->program_handle = h;
        slot->owner_pid = req->client_pid;
        slot->last_used_ns = now_ns;
        core->last_activity_ns = now_ns;
        memcpy(resp->struct_out, &h, sizeof(h));
        resp->struct_out_sz = (uint32_t)sizeof(h);
        resp->kr = GAOKUN_ANE_KR_SUCCESS;
        return;
    }

    case GAOKUN_ANE_SEL_PROGRAM_PREPARE: {
        if (gaokun_aned_is_bypassed(core)) {
            resp->kr = GAOKUN_ANE_KR_UNSUPPORTED;
            core->stats.tunnel_errors++;
            return;
        }
        if (req->struct_in_sz < sizeof(uint64_t)) {
            resp->kr = GAOKUN_ANE_KR_BAD_ARGUMENT;
            core->stats.tunnel_errors++;
            return;
        }
        uint64_t ph = 0ULL;
        memcpy(&ph, req->struct_in, sizeof(ph));
        gaokun_aned_resident_slot_t *slot = find_slot_by_handle(core, ph);
        if (!slot || slot->pending_release) {
            resp->kr = GAOKUN_ANE_KR_NOT_FOUND;
            core->stats.tunnel_errors++;
            return;
        }
        if (slot->owner_pid != 0u && req->client_pid != slot->owner_pid) {
            resp->kr = GAOKUN_ANE_KR_NOT_PERMITTED;
            core->stats.tunnel_errors++;
            return;
        }
        uint32_t copy_sz = req->struct_in_sz;
        if (copy_sz > req->struct_out_cap) copy_sz = req->struct_out_cap;
        if (copy_sz > sizeof(resp->struct_out)) copy_sz = (uint32_t)sizeof(resp->struct_out);
        memcpy(resp->struct_out, req->struct_in, copy_sz);
        resp->struct_out_sz = copy_sz;
        resp->kr = GAOKUN_ANE_KR_SUCCESS;
        return;
    }

    case GAOKUN_ANE_SEL_MEMORY_MAP_REQUEST: {
        if (gaokun_aned_is_bypassed(core)) {
            resp->kr = GAOKUN_ANE_KR_UNSUPPORTED;
            core->stats.tunnel_errors++;
            return;
        }
        if (req->struct_in_sz == 0u || req->struct_in_sz > sizeof(req->struct_in)) {
            resp->kr = GAOKUN_ANE_KR_BAD_ARGUMENT;
            core->stats.tunnel_errors++;
            return;
        }
        resp->struct_out_sz = 0u;
        resp->kr = GAOKUN_ANE_KR_SUCCESS;
        return;
    }

    case GAOKUN_ANE_SEL_PROGRAM_DESTROY: {
        if (req->struct_in_sz < sizeof(uint64_t)) {
            resp->kr = GAOKUN_ANE_KR_BAD_ARGUMENT;
            core->stats.tunnel_errors++;
            return;
        }
        uint64_t ph = 0ULL;
        memcpy(&ph, req->struct_in, sizeof(ph));
        gaokun_aned_resident_slot_t *slot = find_slot_by_handle(core, ph);
        if (!slot) {
            resp->kr = GAOKUN_ANE_KR_NOT_FOUND;
            core->stats.tunnel_errors++;
            return;
        }
        if (slot->owner_pid != 0u && req->client_pid != slot->owner_pid) {
            resp->kr = GAOKUN_ANE_KR_NOT_PERMITTED;
            core->stats.tunnel_errors++;
            return;
        }
        if (slot->inflight != 0u) {
            slot->pending_release = 1;
            resp->kr = GAOKUN_ANE_KR_ABORTED;
            core->stats.tunnel_errors++;
            return;
        }
        memset(slot, 0, sizeof(*slot));
        core->stats.unload_count++;
        resp->kr = GAOKUN_ANE_KR_SUCCESS;
        return;
    }

    default:
        resp->kr = GAOKUN_ANE_KR_UNSUPPORTED;
        core->stats.tunnel_errors++;
        return;
    }
}
