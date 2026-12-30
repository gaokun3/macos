// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding SC8280XP (gaokun3) CDSP0 (remoteproc_nsp0) attach-only
// transport, concurrent 16-slot FastRPC wire codec & argument packer,
// disjoint 3-window DMA layout (forward invoke / concurrent listener /
// exclusive top 4 KiB release page), and sysctl status formatter.
//
// Grounded in gaokun3-linux sc8280xp.dtsi, qcom_q6v5_pas.c & drivers/misc/fastrpc.c:
//   - remoteproc_nsp0: remote-pid = 5, crash_reason_smem = 601 (global SMEM)
//   - smp2p-nsp0: SMEM <94> (inbound CDSP->APSS), <432> (outbound APSS->CDSP)
//   - glink-edge: SMEM 478 (desc), 479 (TX 0x4000), 480 (RX), IPCC_CLIENT_CDSP = 6
//   - fastrpc: "fastrpcglink-apps-dsp", compute-cb@{1..8, 11..15}, mask 0x0420
//
// Hard Safety Invariants:
//   - NEVER call PAS_INIT_IMAGE / PAS_AUTH_AND_RESET / PAS_SHUTDOWN on NSP0.
//   - Attach-only: requires gk-nsp0-pre=0 from UEFI qebspil and gk-cdsp != 0.
//   - Disjoint top 4 KiB release DMA page so timeout aborts NEVER overwrite
//     in-flight invoke or listener DMA pages.
//   - Strict timeout quarantine: timed-out DMA/SMMU banks are NEVER freed or
//     unmapped while CDSP may still hold IOVA references.
//   - Pure integer (zero FP; -mgeneral-regs-only safe) & zero static mutable state.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

#include "GaokunCdspAbi.h"
#include "GaokunCdspDma.h"
extern "C" {
#include "QcomGlink.h"
#include "QcomSmp2p.h"
}

