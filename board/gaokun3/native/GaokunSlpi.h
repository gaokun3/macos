// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding SC8280XP (gaokun3) SLPI attach-only transport, FastRPC
// SENSORS_PD reverse-tunnel wire codec & state machine, and sysctl formatter.
//
// Grounded in gaokun3-linux sc8280xp.dtsi & drivers/misc/fastrpc.c:
//   - remoteproc_slpi: remote-pid = 3, crash_reason_smem = 424
//   - smp2p-slpi: SMEM <481> (inbound SLPI->APSS), <430> (outbound APSS->SLPI)
//   - glink-edge: SMEM 478 (desc), 479 (TX 0x4000), 480 (RX), IPCC_CLIENT_SLPI = 4
//   - fastrpc: SENSORS_PD = 2, compute-cb@1 SID 0x0521, sid_pos = 32
//
// Hard Safety Invariants:
//   - NEVER call PAS_INIT_IMAGE / PAS_AUTH_AND_RESET / PAS_SHUTDOWN on SLPI.
//   - Attach-only: requires gk-slpi-pre=0 from UEFI qebspil and clean SMP2P/SFR.
//   - Zero static mutable state in this header.
//   - Pure integer (zero FP; -mgeneral-regs-only safe).
//   - On any FastRPC error after INIT_ATTACH, ALWAYS send FASTRPC_RMID_INIT_RELEASE
//     to prevent the 60 s sns_watchdog SLPI crash.
#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>
#ifdef KERNEL
#include <libkern/libkern.h>
#else
#include <stdio.h>
#endif

#include "GaokunIpcc.h"
#include "GaokunSlpiQmi.h"
extern "C" {
#include "QcomGlink.h"
#include "QcomSmp2p.h"
}

