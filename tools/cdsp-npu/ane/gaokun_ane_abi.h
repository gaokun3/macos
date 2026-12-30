/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/*
 * macOS 27.3 (26C62) Apple Neural Engine (H11ANEIn / ANEDriver) IOKit UserClient
 * & NSXPC system-contract ABI header.
 *
 * Pure freestanding C11/C++17 definitions — zero kernel/Cocoa runtime
 * dependencies; binary-compatible with board/gaokun3/native/GaokunCdspAbi.h.
 */
#ifndef GAOKUN_ANE_ABI_H
#define GAOKUN_ANE_ABI_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
#define GK_ANE_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
extern "C" {
#else
#define GK_ANE_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* =========================================================================
 * System-level service names, MachServices, filesystem paths, and domains
 * (Verified against macOS 27.3 26C62 LaunchDaemons & AppleNeuralEngine.framework)
 * ========================================================================= */

#define GAOKUN_ANE_ABI_VERSION                0x00010000u

#define GAOKUN_ANE_IOKIT_SERVICE_NAME         "H11ANEIn"
#define GAOKUN_ANE_IOKIT_DRIVER_ALIAS         "ANEDriver"

#define GAOKUN_ANE_MACH_SERVICE_PUBLIC        "com.apple.appleneuralengine"
#define GAOKUN_ANE_MACH_SERVICE_PRIVATE       "com.apple.appleneuralengine.private"
#define GAOKUN_ANE_MACH_SERVICE_USER          "com.apple.aneuserd"

#define GAOKUN_ANE_PRIVATE_ENTITLEMENT        "com.apple.aned.private.allow"
#define GAOKUN_ANE_ERROR_DOMAIN               "com.apple.appleneuralengine"
#define GAOKUN_ANE_ERROR_DOMAIN_COMPILER      "com.apple.appleneuralengine.compiler"

#define GAOKUN_ANE_BYPASS_FLAG_PATH           "/private/var/db/gaokun-ane-disabled"
#define GAOKUN_ANE_CACHE_DIR                  "/private/var/db/gaokun-ane"

/* Dynamic framework symbols for zero-fragility NSXPCInterface binding */
#define GAOKUN_ANE_FRAMEWORK_PATH \
    "/System/Library/PrivateFrameworks/AppleNeuralEngine.framework/AppleNeuralEngine"
#define GAOKUN_ANE_SYM_DAEMON_IFACE           "_ANEDaemonInterface"
#define GAOKUN_ANE_SYM_DAEMON_IFACE_PRIVATE   "_ANEDaemonInterfacePrivate"

/* Monotonic 64-bit programHandle allocation base */
#define GAOKUN_ANE_PROGRAM_HANDLE_BASE        0x474B334000000001ULL

/* Resident model LRU cap & idle memory reaper defaults (npu/02 & npu/04) */
#define GAOKUN_ANE_MAX_RESIDENT_MODELS        24u
#define GAOKUN_ANE_IDLE_REAP_NS               (60ULL * 1000000000ULL)

/* Standard macOS 27.3 _ANEErrors codes (domain: com.apple.appleneuralengine) */
enum {
    GAOKUN_ANE_ERR_ENTITLEMENT                = 1,
    GAOKUN_ANE_ERR_PRIORITY                   = 2,
    GAOKUN_ANE_ERR_TIMEOUT                    = 3,
    GAOKUN_ANE_ERR_PROGRAM_CREATION           = 4,
    GAOKUN_ANE_ERR_PROGRAM_LOAD               = 6,
    GAOKUN_ANE_ERR_FILE_ACCESS                = 9,
    GAOKUN_ANE_ERR_INVALID_MODEL              = 10,
    GAOKUN_ANE_ERR_SYSTEM_MODEL_PURGE_DENIED  = 12,
    GAOKUN_ANE_ERR_PROGRAM_CHAINING_PREPARE   = 15,
    GAOKUN_ANE_ERR_FILE_NOT_FOUND             = 16,
    GAOKUN_ANE_ERR_MODEL_ID_NOT_FOUND         = 17,
    GAOKUN_ANE_ERR_PROGRAM_LOAD_NEW_INSTANCE  = 21,
    GAOKUN_ANE_ERR_NOT_SUPPORTED              = 25,
    GAOKUN_ANE_ERR_BAD_ARGUMENT               = 26,
    GAOKUN_ANE_ERR_PROGRAM_TOO_LARGE          = 33,
    GAOKUN_ANE_ERR_REQUEST_CANCELLED          = 34,
};

/* Standard IOKit kern_return_t codes (kept freestanding without <IOKit/IOReturn.h>) */
#define GAOKUN_ANE_KR_SUCCESS                 ((int32_t)0x00000000)
#define GAOKUN_ANE_KR_ERROR                   ((int32_t)0xe00002bc)
#define GAOKUN_ANE_KR_BAD_ARGUMENT            ((int32_t)0xe00002c2)
#define GAOKUN_ANE_KR_UNSUPPORTED             ((int32_t)0xe00002c7)
#define GAOKUN_ANE_KR_NOT_FOUND               ((int32_t)0xe00002f0)
#define GAOKUN_ANE_KR_ABORTED                 ((int32_t)0xe00002eb)
#define GAOKUN_ANE_KR_NOT_PERMITTED           ((int32_t)0xe00002e2)

/* =========================================================================
 * H11ANEIn / ANEDriver IOKit UserClient externalMethod selectors (sel 0..6)
 * ========================================================================= */

enum {
    GAOKUN_ANE_SEL_DEVICE_OPEN                = 0u, /* ANEDeviceOpen (sync) */
    GAOKUN_ANE_SEL_DEVICE_CLOSE               = 1u, /* ANEDeviceClose (sync) */
    GAOKUN_ANE_SEL_PROGRAM_CREATE_OR_SEND     = 2u, /* sync ProgramCreate OR async/scalar=1 ProgramSendRequest */
    GAOKUN_ANE_SEL_PROGRAM_CREATE_ALT         = 3u, /* ANE_ProgramCreate (sync) */
    GAOKUN_ANE_SEL_PROGRAM_PREPARE            = 4u, /* ANE_ProgramPrepare (sync) */
    GAOKUN_ANE_SEL_MEMORY_MAP_REQUEST         = 5u, /* ANE_ProgramMemoryMapRequest (sync) */
    GAOKUN_ANE_SEL_PROGRAM_DESTROY            = 6u, /* ANE_ProgramDestroy (sync) */
    GAOKUN_ANE_SEL_COUNT                      = 7u,
};

static inline int gaokun_ane_selector_valid(uint32_t selector) {
    return selector < GAOKUN_ANE_SEL_COUNT;
}

/* =========================================================================
 * ANEProgramRequestArgs (3,152 B / 0xC50, minimum valid prefix 2,080 B / 0x820)
 * ========================================================================= */

#define GAOKUN_ANE_UC_MAX_SURFACES            255u
#define GAOKUN_ANE_UC_REQ_MIN_BYTES           0x0820u /* 2,080 bytes */
#define GAOKUN_ANE_UC_REQ_FULL_BYTES          0x0C50u /* 3,152 bytes */
#define GAOKUN_ANE_UC_CALLBACK_BYTES          64u
#define GAOKUN_ANE_UC_ASYNC_REF_COUNT         13u
#define GAOKUN_ANE_UC_STATUS_FRAME_DONE       4ULL
#define GAOKUN_ANE_UC_BPR_ALIGN               64u

typedef struct __attribute__((packed)) ANEProgramRequestArgs {
    uint64_t programHandle;                              /* +0x000 */
    uint64_t transactionHandle;                          /* +0x008 */
    uint32_t requestType;                                /* +0x010 */
    uint32_t qos;                                        /* +0x014 */
    uint32_t reserved0;                                  /* +0x018 */
    uint32_t procedureIndex;                             /* +0x01c */
    uint32_t numInputs;                                  /* +0x020 */
    uint32_t surfaceIDs[GAOKUN_ANE_UC_MAX_SURFACES];     /* +0x024 .. +0x41f */
    uint32_t symbolIndices[GAOKUN_ANE_UC_MAX_SURFACES];  /* +0x420 .. +0x81b */
    uint32_t numOutputs;                                 /* +0x81c */
    uint8_t  tailPad[GAOKUN_ANE_UC_REQ_FULL_BYTES - GAOKUN_ANE_UC_REQ_MIN_BYTES];
} ANEProgramRequestArgs;

GK_ANE_STATIC_ASSERT(sizeof(ANEProgramRequestArgs) == 3152u,
                     "ANEProgramRequestArgs must be exactly 3152 (0xC50) bytes");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, programHandle) == 0x000u,
                     "programHandle offset must be 0x000");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, transactionHandle) == 0x008u,
                     "transactionHandle offset must be 0x008");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, requestType) == 0x010u,
                     "requestType offset must be 0x010");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, qos) == 0x014u,
                     "qos offset must be 0x014");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, procedureIndex) == 0x01cu,
                     "procedureIndex offset must be 0x01c");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, numInputs) == 0x020u,
                     "numInputs offset must be 0x020");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, surfaceIDs) == 0x024u,
                     "surfaceIDs offset must be 0x024");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, symbolIndices) == 0x420u,
                     "symbolIndices offset must be 0x420");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, numOutputs) == 0x81cu,
                     "numOutputs offset must be 0x81c");