namespace gaokun::cdsp {

// GLINK receive intent geometry for "fastrpcglink-apps-dsp" (replies are 16 B FrpcRsp).
constexpr uint32_t kFrpcIntentSize      = 256U;
constexpr uint32_t kFrpcIntentCount     = 16U;

// SMP2P slave-kernel status bits (sc8280xp.dtsi:6242-6247)
constexpr uint32_t kSmp2pFatal          = 1U << 0;
constexpr uint32_t kSmp2pReady          = 1U << 1;
constexpr uint32_t kSmp2pHandover       = 1U << 2;
constexpr uint32_t kSmp2pStopped        = kSmp2pFatal | (1U << 3) | (1U << 7);
constexpr int32_t  kUnknownSlave        = -1;

// FastRPC protection domains, handles, method IDs (drivers/misc/fastrpc.c)
constexpr uint32_t kPdRoot              = 0U;
constexpr uint32_t kPdUser              = 1U;
constexpr uint32_t kFrpcHandleRemCtl    = 0U;
constexpr uint32_t kFrpcHandleInit      = 1U;
constexpr uint32_t kFrpcHandleDspUtils  = 2U;
constexpr uint32_t kFrpcHandleListener  = 3U;

constexpr uint32_t kFrpcRmidAttach      = 0U;
constexpr uint32_t kFrpcRmidRelease     = 1U;
constexpr uint32_t kFrpcRmidMmap        = 4U;
constexpr uint32_t kFrpcRmidMunmap      = 5U;
constexpr uint32_t kFrpcRmidCreate      = 6U;
constexpr uint32_t kFrpcRmidCreateAttr  = 7U;
constexpr uint32_t kFrpcMidInit2        = 3U;
constexpr uint32_t kFrpcMidNext2        = 4U;

constexpr uint64_t kFrpcPdNotifyCtx     = 0xABCDABCDULL;
constexpr int32_t  kFrpcDspUnsupported  = static_cast<int32_t>(0x80000414U);

// DSP attribute indices returned by FASTRPC_DSP_UTILITIES_HANDLE method 0
constexpr uint32_t kDspAttrMaxCount     = 64U;
constexpr uint32_t kDspAttrUnsignedPd   = 1U;
constexpr uint32_t kDspAttrHvx64B       = 2U;
constexpr uint32_t kDspAttrHvx128B      = 3U;
constexpr uint32_t kDspAttrVtcmPage     = 4U;
constexpr uint32_t kDspAttrVtcmCount    = 5U;
constexpr uint32_t kDspAttrArchVer      = 6U;
constexpr uint32_t kDspAttrHmxDepth     = 7U;

// Disjoint 3-window per-session 128 KiB scratch DMA layout (8 x 16 KiB pages):
//   [0x00000 .. 0x0f000) : 60 KiB forward Invoke / SessionInit / Probe scratch
//   [0x0f000 .. 0x1f000) : 64 KiB concurrent ListenerNext metadata scratch
//   [0x1f000 .. 0x20000) :  4 KiB EXCLUSIVE FASTRPC_RMID_INIT_RELEASE page
constexpr uint32_t kFrpcAlign           = 128U;
constexpr uint32_t kFrpcPageSize        = 4096U;
constexpr uint32_t kFrpcScratchBytes    = 131072U; // 128 KiB (16 KiB aligned)
constexpr uint32_t kFrpcFwdOff          = 0U;
constexpr uint32_t kFrpcFwdBytes        = 61440U;  // 60 KiB
constexpr uint32_t kFrpcLstOff          = kFrpcFwdBytes;
constexpr uint32_t kFrpcLstBytes        = 65536U;  // 64 KiB
constexpr uint32_t kFrpcRelOff          = kFrpcLstOff + kFrpcLstBytes;
constexpr uint32_t kFrpcRelBytes        = 4096U;   // top 4 KiB reserved for INIT_RELEASE

constexpr uint32_t kFrpcInitFileLenMax  = 2U * 1024U * 1024U; // INIT_FILELEN_MAX = 2 MiB
constexpr uint32_t kFrpcMaxBufBytes     = 128U * 1024U * 1024U; // 128 MiB per user DMA buf
constexpr uint32_t kFrpcMaxMmapBytes    = GAOKUN_CDSP_REQ_MMAP_MAX_BYTES; // 32 MiB per apps_mem mmap req
constexpr uint32_t kFrpcMaxMmapTotal    = 128U * 1024U * 1024U; // 128 MiB per-session mmap cap
constexpr uint32_t kFrpcMaxListenerCap  = 65536U; // 64 KiB max listener reverse-RPC inbuf
constexpr uint32_t kFrpcDefaultTimeoutMs = 5000U;
constexpr uint32_t kFrpcMaxTimeoutMs     = 30000U;
constexpr uint32_t kFrpcReleaseTimeoutMs = 2000U;

static_assert((kFrpcScratchBytes & (GAOKUN_CDSP_PAGE_ALIGN - 1U)) == 0U);
static_assert(kFrpcRelOff + kFrpcRelBytes == kFrpcScratchBytes);
static_assert((kFrpcFwdOff % kFrpcPageSize) == 0U &&
              (kFrpcLstOff % kFrpcPageSize) == 0U &&
              (kFrpcRelOff % kFrpcPageSize) == 0U);

constexpr uint32_t readLe32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

constexpr uint64_t readLe64(const uint8_t *p) {
    return uint64_t(readLe32(p)) | (uint64_t(readLe32(p + 4)) << 32);
}

inline void writeLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
}

constexpr uint32_t frpcAlignUp(uint32_t v, uint32_t a) {
    return (v + a - 1U) & ~(a - 1U);
}

constexpr uint32_t frpcScalars(uint32_t method, uint32_t inBufs, uint32_t outBufs,
                               uint32_t inHdls = 0U, uint32_t outHdls = 0U) {
    return ((method & 0x1FU) << 24) |
           ((inBufs & 0xFFU) << 16) |
           ((outBufs & 0xFFU) << 8) |
           ((inHdls & 0x0FU) << 4) |
           (outHdls & 0x0FU);
}

constexpr uint32_t scMethod(uint32_t sc)     { return (sc >> 24) & 0x1FU; }
constexpr uint32_t scInBufs(uint32_t sc)     { return (sc >> 16) & 0xFFU; }
constexpr uint32_t scOutBufs(uint32_t sc)    { return (sc >> 8) & 0xFFU; }
constexpr uint32_t scInHandles(uint32_t sc)  { return (sc >> 4) & 0x0FU; }
constexpr uint32_t scOutHandles(uint32_t sc) { return sc & 0x0FU; }
constexpr uint32_t scTotalArgs(uint32_t sc)  {
    return scInBufs(sc) + scOutBufs(sc) + scInHandles(sc) + scOutHandles(sc);
}

// Strict attach-only safety gate: refuse unless UEFI qebspil set gk-nsp0-pre=0,
// rollback opt-out gk-cdsp=0 is NOT set, SMEM crash item 601 is empty or cold
// SFR Init diagnostic, and SMP2P slave-kernel has no fatal/stop bits.
inline bool mayAttach(int32_t pre, uint32_t disabled, int32_t slave, const char *crashText) {
    if (pre != 0 || disabled != 0U) return false;
    if (crashText && crashText[0] != '\0' &&
        strcmp(crashText, "SFR Init: wdog or kernel error suspected.") != 0) {
        return false;
    }
    return slave == kUnknownSlave
               ? true
               : ((static_cast<uint32_t>(slave) & kSmp2pStopped) == 0U);
}

