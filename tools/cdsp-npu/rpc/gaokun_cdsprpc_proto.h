/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Pure freestanding C11/C++17 protocol & ABI definitions for Gaokun CDSP0
 * (SC8280XP Hexagon v68 remoteproc_nsp0) userland FastRPC runtime.
 *
 * Mirrors:
 *   - board/gaokun3/native/GaokunCdspAbi.h (kernel <-> userland IOUserClient ABI)
 *   - Linux drivers/misc/fastrpc.c & uapi/misc/fastrpc.h (Qualcomm FastRPC scalars)
 *   - Qualcomm remotectl / adsp_listener / apps_std wire encoding */
#ifndef GAOKUN_CDSPRPC_PROTO_H
#define GAOKUN_CDSPRPC_PROTO_H

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#if defined(__has_include)
#if __has_include("GaokunCdspAbi.h")
#include "GaokunCdspAbi.h"
#elif __has_include("board/gaokun3/native/GaokunCdspAbi.h")
#include "board/gaokun3/native/GaokunCdspAbi.h"
#endif
#endif

#ifdef __cplusplus
#define GK_RPC_STATIC_ASSERT(cond, msg) static_assert(cond, msg)
extern "C" {
#else
#define GK_RPC_STATIC_ASSERT(cond, msg) _Static_assert(cond, msg)
#endif

/* ---- Base GaokunCdspAbi.h definitions (when compiled standalone) ---- */
#ifndef GAOKUN_CDSP_ABI_H

#define GAOKUN_CDSP_ABI_VERSION      0x00010000u
#define GAOKUN_CDSP_SERVICE_NAME     "GaokunCdsp"
#define GAOKUN_ANE_DRIVER_NAME       "H11ANEIn"

#define GAOKUN_CDSP_IOVA_MIN         0x10000000u
#define GAOKUN_CDSP_IOVA_MAX_EXCL    0xf0000000u
#define GAOKUN_CDSP_IOVA_SPAN        (GAOKUN_CDSP_IOVA_MAX_EXCL - GAOKUN_CDSP_IOVA_MIN)
#define GAOKUN_CDSP_PAGE_ALIGN       0x00004000u /* 16 KiB host page alignment */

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
};

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t abi_version;
    uint32_t stage;
    uint32_t smp2p_ready;
    uint32_t glink_up;
    uint32_t cb_reg;
    uint32_t smmu_cb_idx;
    uint32_t sid;
    uint32_t pd_unsigned;
    uint64_t invoke_count;
    uint64_t invoke_err_count;
    uint64_t mapped_bytes;
    uint64_t iosurface_hits;
} gaokun_cdsp_info_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_info_t) == 64u,
                     "gaokun_cdsp_info_t ABI size must be 64 bytes");

#endif /* GAOKUN_CDSP_ABI_H */

/* ---- GaokunCdspUserClient Selector 1..6, 8 Payload Contracts ---- */
#if !defined(GAOKUN_CDSP_ABI_H) || !defined(GAOKUN_CDSP_MAX_INVOKE_ARGS)

#define GAOKUN_CDSP_ATTR_DEBUG            (1u << 0)
#define GAOKUN_CDSP_ATTR_PTRACE           (1u << 1)
#define GAOKUN_CDSP_ATTR_CRC              (1u << 2)
#define GAOKUN_CDSP_ATTR_UNSIGNED_MODULE  (1u << 3)
#define GAOKUN_CDSP_ATTR_ROOT_PD          (1u << 31)

#define GAOKUN_CDSP_SESSION_FLAG_UNSIGNED (1u << 0)
#define GAOKUN_CDSP_SESSION_FLAG_ROOT_PD  (1u << 1)
#define GAOKUN_CDSP_SESSION_FLAG_COHERENT (1u << 2)

#define GAOKUN_CDSP_BUF_FLAG_RO           (1u << 0)
#define GAOKUN_CDSP_BUF_FLAG_NONCOH       (1u << 1)

#define GAOKUN_CDSP_MAX_INVOKE_ARGS       16u
#define GAOKUN_CDSP_INVOKE_FLAG_TIMEOUT   (1u << 0)
#define GAOKUN_CDSP_INVOKE_FLAG_QUARANT   (1u << 1)