GK_ANE_STATIC_ASSERT(offsetof(ANEProgramRequestArgs, tailPad) == 0x820u,
                     "tailPad offset must be 0x820");

/* Synchronous 64-byte completion struct returned in structOut for SendRequest */
typedef struct __attribute__((packed, aligned(8))) ANEReqCallbackData {
    uint64_t words[8];
} ANEReqCallbackData;

GK_ANE_STATIC_ASSERT(sizeof(ANEReqCallbackData) == GAOKUN_ANE_UC_CALLBACK_BYTES,
                     "ANEReqCallbackData must be 64 bytes");

/* Kernel <-> gaokun-aned tunnel envelopes (layout-identical to GaokunCdspAbi.h) */
typedef struct __attribute__((packed, aligned(8))) gaokun_ane_uc_tunnel_req {
    uint64_t req_id;
    uint32_t client_pid;
    uint32_t selector;       /* 0..6 on H11ANEIn UserClient */
    uint32_t is_async;
    uint32_t struct_in_sz;
    uint32_t struct_out_cap;
    uint32_t scalar_in_cnt;
    uint64_t scalar_in[8];
    uint8_t  struct_in[GAOKUN_ANE_UC_REQ_FULL_BYTES];
} gaokun_ane_uc_tunnel_req_t;