// Bounded atomic snapshot of inbound SMP2P item (94) before QcomSmp2p parsing.
struct SlaveSnapshot {
    uint32_t words[QCOM_SMP2P_ITEM_BYTES / 4U]{};
    int check = -1;
    uint32_t bytes = 0U;

    bool load(const volatile uint32_t *item, uint32_t len) {
        bytes = len;
        check = -1;
        if (!item || len < 20U || (reinterpret_cast<uintptr_t>(item) & 3U)) return false;
        const uint32_t before = item[3];
        const unsigned needed = 5U + 5U * (before >> 16);
        if (needed > len / 4U || needed > sizeof(words) / 4U) {
            check = -5;
            return false;
        }
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        for (unsigned i = 0U; i < needed; ++i) words[i] = item[i];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (before != words[3] || before != item[3]) {
            check = -6;
            return false;
        }
        check = qcom_smp2p_check_in(words, kHostApps, kSmemRemotePid);
        return check == 0;
    }
};

inline bool validFifo(uint32_t head, uint32_t tail, uint32_t size) {
    return size >= 64U && !(size & 7U) && head < size && tail < size && !((head | tail) & 7U);
}

// Attach-only GLINK bind: preserves existing non-zero SMEM FIFO cursors.
inline bool attachGlink(QcomGlink &g, QcomGlinkFifo tx, QcomGlinkFifo rx,
                        void (*kick)(void *), void *kickCtx = nullptr) {
    if (!tx.data || !tx.head || !rx.head || !tx.tail || !rx.tail ||
        !validFifo(*tx.head, *tx.tail, tx.length) ||
        (rx.data ? !validFifo(*rx.head, *rx.tail, rx.length)
                 : (rx.length || *rx.head || *rx.tail))) {
        return false;
    }
    uint32_t localHead = 0U, localTail = 0U;
    QcomGlinkFifo in = rx, out = tx;
    out.head = &localHead;
    in.tail = &localTail;
    qcom_glink_init(&g, out, in, kick, kickCtx);
    g.tx = tx;
    g.rx = rx;
    return true;
}

// FastRPC wire descriptors (verified against drivers/misc/fastrpc.c)
struct FrpcMsg {
    int32_t  client_id;
    int32_t  tid;
    uint64_t ctx;
    uint32_t handle;
    uint32_t sc;
    uint64_t addr;
    uint64_t size;
};
static_assert(sizeof(FrpcMsg) == 40U, "FrpcMsg ABI size");

struct FrpcRsp {
    uint64_t ctx;
    int32_t  retval;
    uint32_t pad;
};
static_assert(sizeof(FrpcRsp) == 16U, "FrpcRsp ABI size");

struct FrpcRemoteBuf {
    uint64_t pv;
    uint64_t len;
};
struct FrpcRemoteDma {
    int32_t  fd;
    uint32_t offset;
    uint32_t len;
    uint32_t pad;
};
union FrpcRemoteArg {
    FrpcRemoteBuf buf;
    FrpcRemoteDma dma;
};
struct FrpcInvokeBuf {
    uint32_t num;
    uint32_t pgidx;
};
struct FrpcPhyPage {
    uint64_t addr;
    uint64_t size;
};
static_assert(sizeof(FrpcRemoteArg) == 16U &&
              sizeof(FrpcInvokeBuf) == 8U &&
              sizeof(FrpcPhyPage) == 16U, "FastRPC metadata ABI");

// Linux fastrpc_init_create_process inbuf (24 B)
struct FrpcInitCreateInbuf {
    int32_t  client_id;
    uint32_t namelen;
    uint32_t filelen;
    uint32_t pageslen;
    uint32_t attrs;
    uint32_t siglen;
};
static_assert(sizeof(FrpcInitCreateInbuf) == 24U, "FrpcInitCreateInbuf ABI size");

// Linux fastrpc_req_mmap / fastrpc_req_munmap wire structs (ARM64 ABI,
// verified against gaokun3-linux/drivers/misc/fastrpc.c:167-194, 2280-2295).
struct FrpcMmapReqMsg {
    int32_t  client_id;
    uint32_t flags;
    uint64_t vaddr;
    int32_t  num;  // sizeof(FrpcPhyPage) == 16
    uint32_t pad0;
};
static_assert(sizeof(FrpcMmapReqMsg) == 24U, "FrpcMmapReqMsg ABI size");