#define GAOKUN_CDSP_LISTENER_FLAG_INIT2   (1u << 0)
#define GAOKUN_CDSP_LISTENER_FLAG_CLOSE   (1u << 1)
#define GAOKUN_CDSP_LISTENER_OK           0u
#define GAOKUN_CDSP_LISTENER_TIMEOUT      1u
#define GAOKUN_CDSP_LISTENER_CLOSED       2u
#define GAOKUN_CDSP_LISTENER_ERR          3u

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t attrs;            /* bit 3 = GK_FASTRPC_MODE_UNSIGNED_MODULE */
    uint32_t shell_buf_handle; /* 0 for Root PD; AllocDma handle holding fastrpc_shell_unsigned_3 */
    uint32_t shell_bytes;      /* <= 2 MiB (INIT_FILELEN_MAX) */
    uint32_t sig_bytes;        /* 0 for Unsigned PD */
    uint64_t reserved[2];
} gaokun_cdsp_session_init_req_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_session_init_req_t) == 32u,
                     "gaokun_cdsp_session_init_req_t must be 32 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t client_id;
    uint32_t cb_reg;
    uint32_t smmu_cb_idx;
    uint32_t sid;
    int32_t  dsp_retval;
    uint32_t flags;            /* bit 0 = unsigned_pd */
    uint64_t reserved;
} gaokun_cdsp_session_init_resp_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_session_init_resp_t) == 32u,
                     "gaokun_cdsp_session_init_resp_t must be 32 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint64_t size;
    uint32_t flags;            /* GAOKUN_CDSP_BUF_FLAG_RO */
    uint32_t reserved;
} gaokun_cdsp_alloc_dma_req_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_alloc_dma_req_t) == 16u,
                     "gaokun_cdsp_alloc_dma_req_t must be 16 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t surface_id;
    uint32_t seed;             /* IOSurfaceGetSeed() generation check */
    uint32_t flags;            /* GAOKUN_CDSP_BUF_FLAG_RO */
    uint32_t reserved;
    uint64_t expected_bytes;
} gaokun_cdsp_import_iosurface_req_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_import_iosurface_req_t) == 24u,
                     "gaokun_cdsp_import_iosurface_req_t must be 24 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t buf_handle;
    uint32_t cb_reg;
    uint32_t iova;
    uint32_t mapped_size;
    uint64_t dsp_addr;         /* ((uint64_t)cb_reg << 32) | iova */
    uint64_t user_va;          /* mapped user VA for AllocDma (0 if mapped separately or IOSurface) */
} gaokun_cdsp_buf_resp_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_buf_resp_t) == 32u,
                     "gaokun_cdsp_buf_resp_t must be 32 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint64_t ptr;              /* userland buffer VA (when buf_handle == 0) */
    uint64_t length;           /* byte length */
    uint32_t buf_handle;       /* 0 = inline user buffer; >0 = pre-mapped DMA/IOSurface handle */
    uint32_t offset;           /* byte offset within buf_handle */
} gaokun_cdsp_invoke_arg_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_invoke_arg_t) == 24u,
                     "gaokun_cdsp_invoke_arg_t must be 24 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t handle;           /* FastRPC remote handle (1 = INIT forbidden from userland) */
    uint32_t sc;               /* FastRPC scalars word */
    uint32_t n_args;           /* <= GAOKUN_CDSP_MAX_INVOKE_ARGS */
    uint32_t timeout_ms;       /* 0 = kernel default (5000 ms) */
    gaokun_cdsp_invoke_arg_t args[GAOKUN_CDSP_MAX_INVOKE_ARGS];
} gaokun_cdsp_invoke_req_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_invoke_req_t) == 400u,
                     "gaokun_cdsp_invoke_req_t must be 400 bytes");
GK_RPC_STATIC_ASSERT(offsetof(gaokun_cdsp_invoke_req_t, args) == 16u,
                     "gaokun_cdsp_invoke_req_t args offset must be 16");

typedef struct __attribute__((packed, aligned(8))) {
    int32_t  dsp_retval;
    uint32_t flags;
    uint64_t elapsed_us;
} gaokun_cdsp_invoke_resp_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_invoke_resp_t) == 16u,
                     "gaokun_cdsp_invoke_resp_t must be 16 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t prev_ctx;
    uint32_t prev_result;
    uint32_t out_buf_handle;
    uint32_t out_buf_len;
    uint32_t in_buf_handle;
    uint32_t in_buf_cap;
    uint32_t timeout_ms;
    uint32_t flags;
} gaokun_cdsp_listener_req_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_listener_req_t) == 32u,
                     "gaokun_cdsp_listener_req_t must be 32 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint32_t in_buf_len;
    uint32_t status;           /* 0 = call received, 1 = timeout, 2 = closed */
    uint32_t reserved;
} gaokun_cdsp_listener_resp_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_listener_resp_t) == 24u,
                     "gaokun_cdsp_listener_resp_t must be 24 bytes");