GK_ANE_STATIC_ASSERT(sizeof(gaokun_ane_uc_tunnel_req_t) == 3248u,
                     "gaokun_ane_uc_tunnel_req_t must be 3248 bytes");
GK_ANE_STATIC_ASSERT(offsetof(gaokun_ane_uc_tunnel_req_t, scalar_in) == 32u,
                     "scalar_in offset must be 32");
GK_ANE_STATIC_ASSERT(offsetof(gaokun_ane_uc_tunnel_req_t, struct_in) == 96u,
                     "struct_in offset must be 96");

typedef struct __attribute__((packed, aligned(8))) gaokun_ane_uc_tunnel_resp {
    uint64_t req_id;
    int32_t  kr;
    uint32_t struct_out_sz;
    uint32_t send_async;
    int32_t  async_status;
    uint32_t async_ref_cnt;  /* MUST be GAOKUN_ANE_UC_ASYNC_REF_COUNT (13) for FrameDone */
    uint32_t pad0;
    uint64_t async_refs[16];
    uint8_t  struct_out[256];
} gaokun_ane_uc_tunnel_resp_t;

GK_ANE_STATIC_ASSERT(sizeof(gaokun_ane_uc_tunnel_resp_t) == 416u,
                     "gaokun_ane_uc_tunnel_resp_t must be 416 bytes");
