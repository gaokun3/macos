/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Shared C11/C++17 ABI header for SC8280XP Hexagon v68 CDSP0 (remoteproc_nsp0).
 * Pure freestanding definitions — zero kernel/userland runtime dependencies. */
#ifndef GAOKUN_CDSP_ABI_H
#define GAOKUN_CDSP_ABI_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
#define GK_CDSP_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
extern "C" {
#else
#define GK_CDSP_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

#define GAOKUN_CDSP_ABI_VERSION      0x00010000u
#define GAOKUN_CDSP_USERCLIENT_ABI_DEFINED 1
#define GAOKUN_CDSP_REQ_MMAP_ABI_DEFINED   1
#define GAOKUN_CDSP_SERVICE_NAME     "GaokunCdsp"
#define GAOKUN_ANE_DRIVER_NAME       "H11ANEIn"

/* QuRT 32-bit User PD VA ceiling: addresses >= 0xf0000000 fail with 0x8000054d
 * (AEE_EINVPROTECT, Linux drivers/misc/fastrpc.c). */
#define GAOKUN_CDSP_IOVA_MIN         0x10000000u
#define GAOKUN_CDSP_IOVA_MAX_EXCL    0xf0000000u
#define GAOKUN_CDSP_IOVA_SPAN        (GAOKUN_CDSP_IOVA_MAX_EXCL - GAOKUN_CDSP_IOVA_MIN)
#define GAOKUN_CDSP_PAGE_ALIGN       0x00004000u /* 16 KiB host page alignment */

/* SC8280XP apps_smmu@15000000 non-secure dma-coherent compute CBs for nsp0
 * (sc8280xp.dtsi:6255-6353):
 *   - Valid cb_reg: 1..8 (SID 0x3181..0x3188) and 11..15 (SID 0x318b..0x318f)
 *   - SMR mask: 0x0420 (matches {0x318x, 0x31ax, 0x358x, 0x35ax})
 *   - FORBIDDEN: cb_reg == 9 (secure compute-cb@9 -> EL2 SEA!) and 10 */
#define GAOKUN_CDSP_SID_BASE         0x3180u
#define GAOKUN_CDSP_SID_MASK         0x0420u

static inline int gaokun_cdsp_valid_cb_reg(uint32_t cb_reg) {
    return (cb_reg >= 1u && cb_reg <= 8u) || (cb_reg >= 11u && cb_reg <= 15u);
}

static inline uint32_t gaokun_cdsp_cb_reg_sid(uint32_t cb_reg) {
    return gaokun_cdsp_valid_cb_reg(cb_reg) ? (GAOKUN_CDSP_SID_BASE | cb_reg) : 0u;
}

static inline int gaokun_cdsp_valid_iova_range(uint32_t iova, uint32_t size) {
    if (size == 0u) return 0;
    if (((iova | size) & (GAOKUN_CDSP_PAGE_ALIGN - 1u)) != 0u) return 0;
    if (iova < GAOKUN_CDSP_IOVA_MIN || iova >= GAOKUN_CDSP_IOVA_MAX_EXCL) return 0;
    if (size > GAOKUN_CDSP_IOVA_MAX_EXCL - iova) return 0;
    return 1;
}

/* QuRT FastRPC physical/IOVA page encoding: high 32 bits carry DT compute-cb
 * `reg` (1..8, 11..15), NEVER the apps_smmu global CB index (e.g. 105)! */
static inline uint64_t gaokun_cdsp_encode_dma_addr(uint32_t cb_reg, uint32_t iova) {
    return ((uint64_t)cb_reg << 32) | (uint64_t)iova;
}

static inline int gaokun_cdsp_encode_checked(uint32_t cb_reg, uint32_t iova,
                                             uint32_t size, uint64_t *out_addr) {
    if (!out_addr || !gaokun_cdsp_valid_cb_reg(cb_reg) ||
        !gaokun_cdsp_valid_iova_range(iova, size)) {
        return 0;
    }
    *out_addr = gaokun_cdsp_encode_dma_addr(cb_reg, iova);
    return 1;
}

/* GaokunCdspUserClient externalMethod selectors */
enum {
    GaokunCdspMethodGetInfo         = 0u,
    GaokunCdspMethodSessionInit     = 1u,
    GaokunCdspMethodSessionClose    = 2u,
    GaokunCdspMethodAllocDma        = 3u,
    GaokunCdspMethodImportIOSurface = 4u,
    GaokunCdspMethodUnmapBuf        = 5u,
    GaokunCdspMethodInvoke          = 6u,
    GaokunCdspMethodBatchExec       = 7u,
    GaokunCdspMethodListenerNext    = 8u,
    GaokunCdspMethodDspQueueAttach  = 9u,
    GaokunCdspMethodDspQueueSignal  = 10u,
    GaokunCdspMethodAneDequeue      = 11u,
    GaokunCdspMethodAneComplete     = 12u,
    GaokunCdspMethodReqMmap         = 13u,
    GaokunCdspMethodReqMunmap       = 14u,
};

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t abi_version;
    uint32_t stage;          /* boot handshake stage (0..16) */
    uint32_t smp2p_ready;    /* slave-kernel bit 1 */
    uint32_t glink_up;       /* "fastrpcglink-apps-dsp" connected */
    uint32_t cb_reg;         /* assigned DT compute-cb reg (1..8, 11..15) */
    uint32_t smmu_cb_idx;    /* physical apps_smmu bank index (105..112) */
    uint32_t sid;            /* 0x3180 | cb_reg */
    uint32_t pd_unsigned;    /* 1 = Unsigned User PD */
    uint64_t invoke_count;
    uint64_t invoke_err_count;
    uint64_t mapped_bytes;
    uint64_t iosurface_hits; /* cached (surface_id, seed) fast hits */
} gaokun_cdsp_info_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_info_t) == 64u,
                      "gaokun_cdsp_info_t ABI size must be 64 bytes");