#endif /* !GAOKUN_CDSP_ABI_H || !GAOKUN_CDSP_MAX_INVOKE_ARGS */

/* ---- GaokunCdspUserClient Selector 13..14 (apps_mem ReqMmap / ReqMunmap) ---- */
#ifndef GAOKUN_CDSP_MMAP_ADD_PAGES
#define GAOKUN_CDSP_MMAP_ADD_PAGES        0x1000u
#endif
#ifndef GAOKUN_CDSP_REQ_MMAP_MAX_BYTES
#define GAOKUN_CDSP_REQ_MMAP_MAX_BYTES    (32u * 1024u * 1024u)
#endif

#ifndef GAOKUN_CDSP_REQ_MMAP_ABI_DEFINED
#define GAOKUN_CDSP_REQ_MMAP_ABI_DEFINED 1

enum {
    GaokunCdspMethodReqMmap         = 13u,
    GaokunCdspMethodReqMunmap       = 14u,
};

typedef struct __attribute__((packed, aligned(8))) {
    uint32_t flags;            /* GAOKUN_CDSP_MMAP_ADD_PAGES (0x1000u) */
    uint32_t reserved;         /* 0 */
    uint64_t vaddrin;          /* 0 */
    uint64_t size;             /* 1 <= size <= 32 MiB */
} gaokun_cdsp_req_mmap_req_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_req_mmap_req_t) == 24u,
                     "gaokun_cdsp_req_mmap_req_t must be 24 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint64_t vaddrout;
    uint64_t mapped_size;
    int32_t  dsp_retval;
    uint32_t reserved;
} gaokun_cdsp_req_mmap_resp_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_req_mmap_resp_t) == 24u,
                     "gaokun_cdsp_req_mmap_resp_t must be 24 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    uint64_t vaddrout;
    uint64_t size;             /* original req_size, mapped_size, or 0 */
    uint64_t reserved;         /* 0 */
} gaokun_cdsp_req_munmap_req_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_req_munmap_req_t) == 24u,
                     "gaokun_cdsp_req_munmap_req_t must be 24 bytes");

typedef struct __attribute__((packed, aligned(8))) {
    int32_t  dsp_retval;
    uint32_t reserved;
} gaokun_cdsp_req_munmap_resp_t;

GK_RPC_STATIC_ASSERT(sizeof(gaokun_cdsp_req_munmap_resp_t) == 8u,
                     "gaokun_cdsp_req_munmap_resp_t must be 8 bytes");

#endif /* GAOKUN_CDSP_REQ_MMAP_ABI_DEFINED */

/* ---- Qualcomm FastRPC Scalar & Protocol Constants ---- */
#define GK_FASTRPC_DOMAIN_CDSP            3u
#define GK_FASTRPC_HANDLE_REMOTECTL       0u
#define GK_FASTRPC_HANDLE_INIT            1u
#define GK_FASTRPC_HANDLE_DSP_UTILITIES   2u
#define GK_FASTRPC_HANDLE_ADSP_LISTENER   3u
#define GK_FASTRPC_MAX_STATIC_HANDLE      20u

#define GK_FASTRPC_MODE_DEBUG             (1u << 0)
#define GK_FASTRPC_MODE_PTRACE            (1u << 1)
#define GK_FASTRPC_MODE_CRC               (1u << 2)
#define GK_FASTRPC_MODE_UNSIGNED_MODULE   (1u << 3)
#define GK_FASTRPC_MODE_ADAPTIVE_QOS      (1u << 4)
#define GK_FASTRPC_MODE_SYSTEM_PROCESS    (1u << 5)
#define GK_FASTRPC_MODE_PRIVILEGED        (1u << 6)

#define GK_FASTRPC_INIT_FILELEN_MAX       (2u * 1024u * 1024u) /* 2 MiB */
#define GK_FASTRPC_MAX_URI_LEN            512u
#define GK_FASTRPC_MAX_DLERR_LEN          512u