GK_ANE_STATIC_ASSERT(offsetof(gaokun_ane_uc_tunnel_resp_t, async_refs) == 32u,
                     "async_refs offset must be 32");
GK_ANE_STATIC_ASSERT(offsetof(gaokun_ane_uc_tunnel_resp_t, struct_out) == 160u,
                     "struct_out offset must be 160");

/* =========================================================================
 * Selector 2 disambiguation & completion encoding/validation helpers
 * ========================================================================= */

static inline int gaokun_ane_is_sync_send_scalar(uint32_t scalar_in_cnt,
                                                 const uint64_t *scalar_in) {
    return (scalar_in_cnt > 0u && scalar_in != NULL && scalar_in[0] == 1ULL);
}

/*
 * Selector 2 is overloaded on H11ANEIn:
 *  - ANE_ProgramSendRequest when async, OR when scalar_in[0] == 1, OR when
 *    struct_in_sz >= 0x820 (2,080 B request prefix).
 *  - Otherwise sync ANE_ProgramCreate.
 */
static inline int gaokun_ane_is_send_request(uint32_t selector,
                                             uint32_t is_async,
                                             uint32_t struct_in_sz,
                                             uint32_t scalar_in_cnt,
                                             const uint64_t *scalar_in) {
    if (selector != GAOKUN_ANE_SEL_PROGRAM_CREATE_OR_SEND) {
        return 0;
    }
    return is_async != 0u ||
           gaokun_ane_is_sync_send_scalar(scalar_in_cnt, scalar_in) ||
           struct_in_sz >= GAOKUN_ANE_UC_REQ_MIN_BYTES;
}

/*
 * Async Mach port wakeup (ANE::ANERequestReceiver::FrameDone) fires ONLY when
 * is_async != 0 AND NOT synchronous scalar_in[0] == 1 (npu/02 §1.2).
 */
static inline int gaokun_ane_requires_async_wakeup(uint32_t is_async,
                                                   uint32_t scalar_in_cnt,
                                                   const uint64_t *scalar_in) {
    return is_async != 0u && !gaokun_ane_is_sync_send_scalar(scalar_in_cnt, scalar_in);
}

/* Fill synchronous 64-byte ANEReqCallbackData */
static inline void gaokun_ane_fill_sync_callback(ANEReqCallbackData *cb,
                                                 uint64_t program_handle,
                                                 uint64_t transaction_handle,
                                                 int ok) {
    memset(cb, 0, sizeof(*cb));
    cb->words[0] = program_handle;
    cb->words[1] = transaction_handle;
    cb->words[4] = ok ? 0ULL : (uint64_t)(uint32_t)GAOKUN_ANE_KR_ERROR;
    cb->words[5] = ok ? GAOKUN_ANE_UC_STATUS_FRAME_DONE : 0ULL;
}

/*
 * Encode the exact 13-argument async reference array required by
 * AppleNeuralEngine's ANE::ANERequestReceiver::FrameDone:
 *   refs[0] = ok ? 0 : 1
 *   refs[1] = transactionHandle low 32 bits
 *   refs[2] = transactionHandle high 32 bits
 *   refs[3] = programHandle HIGH 32 bits  (intentionally reversed vs transactionHandle!)
 *   refs[4] = programHandle LOW 32 bits
 *   refs[7] = ok ? 4 : 0
 *   all other slots = 0
 */