/* SessionInit (sel 1) attributes & response flags */
#define GAOKUN_CDSP_ATTR_DEBUG           (1u << 0)
#define GAOKUN_CDSP_ATTR_PTRACE          (1u << 1)
#define GAOKUN_CDSP_ATTR_CRC             (1u << 2)
#define GAOKUN_CDSP_ATTR_UNSIGNED_MODULE (1u << 3)  /* FASTRPC_MODE_UNSIGNED_MODULE */
#define GAOKUN_CDSP_ATTR_ROOT_PD         (1u << 31) /* Attach to Root PD (no shell ELF) */

#define GAOKUN_CDSP_SESSION_FLAG_UNSIGNED (1u << 0)
#define GAOKUN_CDSP_SESSION_FLAG_ROOT_PD  (1u << 1)
#define GAOKUN_CDSP_SESSION_FLAG_COHERENT (1u << 2)

/* AllocDma (sel 3) & ImportIOSurface (sel 4) buffer flags */
#define GAOKUN_CDSP_BUF_FLAG_RO          (1u << 0) /* SMMU Stage-1 AP_RO */
#define GAOKUN_CDSP_BUF_FLAG_NONCOH      (1u << 1) /* Force NC/WC (default: dma-coherent WB-WA) */

/* Invoke (sel 6) limits & response flags */
#define GAOKUN_CDSP_MAX_INVOKE_ARGS      16u
#define GAOKUN_CDSP_INVOKE_FLAG_TIMEOUT  (1u << 0)
#define GAOKUN_CDSP_INVOKE_FLAG_QUARANT  (1u << 1) /* Timed-out DMA quarantined until reboot */

/* ListenerNext (sel 8) flags & status codes */
#define GAOKUN_CDSP_LISTENER_FLAG_INIT2  (1u << 0) /* Register adsp_default_listener + init2 before next2 */
#define GAOKUN_CDSP_LISTENER_FLAG_CLOSE  (1u << 1) /* Request clean listener stop */
#define GAOKUN_CDSP_LISTENER_OK          0u
#define GAOKUN_CDSP_LISTENER_TIMEOUT     1u
#define GAOKUN_CDSP_LISTENER_CLOSED      2u
#define GAOKUN_CDSP_LISTENER_ERR         3u

/* ReqMmap (sel 13) flags & cap (matching Linux uapi/misc/fastrpc.h) */
#define GAOKUN_CDSP_MMAP_ADD_PAGES       0x1000u /* ADSP_MMAP_ADD_PAGES */
#define GAOKUN_CDSP_REQ_MMAP_MAX_BYTES   (32u * 1024u * 1024u)