/* AEE standard return codes (Qualcomm FastRPC / apps_std; prefixed GK_RPC_AEE_*
 * to avoid colliding with enum GaokunAeeErr in gaokun_fastrpc_skel.h). */
#define GK_RPC_AEE_SUCCESS                0u
#define GK_RPC_AEE_EFAILED                1u
#define GK_RPC_AEE_ENOMEMORY              2u
#define GK_RPC_AEE_EINVALID               14u
#define GK_RPC_AEE_EUNSUPPORTED           20u
#define GK_RPC_AEE_EPRIVLEVEL             22u
#define GK_RPC_AEE_ENOSUCHINTERFACE       0xFFFFFFFBu /* (uint32_t)-5 */

/* Qualcomm FastRPC scalars bitfield:
 *   [31:29] attr (3 bits)
 *   [28:24] method (5 bits)
 *   [23:16] inbufs (8 bits)
 *   [15:8]  outbufs (8 bits)
 *   [7:4]   indma / inhandles (4 bits)
 *   [3:0]   outdma / outhandles (4 bits) */
#define GK_FASTRPC_BUILD_SCALARS(attr, method, inb, outb, inh, outh) \
    ((((uint32_t)(attr) & 0x07u) << 29) | \
     (((uint32_t)(method) & 0x1fu) << 24) | \
     (((uint32_t)(inb) & 0xffu) << 16) | \
     (((uint32_t)(outb) & 0xffu) << 8) | \
     (((uint32_t)(inh) & 0x0fu) << 4) | \
     ((uint32_t)(outh) & 0x0fu))

#define GK_FASTRPC_SCALARS(method, inb, outb) \
    GK_FASTRPC_BUILD_SCALARS(0u, (method), (inb), (outb), 0u, 0u)

#define GK_REMOTE_SCALARS_ATTR(sc)        (((uint32_t)(sc) >> 29) & 0x07u)
#define GK_REMOTE_SCALARS_METHOD(sc)      (((uint32_t)(sc) >> 24) & 0x1fu)
#define GK_REMOTE_SCALARS_INBUFS(sc)      (((uint32_t)(sc) >> 16) & 0xffu)
#define GK_REMOTE_SCALARS_OUTBUFS(sc)     (((uint32_t)(sc) >> 8) & 0xffu)
#define GK_REMOTE_SCALARS_INHANDLES(sc)   (((uint32_t)(sc) >> 4) & 0x0fu)
#define GK_REMOTE_SCALARS_OUTHANDLES(sc)  ((uint32_t)(sc) & 0x0fu)
#define GK_REMOTE_SCALARS_LENGTH(sc)      (GK_REMOTE_SCALARS_INBUFS(sc) + \
                                           GK_REMOTE_SCALARS_OUTBUFS(sc) + \
                                           GK_REMOTE_SCALARS_INHANDLES(sc) + \
                                           GK_REMOTE_SCALARS_OUTHANDLES(sc))

/* remotectl (handle 0) methods */
#define GK_REMOTECTL_OPEN                 0u
#define GK_REMOTECTL_CLOSE                1u
#define GK_REMOTECTL_OPEN1                2u

/* Gaokun Hexagon v68 HTP skel methods (bit-exact with tools/cdsp-npu/dsp/gaokun_fastrpc_skel.h) */
#define GK_SKEL_METHOD_ECHO               0u
#define GK_SKEL_METHOD_GET_CAPS           1u
#define GK_SKEL_METHOD_EXEC_GRAPH         2u
#define GK_SKEL_CAPS_MAGIC                  0x474B4350u /* "GKCP" */
#define GK_SKEL_REQ_MAGIC                   0x474B5251u /* "GKRQ" */
#define GK_SKEL_RESP_MAGIC                  0x474B5253u /* "GKRS" */
#define GK_SKEL_EXEC_FLAG_CALLER_VTCM       (1u << 0)   /* last outbuf is caller VTCM scratchpad */
#define GK_SKEL_EXEC_FLAG_ALLOW_INBUF0_PROF (1u << 1)   /* allow prof write to EXT_BUF[0] */
#define GK_SKEL_EXEC_FLAGS_MASK             (GK_SKEL_EXEC_FLAG_CALLER_VTCM | \
                                             GK_SKEL_EXEC_FLAG_ALLOW_INBUF0_PROF)