struct FrpcMmapRspMsg {
    uint64_t vaddr;
};
static_assert(sizeof(FrpcMmapRspMsg) == 8U, "FrpcMmapRspMsg ABI size");

struct FrpcMunmapReqMsg {
    int32_t  client_id;
    uint32_t pad0;
    uint64_t vaddr;
    uint64_t size;
};
static_assert(sizeof(FrpcMunmapReqMsg) == 24U, "FrpcMunmapReqMsg ABI size");

// Descriptor for one argument passed into packInvoke()
struct FrpcArgSpec {
    const uint8_t *inlineIn     = nullptr; // non-null for inline input args
    uint32_t       len          = 0U;      // byte length
    bool           external     = false;   // true = zero-copy mapped DMA/IOSurface
    uint32_t       extHandle    = 0U;      // buf_handle (used for DMA handle args)
    uint32_t       extOffset    = 0U;      // byte offset inside external buffer
    uint64_t       extDspAddr   = 0ULL;    // ((cb_reg << 32) | iova) of external buffer base
    uint32_t       extMappedLen = 0U;      // total mapped length of external buffer
};

struct FrpcPackedLayout {
    uint32_t msgSize = 0U;
    uint32_t outOff[GAOKUN_CDSP_MAX_INVOKE_ARGS]{};
    uint32_t outLen[GAOKUN_CDSP_MAX_INVOKE_ARGS]{};
    bool     outExternal[GAOKUN_CDSP_MAX_INVOKE_ARGS]{};
};