/* Sel 1 (GaokunCdspMethodSessionInit): 32 B in -> 32 B out */
typedef struct __attribute__((packed, aligned(8))) {
    uint32_t attrs;            /* GAOKUN_CDSP_ATTR_* (bit3=UNSIGNED_MODULE, bit31=ROOT_PD) */
    uint32_t shell_buf_handle; /* AllocDma handle holding unsigned shell ELF (0 for Root PD) */
    uint32_t shell_bytes;      /* ELF byte length (<= 2 MiB; 0 for Root PD) */
    uint32_t sig_bytes;        /* 0 for unsigned PD */
    uint64_t reserved[2];
} gaokun_cdsp_session_init_req_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_session_init_req_t) == 32u,
                      "gaokun_cdsp_session_init_req_t ABI size must be 32 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t client_id;
    uint32_t cb_reg;       /* DT compute-cb reg (1..8, 11..15) */
    uint32_t smmu_cb_idx;  /* physical apps_smmu bank (105..112) */
    uint32_t sid;          /* 0x3180 | cb_reg */
    int32_t  dsp_retval;   /* FastRPC retval (0 = AEE_SUCCESS) */
    uint32_t flags;        /* GAOKUN_CDSP_SESSION_FLAG_* */
    uint64_t reserved;
} gaokun_cdsp_session_init_resp_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_session_init_resp_t) == 32u,
                      "gaokun_cdsp_session_init_resp_t ABI size must be 32 bytes");

/* Sel 3 (GaokunCdspMethodAllocDma): 16 B in -> 32 B gaokun_cdsp_buf_resp_t out */
typedef struct __attribute__((packed, aligned(8))) {
    uint64_t size;     /* requested byte size (1 .. 128 MiB; rounded up to 16 KiB) */
    uint32_t flags;    /* GAOKUN_CDSP_BUF_FLAG_* */
    uint32_t reserved;
} gaokun_cdsp_alloc_dma_req_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_alloc_dma_req_t) == 16u,
                      "gaokun_cdsp_alloc_dma_req_t ABI size must be 16 bytes");

/* Sel 4 (GaokunCdspMethodImportIOSurface): 24 B in -> 32 B gaokun_cdsp_buf_resp_t out */
typedef struct __attribute__((packed, aligned(8))) {
    uint32_t surface_id;     /* global IOSurfaceID */
    uint32_t seed;           /* IOSurfaceGetSeed() generation token */
    uint32_t flags;          /* GAOKUN_CDSP_BUF_FLAG_* */
    uint32_t reserved;
    uint64_t expected_bytes; /* 0 = use surface allocSize; else require allocSize >= expected_bytes */
} gaokun_cdsp_import_iosurface_req_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_import_iosurface_req_t) == 24u,
                      "gaokun_cdsp_import_iosurface_req_t ABI size must be 24 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t buf_handle;  /* non-zero per-session handle */
    uint32_t cb_reg;      /* DT compute-cb reg (1..8, 11..15) */
    uint32_t iova;        /* 32-bit IOVA strictly inside [0x10000000, 0xf0000000) */
    uint32_t mapped_size; /* 16 KiB-aligned mapped length */
    uint64_t dsp_addr;    /* ((uint64_t)cb_reg << 32) | iova */
    uint64_t user_va;     /* caller task VA (createMappingInTask / IOSurface base) */
} gaokun_cdsp_buf_resp_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_buf_resp_t) == 32u,
                      "gaokun_cdsp_buf_resp_t ABI size must be 32 bytes");

/* Sel 6 (GaokunCdspMethodInvoke): 400 B in -> 16 B out */
typedef struct __attribute__((packed, aligned(8))) {
    uint64_t ptr;        /* user VA when buf_handle==0; unused/hint when buf_handle!=0 */
    uint64_t length;     /* byte length of this argument */
    uint32_t buf_handle; /* 0 = inline copyin/copyout; >0 = zero-copy mapped DMA/IOSurface */
    uint32_t offset;     /* byte offset inside buf_handle */
} gaokun_cdsp_invoke_arg_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_invoke_arg_t) == 24u,
                      "gaokun_cdsp_invoke_arg_t ABI size must be 24 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t handle;     /* FastRPC handle (0=remotectl, 2=dsp_utils, 3=listener, >20=dynamic) */
    uint32_t sc;         /* FASTRPC_SCALARS(method, inbufs, outbufs) (+ handles nibbles) */
    uint32_t n_args;     /* inbufs + outbufs + inhandles + outhandles (<= 16) */
    uint32_t timeout_ms; /* 0 = default 5000 ms; capped at 30000 ms */
    gaokun_cdsp_invoke_arg_t args[GAOKUN_CDSP_MAX_INVOKE_ARGS];
} gaokun_cdsp_invoke_req_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_invoke_req_t) == 400u,
                      "gaokun_cdsp_invoke_req_t ABI size must be 400 bytes");