/* Userland FastRPC invoke argument descriptor (distinct from DSP remote_arg union) */
typedef struct {
    void     *pv;         /* CPU pointer (for inline inbuf/outbuf) */
    size_t    nLen;       /* length in bytes */
    uint32_t  buf_handle; /* 0 = inline CPU buffer; >0 = pre-mapped DMA/IOSurface handle */
    uint32_t  offset;     /* byte offset within buf_handle */
} gk_cdsp_rpc_arg_t;

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t bytes_echoed;
    uint32_t crc32;
    uint64_t pcycles;
} gk_cdsp_echo_stat_t;

GK_RPC_STATIC_ASSERT(sizeof(gk_cdsp_echo_stat_t) == 16u,
                     "gk_cdsp_echo_stat_t must be 16 bytes");

/* Bit-exact with gk_frpc_caps_t in gaokun_fastrpc_skel.h */
typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;              /* GK_SKEL_CAPS_MAGIC ("GKCP") */
    uint32_t abi_version;        /* GAOKUN_NPU_GRAPH_VERSION */
    uint32_t arch_version;       /* 0x68 on Hexagon v68 */
    uint32_t hvx_width_bytes;    /* 128 on HVX-128B */
    uint32_t hvx_threads;        /* 4 on SC8280XP v68 */
    uint32_t hmx_supported;      /* 1 = Block-32 FWHT+W8A8 U8xS8 ready */
    uint32_t vtcm_scratch_bytes; /* Built-in static scratchpad bytes */
    uint32_t max_quant_k;
    uint32_t max_tensors;
    uint32_t max_ops;
    uint32_t op_mask;
    uint32_t feature_flags;
    uint64_t pcycles_now;
    uint32_t reserved[2];
} gk_cdsp_skel_caps_t;

GK_RPC_STATIC_ASSERT(sizeof(gk_cdsp_skel_caps_t) == 64u,
                     "gk_cdsp_skel_caps_t must be 64 bytes");

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;              /* GK_SKEL_REQ_MAGIC ("GKRQ") */
    uint32_t abi_version;
    uint32_t flags;
    uint32_t n_ext_in;
    uint32_t n_ext_out;
    uint32_t reserved[3];
} gk_cdsp_exec_req_t;

GK_RPC_STATIC_ASSERT(sizeof(gk_cdsp_exec_req_t) == 32u,
                     "gk_cdsp_exec_req_t must be 32 bytes");

typedef struct __attribute__((packed, aligned(4))) {
    uint32_t magic;              /* GK_SKEL_RESP_MAGIC ("GKRS") */
    uint32_t abi_version;
    int32_t  graph_rc;
    uint32_t ops_executed;
    uint64_t total_pcycles;
    uint32_t vtcm_used;
    uint32_t reserved;
} gk_cdsp_exec_resp_t;

GK_RPC_STATIC_ASSERT(sizeof(gk_cdsp_exec_resp_t) == 32u,
                     "gk_cdsp_exec_resp_t must be 32 bytes");

/* ---- Little-Endian Unaligned Helpers ---- */
static inline uint16_t gk_rpc_rd16(const uint8_t *p) {
    return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8));
}

static inline uint32_t gk_rpc_rd32(const uint8_t *p) {
    return (uint32_t)gk_rpc_rd16(p) | ((uint32_t)gk_rpc_rd16(p + 2) << 16);
}

static inline uint64_t gk_rpc_rd64(const uint8_t *p) {
    return (uint64_t)gk_rpc_rd32(p) | ((uint64_t)gk_rpc_rd32(p + 4) << 32);
}

static inline void gk_rpc_wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)(v & 0xffu);
    p[1] = (uint8_t)((v >> 8) & 0xffu);
    p[2] = (uint8_t)((v >> 16) & 0xffu);
    p[3] = (uint8_t)((v >> 24) & 0xffu);
}

static inline void gk_rpc_wr64(uint8_t *p, uint64_t v) {
    gk_rpc_wr32(p, (uint32_t)(v & 0xffffffffu));
    gk_rpc_wr32(p + 4, (uint32_t)(v >> 32));
}

/* ---- Reverse-RPC Packed Buffer Codec (adsp_listener_next2) ---- */
#define GK_REV_MAX_BUFS 8u

typedef struct {
    const uint8_t *p;
    uint32_t       s;
} gk_rev_iobuf_t;

typedef struct {
    gk_rev_iobuf_t in[GK_REV_MAX_BUFS];
    uint32_t       out_req[GK_REV_MAX_BUFS];
    uint32_t       n_in;
    uint32_t       n_out;
    int            has_out_req;
} gk_rev_decoded_call_t;