// Overflow-proof FastRPC message packer supporting both inline args (in scratch
// window) and zero-copy external DMA/IOSurface args. Never leaks kernel VAs
// into rpra[].pv (always encodes DSP IOVA+offset).
inline bool packInvoke(uint8_t *winVa, uint64_t winDspAddr, uint32_t winBytes,
                       int32_t clientId, int32_t tid, bool isKernel,
                       uint64_t ctx, uint32_t handle, uint32_t sc,
                       const FrpcArgSpec *specs, uint32_t nSpecs,
                       FrpcMsg &msgOut, FrpcPackedLayout &layOut) {
    msgOut = {};
    layOut = {};
    if (!winVa || !winDspAddr || winBytes < kFrpcPageSize ||
        (winDspAddr & 0xFFFULL) != 0U || (winBytes & 0xFFFU) != 0U) {
        return false;
    }
    // Validate scratch window itself obeys QuRT cb_reg + < 0xf0000000 ceiling!
    const uint32_t winCbReg = static_cast<uint32_t>(winDspAddr >> 32);
    const uint32_t winIova = static_cast<uint32_t>(winDspAddr & 0xFFFFFFFFULL);
    if (!gaokun_cdsp_valid_cb_reg(winCbReg) ||
        winIova < GAOKUN_CDSP_IOVA_MIN || winIova >= GAOKUN_CDSP_IOVA_MAX_EXCL ||
        winBytes > GAOKUN_CDSP_IOVA_MAX_EXCL - winIova) {
        return false;
    }

    const uint32_t nIn = scInBufs(sc);
    const uint32_t nOut = scOutBufs(sc);
    const uint32_t nInHdl = scInHandles(sc);
    const uint32_t nOutHdl = scOutHandles(sc);
    const uint32_t nBufs = nIn + nOut;
    const uint32_t nScalars = nBufs + nInHdl + nOutHdl;
    if (nScalars > GAOKUN_CDSP_MAX_INVOKE_ARGS || nSpecs != nScalars) return false;
    if (nScalars > 0U && !specs) return false;

    const uint32_t metaBytes =
        static_cast<uint32_t>(sizeof(FrpcRemoteArg) + sizeof(FrpcInvokeBuf) + sizeof(FrpcPhyPage)) * nScalars +
        16U * 8U + 64U * 4U + 4U;
    uint32_t off = frpcAlignUp(metaBytes, kFrpcAlign);
    if (off > winBytes) return false;

    memset(winVa, 0, off);
    auto *rpra = reinterpret_cast<FrpcRemoteArg *>(winVa);
    auto *list = reinterpret_cast<FrpcInvokeBuf *>(rpra + nScalars);
    auto *pages = reinterpret_cast<FrpcPhyPage *>(list + nScalars);

    // 1. Buffer arguments [0 .. nBufs)
    for (uint32_t i = 0U; i < nBufs; ++i) {
        const FrpcArgSpec &a = specs[i];
        rpra[i].buf.pv = 0ULL;
        rpra[i].buf.len = a.len;
        list[i].num = a.len ? 1U : 0U;
        list[i].pgidx = i;
        pages[i].addr = 0ULL;
        pages[i].size = 0ULL;

        if (i >= nIn) {
            const uint32_t oi = i - nIn;
            layOut.outLen[oi] = a.len;
            layOut.outExternal[oi] = a.external;
        }
        if (a.len == 0U) continue;

        if (a.external) {
            const uint32_t extCb = static_cast<uint32_t>(a.extDspAddr >> 32);
            const uint32_t extBaseIova = static_cast<uint32_t>(a.extDspAddr & 0xFFFFFFFFULL);
            if (extCb != winCbReg ||
                !gaokun_cdsp_valid_iova_range(extBaseIova, a.extMappedLen) ||
                a.extOffset > a.extMappedLen ||
                a.len > a.extMappedLen - a.extOffset) {
                return false;
            }
            const uint64_t argDsp = a.extDspAddr + a.extOffset;
            const uint32_t pgStart = a.extOffset >> 12;
            const uint32_t pgEnd = (a.extOffset + a.len - 1U) >> 12;
            rpra[i].buf.pv = argDsp;
            pages[i].addr = argDsp & ~0xFFFULL;
            pages[i].size = static_cast<uint64_t>(pgEnd - pgStart + 1U) * kFrpcPageSize;
        } else {
            if (off > winBytes) return false;
            const uint32_t alignedOff = frpcAlignUp(off, kFrpcAlign);
            if (alignedOff < off || alignedOff > winBytes || a.len > winBytes - alignedOff) {
                return false;
            }
            off = alignedOff;
            rpra[i].buf.pv = winDspAddr + off;
            pages[i].addr = (winDspAddr + off) & ~0xFFFULL;
            const uint32_t pgStart = off >> 12;
            const uint32_t pgEnd = (off + a.len - 1U) >> 12;
            pages[i].size = static_cast<uint64_t>(pgEnd - pgStart + 1U) * kFrpcPageSize;
            if (i < nIn) {
                if (a.inlineIn) memcpy(winVa + off, a.inlineIn, a.len);
                else memset(winVa + off, 0, a.len);
            } else {
                memset(winVa + off, 0, a.len);
                layOut.outOff[i - nIn] = off;
            }
            off += a.len;
        }
    }

    // 2. DMA handle arguments [nBufs .. nScalars)
    for (uint32_t i = nBufs; i < nScalars; ++i) {
        const FrpcArgSpec &a = specs[i];
        list[i].num = a.len ? 1U : 0U;
        list[i].pgidx = i;
        if (a.external) {
            const uint32_t extCb = static_cast<uint32_t>(a.extDspAddr >> 32);
            const uint32_t extBaseIova = static_cast<uint32_t>(a.extDspAddr & 0xFFFFFFFFULL);
            if (extCb != winCbReg ||
                !gaokun_cdsp_valid_iova_range(extBaseIova, a.extMappedLen) ||
                a.extOffset > a.extMappedLen ||
                a.len > a.extMappedLen - a.extOffset) {
                return false;
            }
            pages[i].addr = a.extDspAddr;
            pages[i].size = a.extMappedLen;
        }
        rpra[i].dma.fd = static_cast<int32_t>(a.extHandle);
        rpra[i].dma.offset = a.extOffset;
        rpra[i].dma.len = a.len;
        rpra[i].dma.pad = 0U;
    }

    const uint32_t msgSz = frpcAlignUp(off, kFrpcPageSize);
    if (msgSz < off || msgSz > winBytes) return false;

    msgOut.client_id = isKernel ? 0 : clientId;
    msgOut.tid = tid;
    msgOut.ctx = ctx;
    msgOut.handle = handle;
    msgOut.sc = sc;
    msgOut.addr = winDspAddr;
    msgOut.size = msgSz;
    layOut.msgSize = msgSz;
    return true;
}

// Pack FASTRPC_RMID_INIT_RELEASE strictly into the disjoint top 4 KiB page
// (scratchVa + kFrpcRelOff, scratchDspAddr + kFrpcRelOff) so an in-flight
// timed-out invoke or listener buffer in [0..kFrpcRelOff) is NEVER touched!
inline bool packInitRelease(uint8_t *scratchVa, uint64_t scratchDspAddr,
                            uint32_t scratchBytes, int32_t clientId, uint64_t ctx,
                            FrpcMsg &msgOut) {
    if (!scratchVa || scratchBytes < kFrpcScratchBytes) return false;
    uint8_t cidBuf[4];
    writeLe32(cidBuf, static_cast<uint32_t>(clientId));
    FrpcArgSpec spec{};
    spec.inlineIn = cidBuf;
    spec.len = 4U;
    FrpcPackedLayout lay{};
    return packInvoke(scratchVa + kFrpcRelOff, scratchDspAddr + kFrpcRelOff, kFrpcRelBytes,
                      clientId, clientId, true, ctx, kFrpcHandleInit,
                      frpcScalars(kFrpcRmidRelease, 1U, 0U), &spec, 1U, msgOut, lay);
}