GK_CDSP_STATIC_ASSERT(offsetof(gaokun_cdsp_invoke_req_t, args) == 16u,
                      "gaokun_cdsp_invoke_req_t args offset must be 16");

typedef struct __attribute__((packed, aligned(8))) {
    int32_t  dsp_retval; /* AEE return value from DSP (0 = AEE_SUCCESS) */
    uint32_t flags;      /* GAOKUN_CDSP_INVOKE_FLAG_* */
    uint64_t elapsed_us; /* monotonic RPC wall duration in microseconds */
} gaokun_cdsp_invoke_resp_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_invoke_resp_t) == 16u,
                      "gaokun_cdsp_invoke_resp_t ABI size must be 16 bytes");

/* Sel 8 (GaokunCdspMethodListenerNext): 32 B in -> 24 B out */
typedef struct __attribute__((packed, aligned(8))) {
    uint32_t prev_ctx;       /* 0 on initial call; else ctx from previous ListenerNext */
    uint32_t prev_result;    /* AEE result code for prev_ctx */
    uint32_t out_buf_handle; /* DMA buf_handle holding encoded reply outbufs (0 if len==0) */
    uint32_t out_buf_len;    /* encoded reply byte length */
    uint32_t in_buf_handle;  /* DMA buf_handle to receive DSP reverse-RPC inbufs */
    uint32_t in_buf_cap;     /* byte capacity of in_buf_handle (<= 64 KiB) */
    uint32_t timeout_ms;     /* 0 = block cleanly until reverse-RPC or SessionClose/FLAG_CLOSE; else <= 30000 ms */
    uint32_t flags;          /* GAOKUN_CDSP_LISTENER_FLAG_* */
} gaokun_cdsp_listener_req_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_listener_req_t) == 32u,
                      "gaokun_cdsp_listener_req_t ABI size must be 32 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t ctx;        /* reverse-RPC context ID to echo back in next prev_ctx */
    uint32_t handle;     /* reverse-RPC target handle (0=localctl, 1=apps_std, ...) */
    uint32_t sc;         /* reverse-RPC scalars */
    uint32_t in_buf_len; /* bytes written into in_buf_handle */
    uint32_t status;     /* GAOKUN_CDSP_LISTENER_* */
    uint32_t reserved;
} gaokun_cdsp_listener_resp_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_listener_resp_t) == 24u,
                      "gaokun_cdsp_listener_resp_t ABI size must be 24 bytes");

/* Sel 13 (GaokunCdspMethodReqMmap): 24 B in -> 24 B out */
typedef struct __attribute__((packed, aligned(8))) {
    uint32_t flags;    /* GAOKUN_CDSP_MMAP_ADD_PAGES (0x1000) */
    uint32_t reserved; /* must be 0 */
    uint64_t vaddrin;  /* must be 0 */
    uint64_t size;     /* requested byte length (1 .. 32 MiB) */
} gaokun_cdsp_req_mmap_req_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_req_mmap_req_t) == 24u,
                      "gaokun_cdsp_req_mmap_req_t ABI size must be 24 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint64_t vaddrout;    /* DSP VA returned by FASTRPC_RMID_INIT_MMAP */
    uint64_t mapped_size; /* 4 KiB-aligned DMA length mapped on DSP */
    int32_t  dsp_retval;  /* FastRPC retval (0 = AEE_SUCCESS) */
    uint32_t reserved;
} gaokun_cdsp_req_mmap_resp_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_req_mmap_resp_t) == 24u,
                      "gaokun_cdsp_req_mmap_resp_t ABI size must be 24 bytes");