static inline void gaokun_ane_encode_async_refs(uint64_t refs[GAOKUN_ANE_UC_ASYNC_REF_COUNT],
                                                uint64_t program_handle,
                                                uint64_t transaction_handle,
                                                int ok) {
    memset(refs, 0, GAOKUN_ANE_UC_ASYNC_REF_COUNT * sizeof(uint64_t));
    refs[0] = ok ? 0ULL : 1ULL;
    refs[1] = transaction_handle & 0xffffffffULL;
    refs[2] = transaction_handle >> 32;
    refs[3] = program_handle >> 32;
    refs[4] = program_handle & 0xffffffffULL;
    refs[7] = ok ? GAOKUN_ANE_UC_STATUS_FRAME_DONE : 0ULL;
}

/* Decode 13-arg FrameDone refs back into program/transaction handles & status */
static inline int gaokun_ane_decode_async_refs(const uint64_t refs[GAOKUN_ANE_UC_ASYNC_REF_COUNT],
                                               uint32_t ref_cnt,
                                               uint64_t *out_program_handle,
                                               uint64_t *out_transaction_handle,
                                               int *out_ok) {
    if (refs == NULL || ref_cnt != GAOKUN_ANE_UC_ASYNC_REF_COUNT) {
        return 0;
    }
    if ((refs[1] >> 32) != 0ULL || (refs[2] >> 32) != 0ULL ||
        (refs[3] >> 32) != 0ULL || (refs[4] >> 32) != 0ULL) {
        return 0;
    }
    uint64_t trans = (refs[2] << 32) | (refs[1] & 0xffffffffULL);
    uint64_t prog  = (refs[3] << 32) | (refs[4] & 0xffffffffULL);
    int ok = (refs[0] == 0ULL && refs[7] == GAOKUN_ANE_UC_STATUS_FRAME_DONE);
    if (out_program_handle) *out_program_handle = prog;
    if (out_transaction_handle) *out_transaction_handle = trans;
    if (out_ok) *out_ok = ok;
    return 1;
}

/*
 * Parse and strictly validate an ANE_ProgramSendRequest structIn buffer.
 * Checks:
 *  - length in [0x820, 0xC50]
 *  - programHandle != 0
 *  - numInputs >= 1, numOutputs >= 1
 *  - overflow-safe (uint64_t)numInputs + numOutputs <= 255
 *  - all referenced surfaceIDs[0 .. total-1] != 0
 *  - output surfaceIDs do not alias any input or any other output
 */
typedef struct gaokun_ane_parsed_send_req {
    uint64_t program_handle;
    uint64_t transaction_handle;
    uint32_t request_type;
    uint32_t qos;
    uint32_t procedure_index;
    uint32_t num_inputs;
    uint32_t num_outputs;
    uint32_t surface_ids[GAOKUN_ANE_UC_MAX_SURFACES];
    uint32_t symbol_indices[GAOKUN_ANE_UC_MAX_SURFACES];
} gaokun_ane_parsed_send_req_t;

static inline int gaokun_ane_parse_send_request(const uint8_t *raw,
                                                uint32_t raw_len,
                                                gaokun_ane_parsed_send_req_t *out) {
    if (raw == NULL || out == NULL ||
        raw_len < GAOKUN_ANE_UC_REQ_MIN_BYTES ||
        raw_len > GAOKUN_ANE_UC_REQ_FULL_BYTES) {
        return 0;
    }

    ANEProgramRequestArgs args;
    memset(&args, 0, sizeof(args));
    memcpy(&args, raw, raw_len);

    if (args.programHandle == 0ULL) {
        return 0;
    }
    if (args.numInputs == 0u || args.numOutputs == 0u) {
        return 0;
    }
    uint64_t total64 = (uint64_t)args.numInputs + (uint64_t)args.numOutputs;
    if (total64 > (uint64_t)GAOKUN_ANE_UC_MAX_SURFACES) {
        return 0;
    }
    uint32_t total = (uint32_t)total64;
    for (uint32_t i = 0u; i < total; ++i) {
        if (args.surfaceIDs[i] == 0u) {
            return 0;
        }
    }
    /* Outputs must not alias any input or another output (protects AP_RO inputs & write races). */
    for (uint32_t o = args.numInputs; o < total; ++o) {
        uint32_t out_sid = args.surfaceIDs[o];
        for (uint32_t j = 0u; j < o; ++j) {
            if (args.surfaceIDs[j] == out_sid) {
                return 0;
            }
        }
    }

    memset(out, 0, sizeof(*out));
    out->program_handle     = args.programHandle;
    out->transaction_handle = args.transactionHandle;
    out->request_type       = args.requestType;
    out->qos                = args.qos;
    out->procedure_index    = args.procedureIndex;
    out->num_inputs         = args.numInputs;
    out->num_outputs        = args.numOutputs;
    memcpy(out->surface_ids, args.surfaceIDs, total * sizeof(uint32_t));
    memcpy(out->symbol_indices, args.symbolIndices, total * sizeof(uint32_t));
    return 1;
}