namespace gaokun::slpi {

// SC8280XP SMEM / SMP2P / GLINK / ServLoc constants (sc8280xp.dtsi)
constexpr uint64_t kSmemBase          = 0x80900000ULL;
constexpr uint32_t kSmemSize          = 0x00200000U;
constexpr uint16_t kHostApps          = 0U;
constexpr uint16_t kRemotePidSlpi     = 3U;
constexpr uint16_t kItemSmp2pIn       = 481U; // SLPI -> APSS
constexpr uint16_t kItemSmp2pOut      = 430U; // APSS -> SLPI
constexpr uint16_t kItemCrashSlpi     = 424U; // qcom,smem-crash-reason
constexpr uint16_t kItemGlinkDesc     = 478U;
constexpr uint16_t kItemGlinkTx       = 479U;
constexpr uint16_t kItemGlinkRx       = 480U;
constexpr uint32_t kGlinkFifoSize     = 0x4000U;

constexpr uint32_t kIpcrtrIntentSize  = 4096U;
constexpr uint32_t kIpcrtrIntentCount = 16U;
constexpr uint32_t kFrpcIntentSize    = 256U;
constexpr uint32_t kFrpcIntentCount   = 8U;

constexpr uint32_t kSmp2pFatal        = 1U << 0;
constexpr uint32_t kSmp2pReady        = 1U << 1;
constexpr uint32_t kSmp2pHandover     = 1U << 2;
constexpr uint32_t kSmp2pStopped      = kSmp2pFatal | (1U << 3) | (1U << 7);
constexpr int32_t  kUnknownSlave      = -1;

// QRTR v1 / Service Locator / QMI SSC constants (Linux net/qrtr/af_qrtr.c)
constexpr uint32_t kQrtrHeaderBytes     = 32U;
constexpr uint32_t kQrtrCtrlBytes       = 20U;
constexpr uint32_t kQrtrMaxPacket       = 512U;
constexpr uint32_t kQrtrPortCtrl        = 0xFFFFFFFEU;
constexpr uint32_t kQrtrNodeBroadcast   = 0xFFFFFFFFU;
constexpr uint32_t kQrtrMaxLocal        = 4U;
constexpr uint32_t kQrtrMaxRemote       = 32U;

constexpr uint32_t kQrtrTypeData        = 1U;
constexpr uint32_t kQrtrTypeHello       = 2U;
constexpr uint32_t kQrtrTypeBye         = 3U;
constexpr uint32_t kQrtrTypeNewServer   = 4U;
constexpr uint32_t kQrtrTypeDelServer   = 5U;
constexpr uint32_t kQrtrTypeResumeTx    = 7U;

constexpr uint32_t kQrtrLocalNode       = 1U;
constexpr uint32_t kQrtrPortServLoc     = 1U;
constexpr uint32_t kQrtrPortSscCtrl     = 2U;
constexpr uint32_t kQrtrPortSscAls      = 3U;
constexpr uint32_t kServLocService      = 0x40U;
constexpr uint32_t kServLocInstance     = 0x101U; // version 0x101, instance 0
constexpr uint16_t kServLocGetDomains   = 0x0021U;
constexpr uint32_t kSlpiPdInstance      = 90U;

// FastRPC SENSORS_PD constants (gaokun3-linux drivers/misc/fastrpc.c)
constexpr uint32_t kFrpcPdSensors     = 2U;
constexpr int32_t  kFrpcClientId      = 100;
constexpr uint32_t kFrpcHandleRemCtl  = 0U;
constexpr uint32_t kFrpcHandleInit    = 1U;
constexpr uint32_t kFrpcHandleListen  = 3U;
constexpr uint32_t kFrpcRmidAttach    = 0U;
constexpr uint32_t kFrpcRmidRelease   = 1U;
constexpr uint32_t kFrpcMidInit2      = 3U;
constexpr uint32_t kFrpcMidNext2      = 4U;
constexpr uint64_t kFrpcPdNotifyCtx   = 0xABCDABCDULL;

constexpr uint32_t kFrpcAlign           = 128U;
constexpr uint32_t kFrpcPageSize        = 4096U;
constexpr uint32_t kFrpcDmaBytes        = 65536U;
constexpr uint32_t kFrpcReleaseDmaBytes = kFrpcPageSize;
constexpr uint32_t kFrpcInvokeDmaBytes  = kFrpcDmaBytes - kFrpcReleaseDmaBytes; // 61,440 B (pages 0..14)
constexpr uint32_t kFrpcOutBufCap       = 49152U;
constexpr uint32_t kFrpcInBufCap        = 4096U;
constexpr uint32_t kFrpcMaxArgs         = 16U;

// Worst-case Next2 invoke (4 scalars: meta<=640, in0=16, in1=49152, out0=16, out1=4096 -> 57,344 B)
// strictly fits inside the lower 60 KiB invoke window, leaving the top 4 KiB page exclusively
// for FASTRPC_RMID_INIT_RELEASE so timeout aborts never overwrite in-flight invoke pages.
static_assert(kFrpcInvokeDmaBytes >= 57344U, "Next2 worst-case invoke must fit below reserved release page");
static_assert(kFrpcReleaseDmaBytes == kFrpcPageSize && (kFrpcInvokeDmaBytes % kFrpcPageSize) == 0U,
              "reserved release DMA page must be 4 KiB aligned");

// Localctl / reverse-RPC handles and standard AEE error codes
constexpr uint32_t kRevHandleLocalCtl = 0U;
constexpr uint32_t kRevHandleAppsStd  = 1U;
constexpr uint32_t kRevHandleAdspMsgd = 3U;
constexpr uint32_t kAeeSuccess        = 0U;
constexpr uint32_t kAeeEFailed        = 1U;
constexpr uint32_t kAeeEBadParm       = 14U;
constexpr uint32_t kAeeEUnsupported   = 20U;
constexpr uint32_t kAeeENoSuch        = 0xFFFFFFFBU; // -5 (matches GaokunSlpi)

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

inline void writeLe64(uint8_t *p, uint64_t v) {
    writeLe32(p, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
    writeLe32(p + 4, static_cast<uint32_t>(v >> 32));
}

constexpr uint32_t frpcAlignUp(uint32_t v, uint32_t a) {
    return (v + a - 1U) & ~(a - 1U);
}

constexpr uint32_t frpcScalars(uint32_t method, uint32_t inBufs, uint32_t outBufs) {
    return ((method & 0x1FU) << 24) | ((inBufs & 0xFFU) << 16) | ((outBufs & 0xFFU) << 8);
}

constexpr uint32_t scMethod(uint32_t sc) { return (sc >> 24) & 0x1FU; }
constexpr uint32_t scInBufs(uint32_t sc) { return (sc >> 16) & 0xFFU; }
constexpr uint32_t scOutBufs(uint32_t sc) { return (sc >> 8) & 0xFFU; }
constexpr uint32_t scInHandles(uint32_t sc) { return (sc >> 4) & 0xFU; }
constexpr uint32_t scOutHandles(uint32_t sc) { return sc & 0xFU; }

// Attach-only safety gate: refuse unless UEFI qebspil reported gk-slpi-pre=0,
// crash reason is empty or cold-boot SFR Init diagnostic, and SMP2P has no stop bits.
inline bool mayAttach(int pre, int32_t slave, const char *crashText) {
    if (pre != 0) return false;
    if (crashText && crashText[0] &&
        strcmp(crashText, "SFR Init: wdog or kernel error suspected.") != 0) {
        return false;
    }
    return slave == kUnknownSlave ? true : ((static_cast<uint32_t>(slave) & kSmp2pStopped) == 0U);
}

// Bounded atomic snapshot of inbound SMP2P item (481) before passing to QcomSmp2p.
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
        check = qcom_smp2p_check_in(words, kHostApps, kRemotePidSlpi);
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

// Bounded FIFO TX queue shielding QcomQrtr from transient QcomGlinkAgain
// intent backpressure so HELLO, NEW_SERVER(ServLoc), RESUME_TX, ServLoc
// replies, and QMI 0x190 requests are never silently dropped or reordered.
struct QrtrTxQueue {
    static constexpr uint32_t kSlots = 16U;
    static constexpr uint32_t kMaxPacket = 512U;

    uint8_t  buf[kSlots][kMaxPacket]{};
    uint16_t len[kSlots]{};
    uint32_t head = 0U;
    uint32_t tail = 0U;
    uint32_t count = 0U;
    uint32_t queued = 0U;
    uint32_t flushed = 0U;
    uint32_t dropped = 0U;

    void clear() {
        head = tail = count = 0U;
    }

    template <class SendFn>
    int sendOrQueue(const uint8_t *pkt, uint32_t n, SendFn &&sendFn) {
        if (!pkt || n == 0U || n > kMaxPacket) {
            ++dropped;
            return -1;
        }
        if (count == 0U) {
            const int rc = sendFn(pkt, n);
            if (rc == QcomGlinkOk) return 0;
            if (rc != QcomGlinkAgain) {
                ++dropped;
                return -1;
            }
        }
        if (count >= kSlots) {
            ++dropped;
            return -1;
        }
        memcpy(buf[tail], pkt, n);
        len[tail] = static_cast<uint16_t>(n);
        tail = (tail + 1U) % kSlots;
        ++count;
        ++queued;
        return 0;
    }

    template <class SendFn>
    uint32_t flush(SendFn &&sendFn) {
        uint32_t sent = 0U;
        while (count > 0U) {
            const int rc = sendFn(buf[head], len[head]);
            if (rc == QcomGlinkOk) {
                head = (head + 1U) % kSlots;
                --count;
                ++flushed;
                ++sent;
            } else if (rc == QcomGlinkAgain) {
                break;
            } else {
                dropped += count;
                clear();
                break;
            }
        }
        return sent;
    }
};

// Self-contained QRTR v1 router matching Linux net/qrtr/af_qrtr.c:
//   - Distinguishes announced services (`addService`, emitted via NEW_SERVER)
//     from unannounced client ports (`addClient`, NEVER emits NEW_SERVER(0,0)).
//   - Sends QRTR_TYPE_RESUME_TX per af_qrtr.c:1111-1138:
//       from=(localNode, dstPort) -> to=(srcNode, srcPort),
//       payload={kQrtrTypeResumeTx, localNode, dstPort, 0, 0}
//     so SLPI ipc_router_core matches the destination flow key and never stalls
//     streaming QMI 0x190 indications.
//   - Supports clean `resetLink()` on GLINK IPCRTR down/re-up flaps.
struct QrtrRouter {
    using SendFn = int (*)(void *ctx, const uint8_t *pkt, uint32_t len);
    using RecvFn = void (*)(void *ctx, QrtrRouter *q, uint32_t port,
                            uint32_t node, uint32_t fromPort,
                            const uint8_t *data, uint32_t len);

    struct LocalEndpoint {
        uint32_t service = 0U;
        uint32_t instance = 0U;
        uint32_t port = 0U;
        bool     announce = false;
        RecvFn   receive = nullptr;
        void    *context = nullptr;
    };

    struct RemoteService {
        uint32_t service = 0U;
        uint32_t instance = 0U;
        uint32_t node = 0U;
        uint32_t port = 0U;
    };

    uint32_t localNode = kQrtrLocalNode;
    uint32_t remoteNode = kQrtrNodeBroadcast;
    bool     helloSent = false;
    bool     helloReceived = false;
    SendFn   send = nullptr;
    void    *sendCtx = nullptr;
    LocalEndpoint local[kQrtrMaxLocal]{};
    uint32_t localCount = 0U;
    RemoteService remote[kQrtrMaxRemote]{};
    uint32_t remoteCount = 0U;
    uint32_t rxPackets = 0U;
    uint32_t rxData = 0U;
    uint32_t rxBad = 0U;
    uint32_t rxUnrouted = 0U;
    uint32_t txPackets = 0U;
    uint32_t txRefused = 0U;
    uint32_t resumesSent = 0U;
    uint8_t  txScratch[kQrtrMaxPacket]{};

    void init(uint32_t node, SendFn sendFn, void *ctx) {
        memset(this, 0, sizeof(*this));
        localNode = node;
        remoteNode = kQrtrNodeBroadcast;
        send = sendFn;
        sendCtx = ctx;
    }

    // Reset per-link handshake & remote directory while keeping local endpoints.
    void resetLink() {
        remoteNode = kQrtrNodeBroadcast;
        helloSent = false;
        helloReceived = false;
        remoteCount = 0U;
    }

    int emit(uint32_t type, uint32_t fromPort, uint32_t dstNode, uint32_t dstPort,
             const uint8_t *data, uint32_t len) {
        if (!send) return -1;
        const uint32_t padded = (len + 3U) & ~3U;
        if (kQrtrHeaderBytes + padded > sizeof(txScratch)) return -1;
        writeLe32(txScratch + 0U, 1U); // QRTR_PROTO_VER_1
        writeLe32(txScratch + 4U, type);
        writeLe32(txScratch + 8U, localNode);
        writeLe32(txScratch + 12U, fromPort);
        writeLe32(txScratch + 16U, 0U); // confirm_rx = 0
        writeLe32(txScratch + 20U, len);
        writeLe32(txScratch + 24U, dstNode);
        writeLe32(txScratch + 28U, dstPort);
        if (len > 0U && data) memcpy(txScratch + kQrtrHeaderBytes, data, len);
        if (padded > len) memset(txScratch + kQrtrHeaderBytes + len, 0, padded - len);
        if (send(sendCtx, txScratch, kQrtrHeaderBytes + padded) != 0) {
            ++txRefused;
            return -1;
        }
        ++txPackets;
        return 0;
    }

    int emitCtrl(uint32_t cmd, uint32_t fromPort, uint32_t dstNode, uint32_t dstPort,
                 const uint32_t words[4]) {
        uint8_t pkt[kQrtrCtrlBytes]{};
        writeLe32(pkt + 0U, cmd);
        for (unsigned i = 0U; words && i < 4U; ++i) {
            writeLe32(pkt + 4U + 4U * i, words[i]);
        }
        return emit(cmd, fromPort, dstNode, dstPort, pkt, sizeof(pkt));
    }

    void announceService(uint32_t idx) {
        if (idx >= localCount || !local[idx].announce || local[idx].service == 0U) return;
        const uint32_t words[4] = {
            local[idx].service, local[idx].instance, localNode, local[idx].port,
        };
        (void)emitCtrl(kQrtrTypeNewServer, kQrtrPortCtrl, remoteNode, kQrtrPortCtrl, words);
    }

    int addEndpoint(uint32_t service, uint32_t instance, uint32_t port,
                    bool announce, RecvFn rx, void *ctx) {
        if (localCount >= kQrtrMaxLocal || port == kQrtrPortCtrl || !rx) return -1;
        if (announce && service == 0U) return -1;
        for (uint32_t i = 0U; i < localCount; ++i) {
            if (local[i].port == port) return -1;
        }
        const uint32_t idx = localCount++;
        local[idx] = {service, instance, port, announce, rx, ctx};
        if (helloReceived && announce) announceService(idx);
        return 0;
    }

    int addService(uint32_t service, uint32_t instance, uint32_t port, RecvFn rx, void *ctx) {
        return addEndpoint(service, instance, port, true, rx, ctx);
    }

    int addClient(uint32_t port, RecvFn rx, void *ctx) {
        return addEndpoint(0U, 0U, port, false, rx, ctx);
    }

    void start() {
        if (emitCtrl(kQrtrTypeHello, kQrtrPortCtrl, remoteNode, kQrtrPortCtrl, nullptr) == 0) {
            helloSent = true;
        }
    }

    int sendData(uint32_t fromPort, uint32_t dstNode, uint32_t dstPort,
                 const uint8_t *data, uint32_t len) {
        return emit(kQrtrTypeData, fromPort, dstNode, dstPort, data, len);
    }

    int findRemote(uint32_t service) const {
        for (uint32_t i = 0U; i < remoteCount; ++i) {
            if (remote[i].service == service) return static_cast<int>(i);
        }
        return -1;
    }

    void updateRemoteServer(const uint8_t *w, bool add) {
        const uint32_t service = readLe32(w + 0U);
        const uint32_t instance = readLe32(w + 4U);
        const uint32_t node = readLe32(w + 8U);
        const uint32_t port = readLe32(w + 12U);
        if (!service && !instance && !node && !port) return;
        for (uint32_t i = 0U; i < remoteCount; ++i) {
            if (remote[i].node != node || remote[i].port != port) continue;
            if (add) {
                remote[i].service = service;
                remote[i].instance = instance;
                return;
            }
            remote[i] = remote[--remoteCount];
            return;
        }
        if (!add || remoteCount >= kQrtrMaxRemote) return;
        remote[remoteCount++] = {service, instance, node, port};
    }

    int receive(const uint8_t *packet, uint32_t len) {
        if (!packet || len < kQrtrHeaderBytes || readLe32(packet + 0U) != 1U) {
            ++rxBad;
            return -1;
        }
        const uint32_t type = readLe32(packet + 4U);
        const uint32_t srcNode = readLe32(packet + 8U);
        const uint32_t srcPort = readLe32(packet + 12U);
        const uint32_t confirm = readLe32(packet + 16U);
        const uint32_t size = readLe32(packet + 20U);
        const uint32_t dstPort = readLe32(packet + 28U);
        if (size > len - kQrtrHeaderBytes) {
            ++rxBad;
            return -1;
        }
        const uint8_t *data = packet + kQrtrHeaderBytes;
        ++rxPackets;

        if (type == kQrtrTypeData) {
            ++rxData;
            uint32_t i = 0U;
            while (i < localCount && local[i].port != dstPort) ++i;
            if (i < localCount) {
                local[i].receive(local[i].context, this, dstPort, srcNode, srcPort, data, size);
            } else {
                ++rxUnrouted;
            }
            if (confirm != 0U) {
                // Exact Linux net/qrtr/af_qrtr.c:1111-1138:
                //   from=(localNode, dstPort) -> to=(srcNode, srcPort),
                //   client={localNode, dstPort}
                const uint32_t words[4] = {localNode, dstPort, 0U, 0U};
                if (emitCtrl(kQrtrTypeResumeTx, dstPort, srcNode, srcPort, words) == 0) {
                    ++resumesSent;
                }
            }
            return 0;
        }

        if (size < 4U) {
            ++rxBad;
            return -1;
        }
        switch (type) {
        case kQrtrTypeHello:
            remoteNode = srcNode;
            if (!helloSent) start();
            helloReceived = true;
            for (uint32_t i = 0U; i < localCount; ++i) {
                if (local[i].announce) announceService(i);
            }
            break;
        case kQrtrTypeNewServer:
        case kQrtrTypeDelServer:
            if (size >= kQrtrCtrlBytes) {
                updateRemoteServer(data + 4U, type == kQrtrTypeNewServer);
            }
            break;
        case kQrtrTypeBye:
            remoteCount = 0U;
            helloReceived = false;
            break;
        default:
            break;
        }
        return 0;
    }
};

struct PdDomain {
    const char *domain;
    uint32_t instance;
    const char *const *services;
};

// Pure freestanding QMI Service Locator (service 0x40, msg 0x21) responder.
inline uint32_t answerServLoc(const PdDomain *domains, unsigned count,
                              const uint8_t *req, uint32_t reqLen,
                              uint8_t *out, uint32_t cap) {
    slpi_qmi::QmiView m{};
    if (!slpi_qmi::parseQmiHeader(req, reqLen, m) ||
        m.type != slpi_qmi::kQmiTypeReq || m.msgId != kServLocGetDomains) {
        return 0U;
    }
    uint32_t nameSize = 0U, offsetSize = 0U;
    const uint8_t *name = slpi_qmi::findQmiTlv(m, 0x01U, nameSize);
    const uint8_t *skip = slpi_qmi::findQmiTlv(m, 0x10U, offsetSize);
    if (!name || nameSize > 64U || (skip && offsetSize != 4U)) return 0U;
    while (nameSize > 0U && name[nameSize - 1U] == 0U) --nameSize;
    const uint32_t first = skip ? readLe32(skip) : 0U;
    if (!out || cap < slpi_qmi::kQmiHeaderBytes + 7U + 5U + 5U + 4U) return 0U;

    auto sameStr = [](const char *a, const uint8_t *b, uint32_t n) -> bool {
        uint32_t i = 0U;
        for (; i < n && a[i]; ++i) {
            if (static_cast<uint8_t>(a[i]) != b[i]) return false;
        }
        return i == n && a[i] == '\0';
    };
    auto provides = [&](const PdDomain &d) -> bool {
        if (sameStr("tms/servreg", name, nameSize)) return true;
        for (unsigned i = 0U; d.services && d.services[i]; ++i) {
            if (sameStr(d.services[i], name, nameSize)) return true;
        }
        return false;
    };

    uint8_t *p = out + slpi_qmi::kQmiHeaderBytes;
    p[0] = 0x02U; slpi_qmi::wr16(p + 1U, 4U); writeLe32(p + 3U, 0U); p += 7U;
    uint32_t total = 0U, listed = 0U;
    uint8_t *list = p + 5U + 5U;
    uint8_t *entry = list + 4U;
    for (unsigned i = 0U; i < count; ++i) {
        if (!provides(domains[i])) continue;
        const uint32_t idx = total++;
        if (idx < first || listed >= 32U) continue;
        uint32_t n = 0U;
        while (domains[i].domain[n] && n < 64U) ++n;
        if (static_cast<uint32_t>(entry - out) + 1U + n + 9U > cap) return 0U;
        entry[0] = static_cast<uint8_t>(n);
        memcpy(entry + 1U, domains[i].domain, n);
        entry += 1U + n;
        writeLe32(entry + 0U, domains[i].instance);
        entry[4] = 0U;
        writeLe32(entry + 5U, 0U);
        entry += 9U;
        ++listed;
    }
    p[0] = 0x10U; slpi_qmi::wr16(p + 1U, 2U); slpi_qmi::wr16(p + 3U, static_cast<uint16_t>(total)); p += 5U;
    p[0] = 0x11U; slpi_qmi::wr16(p + 1U, 2U); slpi_qmi::wr16(p + 3U, 1U); p += 5U;
    if (listed > 0U) {
        p[0] = 0x12U;
        slpi_qmi::wr16(p + 1U, static_cast<uint16_t>(entry - p - 3U));
        p[3] = static_cast<uint8_t>(listed);
        p = entry;
    }
    out[0] = slpi_qmi::kQmiTypeResp;
    slpi_qmi::wr16(out + 1U, m.txn);
    slpi_qmi::wr16(out + 3U, m.msgId);
    slpi_qmi::wr16(out + 5U, static_cast<uint16_t>(p - out - slpi_qmi::kQmiHeaderBytes));
    return static_cast<uint32_t>(p - out);
}

// FastRPC wire descriptors (verified against gaokun3-linux drivers/misc/fastrpc.c)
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
struct FrpcInvokeBuf {
    uint32_t num;
    uint32_t pgidx;
};
struct FrpcPhyPage {
    uint64_t addr;
    uint64_t size;
};
static_assert(sizeof(FrpcRemoteBuf) == 16U &&
              sizeof(FrpcInvokeBuf) == 8U &&
              sizeof(FrpcPhyPage) == 16U, "FastRPC metadata ABI");

struct FrpcInBuf {
    const uint8_t *ptr;
    uint32_t len;
};

struct ListenerArg {
    uint8_t *ptr;
    uint32_t len;
};

// Decode listener_buf.h inbufs + reserve aligned zeroed outbufs inside `outEnc`.
// Both `inEnc` and `outEnc` use [u32 len][pad-to-8][payload] for each buffer,
// and `inEnc` appends [u32 outLen_j] for each output buffer after the inputs.
inline bool decodeListenerFrame(const uint8_t *inEnc, uint32_t inEncLen,
                                uint32_t sc,
                                ListenerArg (&args)[kFrpcMaxArgs],
                                uint8_t *outEnc, uint32_t outCap,
                                uint32_t &outEncLen) {
    outEncLen = 0U;
    if (scInHandles(sc) != 0U || scOutHandles(sc) != 0U) return false;
    const uint32_t nIn = scInBufs(sc);
    const uint32_t nOut = scOutBufs(sc);
    if (nIn + nOut > kFrpcMaxArgs) return false;
    for (uint32_t i = 0U; i < kFrpcMaxArgs; ++i) args[i] = {nullptr, 0U};

    uint32_t pos = 0U;
    for (uint32_t i = 0U; i < nIn; ++i) {
        if (pos + 4U > inEncLen) return false;
        const uint32_t sz = readLe32(inEnc + pos);
        pos += 4U;
        args[i].len = sz;
        if (sz > 0U) {
            pos = (pos + 7U) & ~7U;
            if (pos > inEncLen || sz > inEncLen - pos) return false;
            args[i].ptr = const_cast<uint8_t *>(inEnc + pos);
            pos += sz;
        }
    }
    for (uint32_t j = 0U; j < nOut; ++j) {
        if (pos + 4U > inEncLen) return false;
        args[nIn + j].len = readLe32(inEnc + pos);
        pos += 4U;
    }

    uint32_t opos = 0U;
    for (uint32_t j = 0U; j < nOut; ++j) {
        const uint32_t sz = args[nIn + j].len;
        if (opos + 4U > outCap) return false;
        writeLe32(outEnc + opos, sz);
        opos += 4U;
        if (sz > 0U) {
            opos = (opos + 7U) & ~7U;
            if (opos > outCap || sz > outCap - opos) return false;
            args[nIn + j].ptr = outEnc + opos;
            memset(outEnc + opos, 0, sz);
            opos += sz;
        }
    }
    outEncLen = opos;
    return true;
}

inline bool isCstrArg(const ListenerArg &a) {
    return a.ptr != nullptr && a.len > 0U && a.ptr[a.len - 1U] == 0U;
}

// Handle 0 (localctl) dispatcher: opens only read-only apps_std (1) and no-op adspmsgd_apps (3).
inline uint32_t dispatchLocalCtl(uint32_t sc, ListenerArg (&args)[kFrpcMaxArgs]) {
    const uint32_t method = scMethod(sc);
    const uint32_t nIn = scInBufs(sc);
    const uint32_t nOut = scOutBufs(sc);
    if (method == 0U) { // remotectl_open(name, &hdl, errStr, &dlErr)
        if (nIn < 2U || nOut < 1U || !isCstrArg(args[1]) || !args[nIn].ptr || args[nIn].len < 8U) {
            return kAeeEBadParm;
        }
        const char *name = reinterpret_cast<const char *>(args[1].ptr);
        uint32_t hdl = 0U, dlerr = 0U;
        if (strcmp(name, "apps_std") == 0) {
            hdl = kRevHandleAppsStd;
        } else if (strcmp(name, "adspmsgd_apps") == 0) {
            hdl = kRevHandleAdspMsgd;
        } else {
            dlerr = kAeeENoSuch;
        }
        writeLe32(args[nIn].ptr + 0, hdl);
        writeLe32(args[nIn].ptr + 4, dlerr);
        if (nOut >= 2U && args[nIn + 1U].ptr && args[nIn + 1U].len > 0U) {
            args[nIn + 1U].ptr[0] = 0U;
        }
        return hdl ? kAeeSuccess : kAeeENoSuch;
    }
    if (method == 1U) { // remotectl_close
        if (nOut >= 1U && args[nIn].ptr && args[nIn].len >= 4U) {
            writeLe32(args[nIn].ptr, 0U);
        }
        return kAeeSuccess;
    }
    return kAeeEUnsupported;
}

enum class FrpcStage : int32_t {
    WaitCh      = 0,
    AttachSent  = 1,
    OpenDefSent = 2,
    RegDefSent  = 3,
    Init2Sent   = 4,
    Next2Sent   = 5,
    Releasing   = 6,
    Released    = 7,
    Failed      = -1,
};

// Pure host-testable FastRPC SENSORS_PD session state machine.
// Guarantees FASTRPC_RMID_INIT_RELEASE on any error/timeout after INIT_ATTACH.
struct FrpcSession {
    FrpcStage stage = FrpcStage::WaitCh;
    bool attached = false;
    bool timedOut = false;
    bool pendingTx = false;
    bool rspReady = false;
    int32_t rspRetval = 0;
    int32_t lastErr = 0;
    int32_t releaseRv = 0;
    uint32_t releaseSent = 0U;
    uint32_t txCnt = 0U;
    uint32_t rxCnt = 0U;
    uint32_t strayCnt = 0U;
    uint32_t pdNotifyCnt = 0U;
    uint32_t revCalls = 0U;
    uint32_t seq = 1U;
    uint32_t defHdl = 0U;

    FrpcMsg pendingMsg{};
    uint64_t curCtx = 0ULL;
    uint32_t curMsgSize = 0U;
    uint32_t curOutOff[4]{};
    uint32_t curOutLen[4]{};

    // Safe to tear down CB104 and free backing pages ONLY when no prior request
    // timed out AND either SLPI confirmed FASTRPC_RMID_INIT_RELEASE (rv == 0 ->
    // Released) or INIT_ATTACH failed synchronously before attach (!attached).
    bool canReleaseDma() const {
        return !timedOut &&
               (stage == FrpcStage::Released ||
                (stage == FrpcStage::Failed && !attached));
    }

    static constexpr size_t invokeWindowBytes(size_t dmaBytes) {
        return (dmaBytes >= 2U * kFrpcPageSize) ? (dmaBytes - kFrpcReleaseDmaBytes) : 0U;
    }

    void markTimeout(int32_t err) {
        if (!lastErr) lastErr = err;
        timedOut = true;
        pendingTx = false;
        rspReady = false;
        stage = FrpcStage::Failed;
    }

    // Pack an invoke into caller-provided 64 KiB DMA buffer (`dmaVa`, `dmaAddr`).
    // Never leaks host kernel VA into rpra[].pv (uses `dmaAddr + off`).
    bool prepareInvoke(uint8_t *dmaVa, uint64_t dmaAddr, size_t dmaBytes,
                       bool isKernel, uint32_t handle, uint32_t method,
                       const FrpcInBuf *inArgs, uint32_t nIn,
                       const uint32_t *outLens, uint32_t nOut,
                       FrpcMsg &outMsg) {
        if (!dmaVa || !dmaAddr || dmaBytes < kFrpcPageSize || (dmaAddr & 0xFFFULL)) return false;
        if (nIn + nOut > 4U) return false;
        const uint32_t nScalars = nIn + nOut;
        const uint32_t metaLen = (sizeof(FrpcRemoteBuf) + sizeof(FrpcInvokeBuf) + sizeof(FrpcPhyPage)) * nScalars +
                                 16U * 8U + 64U * 4U + 4U;
        uint32_t off = frpcAlignUp(metaLen, kFrpcAlign);
        if (off > dmaBytes) return false;

        memset(dmaVa, 0, off);
        auto *rpra = reinterpret_cast<FrpcRemoteBuf *>(dmaVa);
        auto *list = reinterpret_cast<FrpcInvokeBuf *>(rpra + nScalars);
        auto *pages = reinterpret_cast<FrpcPhyPage *>(list + nScalars);

        for (uint32_t i = 0U; i < nScalars; ++i) {
            const uint32_t len = (i < nIn) ? inArgs[i].len : outLens[i - nIn];
            rpra[i].pv = 0ULL;
            rpra[i].len = len;
            list[i].num = len ? 1U : 0U;
            list[i].pgidx = i;
            pages[i].addr = 0ULL;
            pages[i].size = 0ULL;
            if (i >= nIn) {
                curOutOff[i - nIn] = 0U;
                curOutLen[i - nIn] = len;
            }
            if (!len) continue;
            off = frpcAlignUp(off, kFrpcAlign);
            if (off > dmaBytes || len > dmaBytes - off) return false;
            // Use DSP IOVA+offset instead of host kernel VA (exact page offset, zero KASLR leak).
            rpra[i].pv = dmaAddr + off;
            pages[i].addr = (dmaAddr + off) & ~0xFFFULL;
            const uint32_t pgStart = off >> 12;
            const uint32_t pgEnd = (off + len - 1U) >> 12;
            pages[i].size = static_cast<uint64_t>(pgEnd - pgStart + 1U) * kFrpcPageSize;
            if (i < nIn) {
                if (inArgs[i].ptr) memcpy(dmaVa + off, inArgs[i].ptr, len);
                else memset(dmaVa + off, 0, len);
            } else {
                memset(dmaVa + off, 0, len);
                curOutOff[i - nIn] = off;
            }
            off += len;
        }

        const uint32_t msgSz = frpcAlignUp(off, kFrpcPageSize);
        if (msgSz > dmaBytes) return false;

        const uint32_t s = seq++;
        if (!seq) seq = 1U;
        const uint64_t ctx = (static_cast<uint64_t>(s) << 16) | (1ULL << 8) | kFrpcPdSensors;
        outMsg = {};
        outMsg.client_id = isKernel ? 0 : kFrpcClientId;
        outMsg.tid = kFrpcClientId;
        outMsg.ctx = ctx;
        outMsg.handle = handle;
        outMsg.sc = frpcScalars(method, nIn, nOut);
        outMsg.addr = dmaAddr;
        outMsg.size = msgSz;

        curCtx = ctx;
        curMsgSize = msgSz;
        rspReady = false;
        rspRetval = 0;
        return true;
    }

    template <class SendFn>
    bool submitInvoke(uint8_t *dmaVa, uint64_t dmaAddr, size_t dmaBytes,
                      bool isKernel, uint32_t handle, uint32_t method,
                      const FrpcInBuf *inArgs, uint32_t nIn,
                      const uint32_t *outLens, uint32_t nOut,
                      SendFn &&sendFn) {
        FrpcMsg msg{};
        if (!prepareInvoke(dmaVa, dmaAddr, dmaBytes, isKernel, handle, method,
                           inArgs, nIn, outLens, nOut, msg)) {
            return false;
        }
        const int rc = sendFn(&msg, static_cast<uint32_t>(sizeof(msg)));
        if (rc == 0) {
            ++txCnt;
            pendingTx = false;
            return true;
        }
        if (rc == QcomGlinkAgain) {
            pendingMsg = msg;
            pendingTx = true;
            return true;
        }
        return false;
    }

    template <class SendFn>
    bool flushPending(SendFn &&sendFn) {
        if (!pendingTx) return true;
        const int rc = sendFn(&pendingMsg, static_cast<uint32_t>(sizeof(pendingMsg)));
        if (rc == 0) {
            ++txCnt;
            pendingTx = false;
            return true;
        }
        return rc == QcomGlinkAgain;
    }

    void onRx(const uint8_t *data, uint32_t len) {
        ++rxCnt;
        if (!data || len < 12U) return;
        const uint64_t ctx = readLe64(data);
        const int32_t retval = static_cast<int32_t>(readLe32(data + 8U));
        if (ctx == kFrpcPdNotifyCtx) {
            ++pdNotifyCnt;
            return;
        }
        if (ctx != curCtx) {
            ++strayCnt;
            return;
        }
        rspRetval = retval;
        rspReady = true;
    }

    // Begin clean FASTRPC_RMID_INIT_RELEASE whenever attached == true and an error
    // or timeout happens before/during next2 (prevents 60 s sns_watchdog crash).
    // Uses the disjoint reserved top 4 KiB DMA page (dmaAddr + dmaBytes - 4096) so
    // an in-flight timed-out invoke's DMA pages [0..dmaBytes-4096) are never touched.
    template <class SendFn>
    void abortWithRelease(int32_t err, uint8_t *dmaVa, uint64_t dmaAddr, size_t dmaBytes,
                          SendFn &&sendFn, bool fromTimeout = false) {
        if (fromTimeout) timedOut = true;
        if (stage == FrpcStage::Releasing || stage == FrpcStage::Released) return;
        if (!lastErr) lastErr = err;
        pendingTx = false;
        rspReady = false;
        if (!attached) {
            stage = FrpcStage::Failed;
            return;
        }
        if (!dmaVa || !dmaAddr || dmaBytes < 2U * kFrpcPageSize) {
            timedOut = true;
            stage = FrpcStage::Failed;
            return;
        }
        const size_t relOff = dmaBytes - kFrpcReleaseDmaBytes;
        uint8_t cidBuf[4];
        writeLe32(cidBuf, static_cast<uint32_t>(kFrpcClientId));
        const FrpcInBuf inArgs[1] = {{cidBuf, 4U}};
        if (submitInvoke(dmaVa + relOff, dmaAddr + relOff, kFrpcReleaseDmaBytes,
                         true, kFrpcHandleInit, kFrpcRmidRelease,
                         inArgs, 1U, nullptr, 0U, sendFn)) {
            ++releaseSent;
            stage = FrpcStage::Releasing;
        } else {
            timedOut = true;
            stage = FrpcStage::Failed;
        }
    }

    template <class SendFn>
    bool startAttach(uint8_t *dmaVa, uint64_t dmaAddr, size_t dmaBytes, SendFn &&sendFn) {
        if (stage != FrpcStage::WaitCh) return false;
        const size_t invBytes = invokeWindowBytes(dmaBytes);
        uint8_t cidBuf[4];
        writeLe32(cidBuf, static_cast<uint32_t>(kFrpcClientId));
        const FrpcInBuf inArgs[1] = {{cidBuf, 4U}};
        if (!submitInvoke(dmaVa, dmaAddr, invBytes, true, kFrpcHandleInit, kFrpcRmidAttach,
                          inArgs, 1U, nullptr, 0U, sendFn)) {
            lastErr = -5;
            stage = FrpcStage::Failed;
            return false;
        }
        stage = FrpcStage::AttachSent;
        return true;
    }

    template <class SendFn>
    bool sendNext2(uint8_t *dmaVa, uint64_t dmaAddr, size_t dmaBytes,
                   uint32_t rctx, uint32_t res, const uint8_t *outEnc, uint32_t outEncLen,
                   SendFn &&sendFn) {
        const size_t invBytes = invokeWindowBytes(dmaBytes);
        uint8_t primIn[16];
        writeLe32(primIn + 0, rctx);
        writeLe32(primIn + 4, res);
        writeLe32(primIn + 8, outEncLen);
        writeLe32(primIn + 12, kFrpcInBufCap);
        const FrpcInBuf inArgs[2] = {{primIn, 16U}, {outEnc, outEncLen}};
        const uint32_t outLens[2] = {16U, kFrpcInBufCap};
        if (submitInvoke(dmaVa, dmaAddr, invBytes, false, kFrpcHandleListen, kFrpcMidNext2,
                         inArgs, 2U, outLens, 2U, sendFn)) {
            stage = FrpcStage::Next2Sent;
            return true;
        }
        abortWithRelease(-12, dmaVa, dmaAddr, dmaBytes, sendFn);
        return false;
    }

    // Advance one response step using a raw reverse-call wire dispatcher
    // (e.g. gaokun::slpi_vfs::Session::dispatchReverse). Preserves `oenc`
    // produced by `rawDispatchFn` (clamped to kFrpcOutBufCap) so handle 0
    // `localctl_open` error responses still deliver their encoded output buffers.
    template <class SendFn, class RawDispatchFn>
    bool stepResponseRaw(uint8_t *dmaVa, uint64_t dmaAddr, size_t dmaBytes,
                         uint8_t *inScratch, uint8_t *outEnc,
                         SendFn &&sendFn, RawDispatchFn &&rawDispatchFn) {
        if (!rspReady) return false;
        rspReady = false;
        const int32_t rv = rspRetval;

        const size_t invBytes = invokeWindowBytes(dmaBytes);

        if (stage == FrpcStage::AttachSent) {
            if (rv != 0) {
                lastErr = rv;
                stage = FrpcStage::Failed;
                return true;
            }
            attached = true;
            static constexpr char kDefName[] = "adsp_default_listener";
            uint8_t primIn[8];
            writeLe32(primIn + 0, static_cast<uint32_t>(sizeof(kDefName)));
            writeLe32(primIn + 4, 256U);
            const FrpcInBuf inArgs[2] = {
                {primIn, 8U},
                {reinterpret_cast<const uint8_t *>(kDefName), static_cast<uint32_t>(sizeof(kDefName))},
            };
            const uint32_t outLens[2] = {8U, 256U};
            if (submitInvoke(dmaVa, dmaAddr, invBytes, false, kFrpcHandleRemCtl, 0U,
                             inArgs, 2U, outLens, 2U, sendFn)) {
                stage = FrpcStage::OpenDefSent;
            } else {
                abortWithRelease(-5, dmaVa, dmaAddr, dmaBytes, sendFn);
            }
            return true;
        }

        if (stage == FrpcStage::OpenDefSent) {
            const uint8_t *out0 = dmaVa + curOutOff[0];
            const uint32_t hdl = curOutLen[0] >= 8U ? readLe32(out0 + 0) : 0U;
            const uint32_t dlerr = curOutLen[0] >= 8U ? readLe32(out0 + 4) : kAeeEFailed;
            if (rv != 0 || dlerr != 0U || hdl == 0U) {
                abortWithRelease(rv ? rv : static_cast<int32_t>(dlerr ? dlerr : kAeeEFailed),
                                 dmaVa, dmaAddr, dmaBytes, sendFn);
                return true;
            }
            defHdl = hdl;
            if (submitInvoke(dmaVa, dmaAddr, invBytes, false, defHdl, 0U,
                             nullptr, 0U, nullptr, 0U, sendFn)) {
                stage = FrpcStage::RegDefSent;
            } else {
                abortWithRelease(-5, dmaVa, dmaAddr, dmaBytes, sendFn);
            }
            return true;
        }

        if (stage == FrpcStage::RegDefSent) {
            if (rv != 0) {
                abortWithRelease(rv, dmaVa, dmaAddr, dmaBytes, sendFn);
                return true;
            }
            if (submitInvoke(dmaVa, dmaAddr, invBytes, false, kFrpcHandleListen, kFrpcMidInit2,
                             nullptr, 0U, nullptr, 0U, sendFn)) {
                stage = FrpcStage::Init2Sent;
            } else {
                abortWithRelease(-5, dmaVa, dmaAddr, dmaBytes, sendFn);
            }
            return true;
        }

        if (stage == FrpcStage::Init2Sent) {
            if (rv != 0) {
                abortWithRelease(rv, dmaVa, dmaAddr, dmaBytes, sendFn);
                return true;
            }
            (void)sendNext2(dmaVa, dmaAddr, dmaBytes, 0U, 0xFFFFFFFFU, outEnc, 0U, sendFn);
            return true;
        }

        if (stage == FrpcStage::Next2Sent) {
            if (rv != 0) {
                abortWithRelease(rv, dmaVa, dmaAddr, dmaBytes, sendFn);
                return true;
            }
            const uint8_t *out0 = dmaVa + curOutOff[0];
            const uint8_t *out1 = dmaVa + curOutOff[1];
            if (curOutLen[0] < 16U) {
                abortWithRelease(-22, dmaVa, dmaAddr, dmaBytes, sendFn);
                return true;
            }
            const uint32_t rctx = readLe32(out0 + 0);
            const uint32_t revHdl = readLe32(out0 + 4);
            const uint32_t revSc = readLe32(out0 + 8);
            const uint32_t ilen = readLe32(out0 + 12);
            ++revCalls;

            uint32_t res = kAeeEUnsupported;
            uint32_t oenc = 0U;
            if (ilen <= kFrpcInBufCap && ilen <= curOutLen[1]) {
                if (ilen > 0U) memcpy(inScratch, out1, ilen);
                rawDispatchFn(revHdl, revSc, inScratch, ilen, outEnc, kFrpcOutBufCap, res, oenc);
                if (oenc > kFrpcOutBufCap) {
                    res = kAeeEFailed;
                    oenc = 0U;
                }
            } else {
                res = kAeeEBadParm;
            }
            (void)sendNext2(dmaVa, dmaAddr, dmaBytes, rctx, res, outEnc, oenc, sendFn);
            return true;
        }

        if (stage == FrpcStage::Releasing) {
            releaseRv = rv;
            if (rv == 0) {
                attached = false;
                stage = FrpcStage::Released;
            } else {
                if (!lastErr) lastErr = rv;
                stage = FrpcStage::Failed;
            }
            return true;
        }

        return false;
    }

    // Convenience adapter using decodeListenerFrame + dispatchLocalCtl + appsStdFn.
    template <class SendFn, class AppsStdFn>
    bool stepResponse(uint8_t *dmaVa, uint64_t dmaAddr, size_t dmaBytes,
                      uint8_t *inScratch, uint8_t *outEnc,
                      SendFn &&sendFn, AppsStdFn &&appsStdFn) {
        return stepResponseRaw(
            dmaVa, dmaAddr, dmaBytes, inScratch, outEnc, sendFn,
            [&](uint32_t revHdl, uint32_t revSc, const uint8_t *inBuf, uint32_t inLen,
                uint8_t *outBuf, uint32_t outCap, uint32_t &res, uint32_t &oenc) {
                ListenerArg args[kFrpcMaxArgs]{};
                if (!decodeListenerFrame(inBuf, inLen, revSc, args, outBuf, outCap, oenc)) {
                    res = kAeeEBadParm;
                    oenc = 0U;
                    return;
                }
                if (revHdl == kRevHandleLocalCtl) {
                    res = dispatchLocalCtl(revSc, args);
                } else if (revHdl == kRevHandleAppsStd) {
                    res = appsStdFn(revSc, args);
                    if (res != kAeeSuccess) oenc = 0U;
                } else if (revHdl == kRevHandleAdspMsgd) {
                    res = kAeeSuccess;
                } else {
                    res = kAeeEUnsupported;
                    oenc = 0U;
                }
            });
    }
};

// Pure host-testable QMI 0x190 SSC ALS discovery & continuous 2 Hz controller.
// Waits for QMI_SERVICE_SSC (0x190), polls "registry" and "ambient_light" SUIDs,
// skips the buggy TCS3701 ON_CHANGE SUID, requests attributes, and enables
// continuous streaming on kQrtrPortSscAls.
struct SscController {
    static constexpr uint32_t kMaxProbes = 60U;
    static constexpr uint64_t kProbeIntervalMs = 2000ULL;
    static constexpr uint64_t kAttrTimeoutMs = 3000ULL;

    uint32_t stage = 0U; // 0=wait_svc, 1=probe, 2=wait_attr, 3=streaming
    uint32_t svcNode = 0U;
    uint32_t svcPort = 0U;
    uint16_t txn = 1U;
    uint32_t txCnt = 0U;
    uint32_t probeTries = 0U;
    uint32_t alsEnabled = 0U;
    bool     rgbProbed = false;
    uint64_t nextProbeMs = 0ULL;
    uint64_t attrDeadlineMs = 0ULL;
    slpi_qmi::SscTracker tracker{};

    uint16_t nextTxn() {
        const uint16_t t = txn++;
        if (txn == 0U) txn = 1U;
        return t;
    }

    void onRx(const uint8_t *data, uint32_t len) {
        (void)tracker.parseSdu(data, len);
    }

    template <class SendQmiFn>
    void tick(const QrtrRouter &qrtr, uint64_t nowMs, uint8_t *sduBuf, uint32_t sduCap,
              SendQmiFn &&sendQmi) {
        if (!qrtr.helloReceived) return;

        if (stage == 0U) {
            const int idx = qrtr.findRemote(slpi_qmi::kSscServiceId);
            if (idx < 0) return;
            svcNode = qrtr.remote[idx].node;
            svcPort = qrtr.remote[idx].port;
            stage = 1U;
            nextProbeMs = 0ULL;
        }

        if (stage == 1U) {
            if (tracker.canEnableAls()) {
                const uint32_t n = slpi_qmi::encodeAttrReq(sduBuf, sduCap, nextTxn(), tracker.alsSuid);
                if (n && sendQmi(kQrtrPortSscAls, svcNode, svcPort, sduBuf, n) == 0) {
                    ++txCnt;
                    attrDeadlineMs = nowMs + kAttrTimeoutMs;
                    stage = 2U;
                }
                return;
            }
            if (probeTries >= kMaxProbes) return;
            if (nextProbeMs != 0ULL && nowMs < nextProbeMs) return;
            nextProbeMs = nowMs + kProbeIntervalMs;
            ++probeTries;

            if (!tracker.regFound) {
                const uint32_t n = slpi_qmi::encodeSuidLookup(sduBuf, sduCap, nextTxn(), "registry", false);
                if (n && sendQmi(kQrtrPortSscCtrl, svcNode, svcPort, sduBuf, n) == 0) ++txCnt;
            }
            if (tracker.regFound || probeTries >= 2U) {
                const uint32_t n = slpi_qmi::encodeSuidLookup(sduBuf, sduCap, nextTxn(), "ambient_light", false);
                if (n && sendQmi(kQrtrPortSscCtrl, svcNode, svcPort, sduBuf, n) == 0) ++txCnt;
            }
            if (tracker.regFound && !rgbProbed) {
                const uint32_t n = slpi_qmi::encodeSuidLookup(sduBuf, sduCap, nextTxn(), "rgb", false);
                if (n && sendQmi(kQrtrPortSscCtrl, svcNode, svcPort, sduBuf, n) == 0) {
                    ++txCnt;
                    rgbProbed = true;
                }
            }
            return;
        }

        if (stage == 2U) {
            if (!tracker.canEnableAls()) return;
            if (!tracker.alsAttrGot && nowMs < attrDeadlineMs) return;
            const uint32_t rateBits = tracker.recommendedAlsRateBits();
            const uint32_t n = slpi_qmi::encodeEnableCont(sduBuf, sduCap, nextTxn(),
                                                          tracker.alsSuid, rateBits);
            if (n && sendQmi(kQrtrPortSscAls, svcNode, svcPort, sduBuf, n) == 0) {
                ++txCnt;
                alsEnabled = 1U;
                stage = 3U;
            }
            return;
        }
    }
};

// Diagnostic snapshot exported by `sysctl kern.gaokun_slpi_info`.
struct SlpiSnapshot {
    int32_t  pre = -1;
    uint32_t disabled = 0U;
    uint32_t phase = 0U; // 0=off,1=survey,2=smp2p,3=glink,4=qrtr,5=fastrpc,6=ssc,7=als
    int32_t  error = 0;
    uint32_t itemMask = 0U; // bit0=481,1=430,2=478,3=479,4=480,8=part(0,3),9=global
    int32_t  slaveBits = -1;
    uint32_t ipccIrqs = 0U;
    uint32_t glinkVer = 0U;
    uint32_t glinkBroken = 0U;
    uint32_t glinkRx = 0U;
    uint32_t glinkTx = 0U;
    uint32_t ipcrtrUp = 0U;
    uint32_t frpcUp = 0U;
    uint32_t qrtrHello = 0U;
    uint32_t qrtrNode = 0U;
    uint32_t qrtrRemCnt = 0U;
    uint32_t servlocReq = 0U;
    uint32_t qrtrQueued = 0U;
    uint32_t qrtrDropped = 0U;
    uint32_t packLoaded = 0U;
    uint32_t packFiles = 0U;
    int32_t  smmuRc = 0;
    uint32_t smmuSlot = 0U;
    uint32_t smmuFault = 0U;
    uint32_t smmuDiagFlags = 0U;
    uint32_t smmuDiagMatches = 0U;
    uint32_t smmuDiagUsers = 0U;
    uint32_t smmuDiagNested = 0U;
    uint32_t smmuDiagAttr = 0U;
    uint32_t smmuDiagAttr2 = 0U;
    uint32_t smmuDiagSmr = 0U;
    uint32_t smmuDiagS2cr = 0U;
    int32_t  frpcStage = 0;
    int32_t  frpcErr = 0;
    uint32_t frpcRel = 0U;
    int32_t  frpcRelRv = 0;
    uint32_t frpcRev = 0U;
    uint32_t vfsOpenOk = 0U;
    uint32_t vfsOpenFail = 0U;
    uint32_t vfsReads = 0U;
    uint32_t vfsDirs = 0U;
    uint32_t vfsStats = 0U;
    uint32_t vfsRefused = 0U;
    uint32_t sscStage = 0U;
    uint32_t sscPort = 0U;
    uint32_t sscTx = 0U;
    uint32_t sscRsp = 0U;
    uint32_t sscInd = 0U;
    uint32_t alsFound = 0U;
    uint32_t alsSkippedBuggy = 0U;
    uint32_t rgbFound = 0U;
    uint64_t alsLo = 0ULL;
    uint64_t alsHi = 0ULL;
    int32_t  alsStreamType = -1;
    uint32_t alsEnabled = 0U;
    uint32_t alsErrs = 0U;
    uint32_t alsSamples = 0U;
    int32_t  alsMilliLux = -1;
    int32_t  alsRaw[4]{-1, -1, -1, -1};
    uint32_t alsRawCount = 0U;
    int32_t  alsAcc = -1;
    char     alsName[32]{};
    char     crashText[64]{};
    uint32_t hidState = 0U;
    uint32_t hidTx = 0U;
    uint32_t hidCopy = 0U;
    uint32_t hidSetProps = 0U;
    uint32_t hidReportIntervalUs = 0U;
    int32_t  hidLastLux = -1;
};

inline int formatSlpiInfo(const SlpiSnapshot &s, char *out, size_t cap) {
    if (!out || cap < 64U) return 0;
    if (s.phase == 0U && s.error == 0) {
        const int n = snprintf(out, cap, "GK3SLPI off pre=%d dis=%u", s.pre, s.disabled);
        return (n > 0 && static_cast<size_t>(n) < cap) ? (n + 1) : 0;
    }
    int n = snprintf(
        out, cap,
        "GK3SLPI ph=%u pre=%d err=%d items=%x smp=%d irq=%u gl=v%u/b%u/r%u/t%u "
        "ch=%u/%u qr=h%u/n%u/s%u/sl%u/q%u/%u pack=%u/%u smmu=%d/%u/%x "
        "frpc=%d/%d/rel%u/%d/rev%u vfs=o%u/%u/r%u/d%u/s%u/rf%u "
        "ssc=%u/p%u/tx%u/rp%u/in%u/rgb%u als=f%u/sb%u/t%d/e%u/err%u/n%u "
        "suid=%016llx:%016llx mlux=%d raw=%u:%d/%d/%d/%d acc=%d name=[%s] cr=[%s]",
        s.phase, s.pre, s.error, s.itemMask, s.slaveBits, s.ipccIrqs,
        s.glinkVer, s.glinkBroken, s.glinkRx, s.glinkTx,
        s.ipcrtrUp, s.frpcUp,
        s.qrtrHello, s.qrtrNode, s.qrtrRemCnt, s.servlocReq, s.qrtrQueued, s.qrtrDropped,
        s.packLoaded, s.packFiles, s.smmuRc, s.smmuSlot, s.smmuFault,
        s.frpcStage, s.frpcErr, s.frpcRel, s.frpcRelRv, s.frpcRev,
        s.vfsOpenOk, s.vfsOpenFail, s.vfsReads, s.vfsDirs, s.vfsStats, s.vfsRefused,
        s.sscStage, s.sscPort, s.sscTx, s.sscRsp, s.sscInd, s.rgbFound,
        s.alsFound, s.alsSkippedBuggy, s.alsStreamType, s.alsEnabled, s.alsErrs, s.alsSamples,
        static_cast<unsigned long long>(s.alsLo), static_cast<unsigned long long>(s.alsHi),
        s.alsMilliLux, s.alsRawCount,
        s.alsRaw[0], s.alsRaw[1], s.alsRaw[2], s.alsRaw[3],
        s.alsAcc, s.alsName, s.crashText);
    if (n <= 0 || static_cast<size_t>(n) >= cap) return 0;
    if (s.smmuRc != 0) {
        const int extra = snprintf(
            out + n, cap - static_cast<size_t>(n),
            " sv=%x/%u/%u/%u/%x/%x/%x/%x",
            s.smmuDiagFlags, s.smmuDiagMatches, s.smmuDiagUsers, s.smmuDiagNested,
            s.smmuDiagAttr, s.smmuDiagAttr2, s.smmuDiagSmr, s.smmuDiagS2cr);
        if (extra <= 0 || static_cast<size_t>(n + extra) >= cap) return 0;
        n += extra;
    }
    if (s.hidState != 0U) {
        const int extra = snprintf(
            out + n, cap - static_cast<size_t>(n),
            " hid=%u/tx%u/cp%u/sp%u/ri%u/l%d",
            s.hidState, s.hidTx, s.hidCopy, s.hidSetProps,
            s.hidReportIntervalUs, s.hidLastLux);
        if (extra <= 0 || static_cast<size_t>(n + extra) >= cap) return 0;
        n += extra;
    }
    return n + 1;
}

} // namespace gaokun::slpi