/* Sel 14 (GaokunCdspMethodReqMunmap): 24 B in -> 8 B out */
typedef struct __attribute__((packed, aligned(8))) {
    uint64_t vaddrout; /* DSP VA returned by ReqMmap */
    uint64_t size;     /* original req size, mapped_size, or 0 to match by vaddrout */
    uint64_t reserved; /* must be 0 */
} gaokun_cdsp_req_munmap_req_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_req_munmap_req_t) == 24u,
                      "gaokun_cdsp_req_munmap_req_t ABI size must be 24 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    int32_t  dsp_retval; /* FastRPC retval (0 = AEE_SUCCESS) */
    uint32_t reserved;
} gaokun_cdsp_req_munmap_resp_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_cdsp_req_munmap_resp_t) == 8u,
                      "gaokun_cdsp_req_munmap_resp_t ABI size must be 8 bytes");

/* Apple H11ANEIn / ANEDriver selector=2 (ANE_ProgramSendRequest) payload */
#define GAOKUN_ANE_MAX_SURFACES      255u
#define GAOKUN_ANE_REQ_MIN_BYTES     0x0820u /* 2,080 bytes */
#define GAOKUN_ANE_REQ_FULL_BYTES    0x0C50u /* 3,152 bytes */
#define GAOKUN_ANE_ASYNC_REF_CNT     13u

typedef struct __attribute__((packed)) {
    uint64_t programHandle;                            /* +0x000 */
    uint64_t transactionHandle;                        /* +0x008 */
    uint32_t requestType;                              /* +0x010 */
    uint32_t qos;                                      /* +0x014 */
    uint32_t reserved0;                                /* +0x018 */
    uint32_t procedureIndex;                           /* +0x01c */
    uint32_t numInputs;                                /* +0x020 */
    uint32_t surfaceIDs[GAOKUN_ANE_MAX_SURFACES];      /* +0x024 .. +0x41f */
    uint32_t symbolIndices[GAOKUN_ANE_MAX_SURFACES];   /* +0x420 .. +0x81b */
    uint32_t numOutputs;                               /* +0x81c */
    uint8_t  tailPad[GAOKUN_ANE_REQ_FULL_BYTES - GAOKUN_ANE_REQ_MIN_BYTES];
} gaokun_ane_send_req_args_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_ane_send_req_args_t) == GAOKUN_ANE_REQ_FULL_BYTES,
                      "ANEProgramRequestArgs must be 0xC50 (3152) bytes");
GK_CDSP_STATIC_ASSERT(offsetof(gaokun_ane_send_req_args_t, surfaceIDs) == 0x024u,
                      "surfaceIDs offset mismatch");
GK_CDSP_STATIC_ASSERT(offsetof(gaokun_ane_send_req_args_t, symbolIndices) == 0x420u,
                      "symbolIndices offset mismatch");
GK_CDSP_STATIC_ASSERT(offsetof(gaokun_ane_send_req_args_t, numOutputs) == 0x81cu,
                      "numOutputs offset mismatch");

/* Kernel <-> gaokun-aned tunnel request & response envelopes */
typedef struct __attribute__((packed, aligned(8))) {
    uint64_t req_id;
    uint32_t client_pid;
    uint32_t selector;       /* 0..6 on H11ANEIn UserClient */
    uint32_t is_async;
    uint32_t struct_in_sz;
    uint32_t struct_out_cap;
    uint32_t scalar_in_cnt;
    uint64_t scalar_in[8];
    uint8_t  struct_in[GAOKUN_ANE_REQ_FULL_BYTES];
} gaokun_ane_tunnel_req_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_ane_tunnel_req_t) == 3248u,
                      "gaokun_ane_tunnel_req_t ABI size mismatch");
GK_CDSP_STATIC_ASSERT(offsetof(gaokun_ane_tunnel_req_t, scalar_in) == 32u,
                      "scalar_in offset must be 8-byte aligned");

typedef struct __attribute__((packed, aligned(8))) {
    uint64_t req_id;
    int32_t  kr;             /* kern_return_t */
    uint32_t struct_out_sz;
    uint32_t send_async;
    int32_t  async_status;
    uint32_t async_ref_cnt;  /* MUST be GAOKUN_ANE_ASYNC_REF_CNT (13) for FrameDone */
    uint32_t pad0;
    uint64_t async_refs[16];
    uint8_t  struct_out[256];
} gaokun_ane_tunnel_resp_t;

GK_CDSP_STATIC_ASSERT(sizeof(gaokun_ane_tunnel_resp_t) == 416u,
                      "gaokun_ane_tunnel_resp_t ABI size mismatch");

#ifdef __cplusplus
} /* extern "C" */
#endif

#undef GK_CDSP_STATIC_ASSERT
#endif /* GAOKUN_CDSP_ABI_H */
