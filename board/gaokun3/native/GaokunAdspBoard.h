// SPDX-License-Identifier: BSD-2-Clause-Patent
// Pure freestanding SC8280XP Gaokun3 ADSP attach-only SMEM + GLINK + GPR policy.
// Grounded in same-board gaokun3/linux:
//   - sc8280xp.dtsi:
//       smem_mem: smem-region@80900000 (size 0x200000, hwlocks = <&tcsr_mutex 3>)
//       tcsr_mutex: hwlock@1f40000 (stride 0x1000 -> mutex 3 at 0x01f43000)
//       ipcc: mailbox@408000 (size 0x1000, GIC_SPI 229 -> INTID 261)
//       remoteproc_adsp glink-edge: IPCC_CLIENT_LPASS(3), IPCC_MPROC_SIGNAL_GLINK_QMP(0),
//                                   remote-pid = 2 (SMEM_HOST_ADSP)
//       smp2p-adsp: qcom,smem = <443>, <429>, remote-pid = 2, signal = SMP2P(2)
//   - sc8280xp-huawei-gaokun3-el2-board.dtso:
//       &remoteproc_adsp { qcom,broken-reset; }; (requires an explicit UEFI ADSP loader)
//
// Hard Safety Invariant:
//   - NEVER call PAS_INIT_IMAGE / PAS_AUTH_AND_RESET / PAS_SHUTDOWN on ADSP.
//   - Stage 1 is strictly read-only (zero SMEM/TCSR/IPCC writes).
//   - Stage 2 is attach-only (preserves existing non-zero GLINK FIFO pointers).
#pragma once

#include <stddef.h>
#include <stdint.h>
#include "GaokunAudioReach.h"
#include "GaokunIpcc.h"
extern "C" {
#include "QcomGlink.h"
#include "QcomSmp2p.h"
}