/* Decode FastRPC reverse-call packed input blob:
 *   n_in times: [u32 len][pad-to-8 if len>0][len bytes]
 *   optionally followed by n_out trailing [u32 outLen] values. */
static inline int gk_fastrpc_decode_inbufs(const uint8_t *src, uint32_t len,
                                           uint32_t n_in, uint32_t n_out,
                                           gk_rev_decoded_call_t *out) {
    if (!out) return 0;
    memset(out, 0, sizeof(*out));
    if (n_in > GK_REV_MAX_BUFS || n_out > GK_REV_MAX_BUFS) return 0;
    if (!src && (n_in > 0u || len > 0u)) return 0;

    uint32_t pos = 0u;
    for (uint32_t i = 0u; i < n_in; ++i) {
        if (pos > len || len - pos < 4u) return 0;
        const uint32_t sz = gk_rpc_rd32(src + pos);
        pos += 4u;
        if (sz > 0u) {
            const uint32_t pad = (8u - (pos & 7u)) & 7u;
            if (pad > len - pos || sz > len - pos - pad) return 0;
            pos += pad;
            out->in[i].p = src + pos;
            out->in[i].s = sz;
            pos += sz;
        }
    }
    out->n_in = n_in;
    out->n_out = n_out;
    if (n_out > 0u && (len - pos) >= n_out * 4u) {
        for (uint32_t j = 0u; j < n_out; ++j) {
            out->out_req[j] = gk_rpc_rd32(src + pos + j * 4u);
        }
        out->has_out_req = 1;
    }
    return 1;
}

static inline uint32_t gk_fastrpc_encode_outbufs(const gk_rev_iobuf_t *bufs, uint32_t n_bufs,
                                                 uint8_t *dst, uint32_t cap) {
    if (n_bufs > GK_REV_MAX_BUFS) return 0u;
    if ((!dst || !bufs) && n_bufs > 0u) return 0u;

    uint32_t pos = 0u;
    for (uint32_t i = 0u; i < n_bufs; ++i) {
        if (4u > cap - pos) return 0u;
        gk_rpc_wr32(dst + pos, bufs[i].s);
        pos += 4u;
        if (bufs[i].s > 0u) {
            const uint32_t pad = (8u - (pos & 7u)) & 7u;
            if (pad > cap - pos || bufs[i].s > cap - pos - pad) return 0u;
            if (pad) {
                memset(dst + pos, 0, pad);
                pos += pad;
            }
            if (bufs[i].p) {
                memcpy(dst + pos, bufs[i].p, bufs[i].s);
            } else {
                memset(dst + pos, 0, bufs[i].s);
            }
            pos += bufs[i].s;
        }
    }
    return pos;
}

/* ---- ELF32 Hexagon v68 Shared Object Validator ---- */
static inline int gk_cdsp_validate_hexagon_elf(const uint8_t *buf, size_t len,
                                               uint32_t *out_flags) {
    if (out_flags) *out_flags = 0u;
    if (!buf || len < 52u || len > 16u * 1024u * 1024u) return 0;
    /* \x7fELF, ELFCLASS32(1), ELFDATA2LSB(1), EV_CURRENT(1) */
    if (buf[0] != 0x7fu || buf[1] != 'E' || buf[2] != 'L' || buf[3] != 'F') return 0;
    if (buf[4] != 1u || buf[5] != 1u || buf[6] != 1u) return 0;
    const uint16_t e_type    = gk_rpc_rd16(buf + 16u);
    const uint16_t e_machine = gk_rpc_rd16(buf + 18u);
    const uint32_t e_version = gk_rpc_rd32(buf + 20u);
    const uint32_t e_flags   = gk_rpc_rd32(buf + 36u);
    const uint16_t e_ehsize  = gk_rpc_rd16(buf + 40u);
    if (e_type != 3u /* ET_DYN */ || e_machine != 0xa4u /* EM_HEXAGON */ ||
        e_version != 1u || e_ehsize != 52u) {
        return 0;
    }
    if (out_flags) *out_flags = e_flags;
    return 1;
}

#ifdef __cplusplus
} /* extern "C" */
#endif

#undef GK_RPC_STATIC_ASSERT
#endif /* GAOKUN_CDSPRPC_PROTO_H */