// Compute Linux-compatible User PD init_mem byte length:
//   ALIGN(max(INIT_FILELEN_MAX (2 MiB), filelen * 4), 1 MiB)
// Overflow-proof against untrusted filelen > INIT_FILELEN_MAX.
constexpr uint32_t computeUserPdInitMemBytes(uint32_t fileLen) {
    if (fileLen > kFrpcInitFileLenMax) return 0U;
    const uint32_t quadrupled = fileLen * 4U;
    const uint32_t base = quadrupled > kFrpcInitFileLenMax ? quadrupled : kFrpcInitFileLenMax;
    constexpr uint32_t kOneMiB = 1024U * 1024U;
    return (base + kOneMiB - 1U) & ~(kOneMiB - 1U);
}

// Power-of-two IOVA alignment matching Linux arm64 iommu_dma_alloc() for
// User PD init_mem (e.g. 2 MiB -> 2 MiB, 3..4 MiB -> 4 MiB, 5..8 MiB -> 8 MiB).
constexpr uint32_t computeUserPdInitMemAlign(uint32_t bytes) {
    uint32_t align = 1U << 20; // minimum 1 MiB
    constexpr uint32_t kMaxInitAlign = 16U * 1024U * 1024U;
    while (align < bytes && align < kMaxInitAlign) align <<= 1U;
    return align;
}

// Power-of-two IOVA alignment for apps_mem (ADSP_MMAP_ADD_PAGES) DMA buffers:
// starts at 16 KiB host page alignment, scaling up to 16 MiB for Hexagon TLB
// large pages while staying inside IovaAllocator::kMaxAlign.
constexpr uint32_t computeMmapAlign(uint32_t alignedBytes) {
    uint32_t align = GAOKUN_CDSP_PAGE_ALIGN; // 16 KiB
    constexpr uint32_t kMaxMmapAlign = 16U * 1024U * 1024U;
    while (align < alignedBytes && align < kMaxMmapAlign) align <<= 1U;
    return align;
}

// Concurrent 16-slot FastRPC context router + 32-slot bounded GLINK TX queue.
// Protects against stale/late GLINK responses by matching the full 64-bit ctx
// (upper 48-bit monotonic seq + bits[15:8] 1-based slotIdx + bits[7:0] pd).
struct FrpcRouter {
    static constexpr uint32_t kMaxSlots = 16U;
    static constexpr uint32_t kTxCap    = 32U;

    struct Slot {
        bool     inUse  = false;
        bool     done   = false;
        uint64_t ctx    = 0ULL;
        int32_t  retval = 0;
    };

    Slot     slots[kMaxSlots]{};
    uint64_t nextSeq      = 1ULL;
    uint32_t rxCnt        = 0U;
    uint32_t pdNotifyCnt  = 0U;
    uint32_t strayCnt     = 0U;
    uint32_t txQueued     = 0U;
    uint32_t txSent       = 0U;
    uint32_t txDropped    = 0U;
    uint64_t lastRxCtx    = 0ULL;
    int32_t  lastRxRetval = 0;
    uint32_t lastRxLen    = 0U;

    FrpcMsg  txRing[kTxCap]{};
    uint32_t txHead       = 0U;
    uint32_t txTail       = 0U;
    uint32_t txCount      = 0U;

    void reset() {
        memset(this, 0, sizeof(*this));
        nextSeq = 1ULL;
    }

    // Reserve a free concurrent context slot and mint a unique 64-bit ctx.
    // Returns 1-based slot index (1..kMaxSlots) or 0 if full.
    uint32_t allocSlot(uint32_t pd, uint64_t &ctxOut) {
        ctxOut = 0ULL;
        for (uint32_t i = 0U; i < kMaxSlots; ++i) {
            if (!slots[i].inUse) {
                uint64_t s = nextSeq++;
                if ((s & 0x0000FFFFFFFFFFFFULL) == 0ULL) {
                    s = 1ULL;
                    nextSeq = 2ULL;
                }
                const uint32_t slotId = i + 1U;
                const uint64_t ctx = ((s & 0x0000FFFFFFFFFFFFULL) << 16) |
                                     (static_cast<uint64_t>(slotId) << 8) |
                                     static_cast<uint64_t>(pd & 0xFFU);
                slots[i].inUse = true;
                slots[i].done = false;
                slots[i].ctx = ctx;
                slots[i].retval = 0;
                ctxOut = ctx;
                return slotId;
            }
        }
        return 0U;
    }