namespace gaokun::adsp_board {

constexpr uint64_t kSmemBase       = 0x80900000ULL;
constexpr uint32_t kSmemSize       = 0x00200000U;
using gaokun::ipcc::kTcsrMutex3Base;
using gaokun::ipcc::kTcsrMutexLen;
using gaokun::ipcc::kIpccBase;
using gaokun::ipcc::kIpccLen;
using gaokun::ipcc::kIpccSpi;
using gaokun::ipcc::kIpccIntId;

constexpr uint16_t kHostApps       = 0U;
constexpr uint16_t kRemotePidAdsp  = 2U;
constexpr uint16_t kItemSmp2pIn    = 443U;
constexpr uint16_t kItemSmp2pOut   = 429U;
constexpr uint16_t kItemCrash      = 423U;
constexpr uint16_t kItemGlinkDesc  = 478U;
constexpr uint16_t kItemGlinkTx    = 479U;
constexpr uint16_t kItemGlinkRx    = 480U;
constexpr uint32_t kGlinkFifoSize  = 0x4000U;

constexpr uint32_t kSmp2pFatal     = 1U << 0;
constexpr uint32_t kSmp2pReady     = 1U << 1;
constexpr uint32_t kSmp2pHandover  = 1U << 2;

constexpr uint32_t kSmp2pStopped = kSmp2pFatal | (1u<<3) | (1u<<7);
constexpr int32_t kUnknownSlave = -1;

// SFR is initialized to a diagnostic message by qcadsp8280 even on a
// normal cold boot. As in qcom_q6v5_pas, the live SMP2P fatal and stop
// IRQ levels determine whether an attach is allowed. Preserve the text.
inline bool mayAttach(int pre, int32_t slave, const char *text) {
    if (text[0] && strcmp(text,"SFR Init: wdog or kernel error suspected.")) return false;
    return slave==kUnknownSlave ? pre==0 : !(uint32_t(slave)&kSmp2pStopped);
}

struct SlaveSnapshot {
    uint32_t words[QCOM_SMP2P_ITEM_BYTES/4]{};
    int check=-1;
    uint32_t bytes=0;
    // Some firmware allocates only the populated entries. Copy the
    // bounded item before checking the count to avoid a concurrent update
    // sending the common SMP2P reader past the ends of the item.
    bool load(const volatile uint32_t *item,uint32_t len) {
        bytes=len;
        check=-1;
        if (!item || len<20 || (uintptr_t(item)&3)) return false;
        uint32_t before=item[3];
        const unsigned needed=5+5*(before>>16);
        if (needed>len/4 || needed>sizeof(words)/4) {check=-5;return false;}
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        for (unsigned i=0; i<needed; ++i) words[i]=item[i];
        __atomic_thread_fence(__ATOMIC_ACQUIRE);
        if (before!=words[3] || before!=item[3]) {check=-6;return false;}
        check=qcom_smp2p_check_in(words,kHostApps,kRemotePidAdsp);
        return check==0;
    }
};

// GPR / AudioReach APM_CMD_GET_SPF_STATE (gaokun3-linux audioreach.h / gpr.h)
constexpr uint8_t  kGprVersion            = 0U;
constexpr uint32_t kGprHeaderBytes        = 24U;
constexpr uint8_t  kGprDomainAdsp         = 2U;
constexpr uint8_t  kGprDomainApps         = 3U;
constexpr uint32_t kApmModuleIid          = 0x00000001U;
constexpr uint32_t kClientProbePort       = kApmModuleIid; // GPR_APM_MODULE_IID
constexpr uint32_t kOpApmGetSpfState      = 0x01001021U;
constexpr uint32_t kOpApmRspGetSpfState   = 0x02001007U;
constexpr uint32_t kOpGprBasicRspResult   = 0x02001005U;

inline uint32_t readLe32(const uint8_t *p) {
    return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
           (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}

inline void writeLe32(uint8_t *p, uint32_t v) {
    p[0] = static_cast<uint8_t>(v & 0xFFU);
    p[1] = static_cast<uint8_t>((v >> 8) & 0xFFU);
    p[2] = static_cast<uint8_t>((v >> 16) & 0xFFU);
    p[3] = static_cast<uint8_t>((v >> 24) & 0xFFU);
}

// Linux q6apm_get_apm_state -> audioreach_alloc_apm_cmd_pkt(0).
// The APM header is present even when its payload length is zero.
constexpr uint32_t kSpfQueryBytes=sizeof(audio::GprHeader)+sizeof(audio::ApmCmdHeader);
static_assert(kSpfQueryBytes==40 && sizeof(audio::GprHeader)==kGprHeaderBytes);
inline uint32_t buildGetSpfStatePacket(uint8_t (&out)[kSpfQueryBytes],
                                        uint32_t srcPort, uint32_t token) {
    const auto body=audio::ApmCmdHeader::makeInBand(0);
    const auto hdr=audio::GprHeader::make(sizeof(body),kOpApmGetSpfState,token,srcPort,kApmModuleIid);
    memcpy(out,&hdr,sizeof(hdr));
    memcpy(out+sizeof(hdr),&body,sizeof(body));
    return sizeof(out);
}

struct SpfReply {
    bool     valid = false;
    uint32_t opcode = 0;
    uint32_t token = 0;
    uint32_t domains = 0, srcPort = 0, dstPort = 0;
    bool matches(uint32_t expectedToken) const {
        return valid && token==expectedToken && domains==(kGprDomainApps|(kGprDomainAdsp<<8)) &&
               srcPort==kApmModuleIid && dstPort==kClientProbePort;
    }
    uint32_t spfStatus = 0;   // 1 = SPF ready (APM_CMD_RSP_GET_SPF_STATE)
    uint32_t basicOpcode = 0; // For GPR_BASIC_RSP_RESULT
    uint32_t basicStatus = 0;
};

inline SpfReply parseGprReply(const uint8_t *data, uint32_t length) {
    SpfReply r{};
    if (!data || length < kGprHeaderBytes) return r;
    const uint32_t w0 = readLe32(data + 0);
    const uint32_t hdrWords = (w0 >> 4) & 0xFU;
    const uint32_t pktSize = (w0 >> 8) & 0xFFFFFFU;
    if ((w0&15U)!=kGprVersion || hdrWords!=6U || pktSize<hdrWords*4U || pktSize!=length) return r;
    r.domains = readLe32(data+4);
    r.srcPort = readLe32(data+8);
    r.valid   = true;
    r.dstPort = readLe32(data + 12);
    r.token   = readLe32(data + 16);
    r.opcode  = readLe32(data + 20);
    const uint32_t payloadOff = hdrWords * 4U;
    const uint32_t payloadLen = pktSize - payloadOff;
    if (r.opcode == kOpApmRspGetSpfState) {
        if (payloadLen<4U) return {};
        r.spfStatus = readLe32(data + payloadOff);
    } else if (r.opcode == kOpGprBasicRspResult) {
        if (payloadLen<8U) return {};
        r.basicOpcode = readLe32(data + payloadOff);
        r.basicStatus = readLe32(data + payloadOff + 4U);
    }
    return r;
}

// sheng's cold init zeros our producer and consumer positions. On an
// attach, RX may already contain VERSION and OPEN messages. Initialise
// against local cursors, then bind the live FIFOs without changing a byte.
inline bool validFifo(uint32_t head, uint32_t tail, uint32_t size) {
    return size>=64 && !(size&7) && head<size && tail<size && !((head|tail)&7);
}
inline bool attachGlink(QcomGlink &g, QcomGlinkFifo tx, QcomGlinkFifo rx,
                        void (*kick)(void *)) {
    if (!tx.data || !tx.head || !rx.head || !tx.tail || !rx.tail ||
        !validFifo(*tx.head,*tx.tail,tx.length) || (rx.data ?
        !validFifo(*rx.head,*rx.tail,rx.length) : (rx.length || *rx.head || *rx.tail))) return false;
    uint32_t localHead=0, localTail=0;
    auto in=rx, out=tx;
    out.head=&localHead;
    in.tail=&localTail;
    qcom_glink_init(&g,out,in,kick,nullptr);
    g.tx=tx;
    g.rx=rx;
    return true;
}
} // namespace gaokun::adsp_board