/* =========================================================================
 * BPR64 tensor stride & QoS thermal-policy helpers (npu/02 §2, npu/05 §4)
 * ========================================================================= */

static inline int gaokun_ane_bpr64_stride(uint32_t width,
                                          uint32_t elem_bytes,
                                          uint32_t *out_stride) {
    if (out_stride == NULL || width == 0u ||
        (elem_bytes != 1u && elem_bytes != 2u && elem_bytes != 4u)) {
        return 0;
    }
    uint64_t raw = (uint64_t)width * (uint64_t)elem_bytes;
    uint64_t aligned = (raw + (uint64_t)(GAOKUN_ANE_UC_BPR_ALIGN - 1u)) &
                       ~(uint64_t)(GAOKUN_ANE_UC_BPR_ALIGN - 1u);
    if (aligned == 0ULL || aligned > 0xffffffffULL) {
        return 0;
    }
    *out_stride = (uint32_t)aligned;
    return 1;
}

/* macOS QoS class numeric constants (<sys/qos.h>) mapped to CDSP DCVS cap */
enum {
    GAOKUN_ANE_POWER_SLEEP   = 0u, /* idle >= 60 s */
    GAOKUN_ANE_POWER_SVS_L1  = 1u, /* background/utility or thermal throttle */
    GAOKUN_ANE_POWER_NOM     = 2u, /* default / moderate thermal pressure */
    GAOKUN_ANE_POWER_TURBO   = 3u, /* user-initiated / user-interactive */
};

static inline uint32_t gaokun_ane_qos_power_cap(uint32_t macos_qos,
                                                int thermal_throttled,
                                                int silent_running,
                                                uint32_t *out_max_concurrency) {
    uint32_t cap = GAOKUN_ANE_POWER_NOM;
    uint32_t conc = 2u;

    /* QOS_CLASS_BACKGROUND (0x09) and QOS_CLASS_UTILITY (0x11) */
    if (macos_qos <= 0x11u) {
        cap = GAOKUN_ANE_POWER_SVS_L1;
        conc = 1u;
    } else if (macos_qos >= 0x19u) {
        /* QOS_CLASS_USER_INITIATED (0x19) / QOS_CLASS_USER_INTERACTIVE (0x21) */
        cap = GAOKUN_ANE_POWER_TURBO;
        conc = 2u;
    }

    if (silent_running) {
        if (cap > GAOKUN_ANE_POWER_SVS_L1) cap = GAOKUN_ANE_POWER_SVS_L1;
        conc = 1u;
    } else if (thermal_throttled) {
        if (cap > GAOKUN_ANE_POWER_NOM) cap = GAOKUN_ANE_POWER_NOM;
    }

    if (out_max_concurrency) *out_max_concurrency = conc;
    return cap;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#undef GK_ANE_STATIC_ASSERT
#endif /* GAOKUN_ANE_ABI_H */