    void releaseSlot(uint32_t slotId) {
        if (slotId == 0U || slotId > kMaxSlots) return;
        Slot &s = slots[slotId - 1U];
        s.inUse = false;
        s.done = false;
        s.ctx = 0ULL;
        s.retval = 0;
    }

    bool enqueueTx(const FrpcMsg &msg) {
        if (txCount >= kTxCap) {
            ++txDropped;
            return false;
        }
        txRing[txTail] = msg;
        txTail = (txTail + 1U) % kTxCap;
        ++txCount;
        ++txQueued;
        return true;
    }

    bool peekTx(FrpcMsg &out) const {
        if (txCount == 0U) return false;
        out = txRing[txHead];
        return true;
    }

    void popTx() {
        if (txCount == 0U) return;
        txHead = (txHead + 1U) % kTxCap;
        --txCount;
        ++txSent;
    }

    // Match incoming GLINK payload against active slots.
    // Returns 1-based matched slotId (1..kMaxSlots) to wake, or 0 if ignored/stray.
    uint32_t onRx(const uint8_t *data, uint32_t len) {
        ++rxCnt;
        lastRxLen = len;
        if (!data || len < 12U) {
            ++strayCnt;
            return 0U;
        }
        const uint64_t ctx = readLe64(data);
        const int32_t retval = static_cast<int32_t>(readLe32(data + 8U));
        lastRxCtx = ctx;
        lastRxRetval = retval;
        if (ctx == kFrpcPdNotifyCtx) {
            ++pdNotifyCnt;
            return 0U;
        }
        const uint32_t slotId = static_cast<uint32_t>((ctx >> 8) & 0xFFU);
        if (slotId == 0U || slotId > kMaxSlots) {
            ++strayCnt;
            return 0U;
        }
        Slot &s = slots[slotId - 1U];
        if (!s.inUse || s.done || s.ctx != ctx) {
            ++strayCnt;
            return 0U;
        }
        s.retval = retval;
        s.done = true;
        return slotId;
    }

    // Fail all currently blocked waiters (e.g. SMP2P fatal / GLINK broken).
    void abortAll(int32_t err) {
        for (uint32_t i = 0U; i < kMaxSlots; ++i) {
            if (slots[i].inUse && !slots[i].done) {
                slots[i].retval = err;
                slots[i].done = true;
            }
        }
        txHead = txTail = txCount = 0U;
    }
};

constexpr int32_t  kFrpcListenerTidOff  = 0x10000; // Distinct DSP worker TID for listener lane

// Per-session DMA safety guard (PR #135 discipline):
// - isHealthy(): true while session may still execute active operations
//   (AllocDma, ImportIOSurface, UnmapBuf, Invoke, ListenerNext) — even while
//   attached == true! Becomes false permanently on ANY timeout or SMMU poison.
// - canReleaseDma(): true ONLY when tearing down the entire session/bank is
//   safe (unattached, or FASTRPC_RMID_INIT_RELEASE confirmed rv == 0, with
//   zero timeouts and zero SMMU poison).
struct SessionDmaGuard {
    bool attached    = false;
    bool released    = false;
    bool timedOut    = false;
    bool smmuPoison  = false;
    int32_t releaseRv = 0;

    bool isHealthy() const {
        return !timedOut && !smmuPoison;
    }

    bool canReleaseDma() const {
        if (!isHealthy()) return false;
        return !attached || (released && releaseRv == 0);
    }
};

// Diagnostic snapshot exported by `sysctl kern.gaokun_cdsp_info` and Sel 0 GetInfo.
struct CdspSnapshot {
    int32_t  pre             = -1;
    uint32_t disabled        = 0U;
    uint32_t phase           = 0U; // 0=off,1=survey,2=smp2p,3=glink,4=svc_ready
    uint32_t smp2pReady      = 0U; // up=1
    uint32_t glinkUp         = 0U; // glink=1
    uint32_t servicePublished = 0U;
    int32_t  error           = 0;
    uint32_t lastProbe       = 0U;
    uint32_t itemMask        = 0U; // bit0=94,1=432,2=478,3=479,4=480,8=part(0,5),9=global
    int32_t  slaveBits       = -1;
    uint32_t ipccIrqs        = 0U;
    uint32_t glinkVer        = 0U;
    uint32_t glinkBroken     = 0U;
    uint32_t glinkRx         = 0U;
    uint32_t glinkTx         = 0U;
    uint32_t activeSessions  = 0U;
    uint32_t totalSessions   = 0U;
    uint32_t quarantinedBanks = 0U;
    uint32_t cbReg           = 0U;
    uint32_t smmuBank        = 0U;
    uint32_t smmuSlot        = 0U;
    uint32_t sid             = 0U;
    uint32_t smmuFault       = 0U;
    uint64_t smmuFar         = 0ULL;
    uint32_t smmuFsynr0      = 0U;
    uint32_t smmuGfsr        = 0U;
    uint64_t lastRxCtx       = 0ULL;
    int32_t  lastRxRv        = 0;
    uint32_t pdUnsigned      = 0U;
    int32_t  rootPdRv        = 0;
    int32_t  rootRelRv       = 0;
    uint32_t dspArchVer      = 0U;
    uint32_t dspHvx128       = 0U;
    uint32_t dspVtcmPage     = 0U;
    uint32_t dspVtcmCount    = 0U;
    uint32_t dspUnsignedCap  = 0U;
    uint32_t dspHmxDepth     = 0U;
    uint64_t invokeCount     = 0ULL;
    uint64_t invokeErrCount  = 0ULL;
    uint64_t mappedBytes     = 0ULL;
    uint64_t iosurfaceHits   = 0ULL;
    char     crashText[128]{};
};

inline void fillCdspAbiInfo(const CdspSnapshot &s, gaokun_cdsp_info_t &out) {
    memset(&out, 0, sizeof(out));
    out.abi_version = GAOKUN_CDSP_ABI_VERSION;
    out.stage = s.phase;
    out.smp2p_ready = s.smp2pReady;
    out.glink_up = s.glinkUp;
    out.cb_reg = s.cbReg;
    out.smmu_cb_idx = s.smmuBank;
    out.sid = s.sid;
    out.pd_unsigned = s.pdUnsigned;
    out.invoke_count = s.invokeCount;
    out.invoke_err_count = s.invokeErrCount;
    out.mapped_bytes = s.mappedBytes;
    out.iosurface_hits = s.iosurfaceHits;
}

inline int formatCdspInfo(const CdspSnapshot &s, char *out, size_t cap) {
    if (!out || cap < 64U) return 0;
    if (s.phase == 0U && s.error == 0) {
        const int n = snprintf(out, cap, "GK3CDSP off pre=%d dis=%u", s.pre, s.disabled);
        return (n > 0 && static_cast<size_t>(n) < cap) ? (n + 1) : 0;
    }
    const int n = snprintf(
        out, cap,
        "GK3CDSP ph=%u up=%u glink=%u pre=%d err=%d probe=%u items=%x smp=%d irq=%u "
        "gl=v%u/b%u/r%u/t%u rx=%llx/%d svc=%u sess=%u/%u "
        "cb=%u/b%u/sl%u/sid%x/fsr%x/far%llx/syn%x/gfsr%x "
        "rpd=%d/rel%d arch=%x hvx=%u vtcm=%ux%u uns=%u hmx=%u "
        "inv=%llu/%llu map=%llu ios=%llu q=%u cr=[%s]",
        s.phase, s.smp2pReady, s.glinkUp, s.pre, s.error, s.lastProbe,
        s.itemMask, s.slaveBits, s.ipccIrqs,
        s.glinkVer, s.glinkBroken, s.glinkRx, s.glinkTx,
        static_cast<unsigned long long>(s.lastRxCtx), s.lastRxRv,
        s.servicePublished, s.activeSessions, s.totalSessions,
        s.cbReg, s.smmuBank, s.smmuSlot, s.sid,
        s.smmuFault, static_cast<unsigned long long>(s.smmuFar),
        s.smmuFsynr0, s.smmuGfsr,
        s.rootPdRv, s.rootRelRv,
        s.dspArchVer, s.dspHvx128, s.dspVtcmPage, s.dspVtcmCount,
        s.dspUnsignedCap, s.dspHmxDepth,
        static_cast<unsigned long long>(s.invokeCount),
        static_cast<unsigned long long>(s.invokeErrCount),
        static_cast<unsigned long long>(s.mappedBytes),
        static_cast<unsigned long long>(s.iosurfaceHits),
        s.quarantinedBanks, s.crashText);
    if (n <= 0 || static_cast<size_t>(n) >= cap) return 0;
    return n + 1;
}

} // namespace gaokun::cdsp
