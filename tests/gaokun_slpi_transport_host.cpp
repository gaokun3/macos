// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan/UBSan tests for SC8280XP SLPI attach-only SMEM/SMP2P/GLINK/QRTR/ServLoc
// transport and FastRPC SENSORS_PD reverse-tunnel + INIT_RELEASE watchdog guard.
#include "GaokunSlpi.h"
#include "GaokunSlpiVfs.h"

#include <cassert>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gaokun::slpi;

namespace {

void testAttachSafetyAndSmp2p() {
    constexpr char kSfrInit[] = "SFR Init: wdog or kernel error suspected.";
    assert(!mayAttach(-1, -1, ""));
    assert(!mayAttach(2, 6, kSfrInit));
    assert(mayAttach(0, -1, kSfrInit));
    assert(mayAttach(0, 6, kSfrInit));
    assert(!mayAttach(0, 2, "sns_watchdog crash"));
    assert(!mayAttach(0, 3, kSfrInit));   // fatal bit 0
    assert(!mayAttach(0, 8, ""));         // stop bit 3
    assert(!mayAttach(0, 128, ""));       // stop bit 7

    QcomSmp2p peer{};
    uint32_t item[QCOM_SMP2P_ITEM_BYTES / 4U]{};
    qcom_smp2p_init_out(&peer, item, kRemotePidSlpi, kHostApps);
    assert(qcom_smp2p_add_entry(&peer, "slave-kernel") == 0);
    item[9] = kSmp2pReady | kSmp2pHandover;
    SlaveSnapshot snap{};
    assert(!snap.load(item, 20U));
    assert(!snap.load(item, 39U));
    assert(snap.load(item, 40U));
    QcomSmp2p view{};
    view.in = snap.words;
    assert(qcom_smp2p_find_in(&view, "slave-kernel") == 0);
    assert(qcom_smp2p_in_value(&view, 0) == (kSmp2pReady | kSmp2pHandover));
    item[3] = UINT32_MAX;
    assert(!snap.load(item, sizeof(item)));
}

void testAttachGlinkQrtrServLocLoopback() {
    static uint8_t fifoA2S[16384]{}, fifoS2A[16384]{};
    uint32_t dA2S[2]{16U, 16U}, dS2A[2]{8U, 8U}; // preserve non-zero cursors!
    QcomGlink apps{}, slpi{};
    auto noopKick = [](void *) {};

    assert(attachGlink(apps, {&dA2S[1], &dA2S[0], fifoA2S, sizeof(fifoA2S)},
                             {&dS2A[1], &dS2A[0], fifoS2A, sizeof(fifoS2A)}, noopKick));
    assert(dA2S[0] == 16U && dA2S[1] == 16U && dS2A[0] == 8U && dS2A[1] == 8U);

    // Peer SLPI connects on the same cursors.
    assert(attachGlink(slpi, {&dS2A[1], &dS2A[0], fifoS2A, sizeof(fifoS2A)},
                             {&dA2S[1], &dA2S[0], fifoA2S, sizeof(fifoA2S)}, noopKick));

    static uint8_t appsIpcrtrBuf[4U * 4096U]{};
    static uint8_t slpiIpcrtrBuf[4U * 4096U]{};
    QrtrRouter appsQrtr{}, slpiQrtr{};

    struct PeerCtx {
        QcomGlink *g;
        QcomGlinkChannel *ch;
        QrtrRouter *q;
        uint32_t servlocReqs;
        uint32_t servlocRsps;
        uint32_t totalDomains;
        uint32_t newServerCount;
        uint32_t bogusZeroServerCount;
    };
    PeerCtx appsCtx{&apps, nullptr, &appsQrtr, 0U, 0U, 0U, 0U, 0U};
    PeerCtx slpiCtx{&slpi, nullptr, &slpiQrtr, 0U, 0U, 0U, 0U, 0U};

    auto qrtrSend = [](void *ctx, const uint8_t *pkt, uint32_t len) -> int {
        auto *c = static_cast<PeerCtx *>(ctx);
        return qcom_glink_send(c->g, c->ch, pkt, len) == QcomGlinkOk ? 0 : -1;
    };
    appsQrtr.init(kQrtrLocalNode, qrtrSend, &appsCtx);
    slpiQrtr.init(9U, qrtrSend, &slpiCtx);

    static const PdDomain kDomains[] = {
        {"msm/slpi/root_pd", kSlpiPdInstance, nullptr},
        {"msm/slpi/sensor_pd", kSlpiPdInstance, nullptr},
    };
    auto onServLocReq = [](void *ctx, QrtrRouter *q, uint32_t port, uint32_t node, uint32_t from,
                           const uint8_t *data, uint32_t len) {
        auto *c = static_cast<PeerCtx *>(ctx);
        c->servlocReqs++;
        uint8_t ans[480]{};
        const uint32_t n = answerServLoc(kDomains, 2U, data, len, ans, sizeof(ans));
        assert(n > 0U);
        assert(q->sendData(port, node, from, ans, n) == 0);
    };
    auto onServLocRsp = [](void *ctx, QrtrRouter *, uint32_t, uint32_t, uint32_t,
                           const uint8_t *data, uint32_t len) {
        auto *c = static_cast<PeerCtx *>(ctx);
        gaokun::slpi_qmi::QmiView m{};
        assert(gaokun::slpi_qmi::parseQmiHeader(data, len, m));
        assert(m.type == gaokun::slpi_qmi::kQmiTypeResp && m.msgId == kServLocGetDomains);
        uint32_t sz = 0U;
        const uint8_t *tot = gaokun::slpi_qmi::findQmiTlv(m, 0x10U, sz);
        assert(tot && sz == 2U);
        c->totalDomains = uint32_t(tot[0]) | (uint32_t(tot[1]) << 8);
        c->servlocRsps++;
    };
    auto noopClientRx = [](void *, QrtrRouter *, uint32_t, uint32_t, uint32_t,
                           const uint8_t *, uint32_t) {};

    // Register ServLoc (announced) + both SSC client ports (NEVER announced!)
    assert(appsQrtr.addService(kServLocService, kServLocInstance,
                               kQrtrPortServLoc, onServLocReq, &appsCtx) == 0);
    assert(appsQrtr.addClient(kQrtrPortSscCtrl, noopClientRx, &appsCtx) == 0);
    assert(appsQrtr.addClient(kQrtrPortSscAls, noopClientRx, &appsCtx) == 0);
    // addService(service=0) must be rejected!
    assert(appsQrtr.addService(0U, 0U, 4U, noopClientRx, &appsCtx) == -1);
    assert(slpiQrtr.addService(400U, 0U, 12U, onServLocRsp, &slpiCtx) == 0);

    QcomGlinkClient appsCli{
        [](void *ctx, QcomGlinkChannel *, int up) {
            auto *c = static_cast<PeerCtx *>(ctx);
            c->q->resetLink();
            if (up) c->q->start();
        },
        [](void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
            auto *c = static_cast<PeerCtx *>(ctx);
            assert(c->q->receive(data, len) == 0);
        },
    };
    QcomGlinkClient slpiCli{
        [](void *ctx, QcomGlinkChannel *, int up) {
            auto *c = static_cast<PeerCtx *>(ctx);
            c->q->resetLink();
            if (up) c->q->start();
        },
        [](void *ctx, QcomGlinkChannel *, const uint8_t *data, uint32_t len) {
            auto *c = static_cast<PeerCtx *>(ctx);
            if (len >= kQrtrHeaderBytes + kQrtrCtrlBytes &&
                readLe32(data + 4U) == kQrtrTypeNewServer) {
                c->newServerCount++;
                if (readLe32(data + kQrtrHeaderBytes + 4U) == 0U) {
                    c->bogusZeroServerCount++;
                }
            }
            assert(c->q->receive(data, len) == 0);
        },
    };
    appsCtx.ch = qcom_glink_channel(&apps, "IPCRTR", 4096U, 4U, appsIpcrtrBuf, &appsCli, &appsCtx, 0);
    slpiCtx.ch = qcom_glink_channel(&slpi, "IPCRTR", 4096U, 4U, slpiIpcrtrBuf, &slpiCli, &slpiCtx, 1);
    assert(appsCtx.ch && slpiCtx.ch);

    bool queried = false;
    for (unsigned step = 0U; step < 32U && !slpiCtx.servlocRsps; ++step) {
        assert(qcom_glink_poll(&apps) >= 0);
        assert(qcom_glink_poll(&slpi) >= 0);
        const int idx = slpiQrtr.findRemote(kServLocService);
        if (!queried && slpiQrtr.helloReceived && idx >= 0) {
            // Build QMI SERVLOC_GET_DOMAIN_LIST("tms/servreg")
            static constexpr char kSvc[] = "tms/servreg";
            uint8_t req[64]{};
            req[0] = gaokun::slpi_qmi::kQmiTypeReq;
            req[1] = 1U; req[2] = 0U;
            req[3] = static_cast<uint8_t>(kServLocGetDomains & 0xFFU); req[4] = 0U;
            const uint16_t tlvLen = static_cast<uint16_t>(3U + sizeof(kSvc));
            req[5] = static_cast<uint8_t>(tlvLen & 0xFFU);
            req[6] = static_cast<uint8_t>(tlvLen >> 8);
            req[7] = 0x01U;
            req[8] = static_cast<uint8_t>(sizeof(kSvc));
            req[9] = 0U;
            memcpy(req + 10, kSvc, sizeof(kSvc));
            assert(slpiQrtr.sendData(12U,
                                     slpiQrtr.remote[idx].node, slpiQrtr.remote[idx].port,
                                     req, gaokun::slpi_qmi::kQmiHeaderBytes + tlvLen) == 0);
            queried = true;
        }
    }
    assert(queried && appsCtx.servlocReqs == 1U && slpiCtx.servlocRsps == 1U);
    assert(slpiCtx.totalDomains == 2U);
    assert(slpiCtx.newServerCount == 1U && slpiCtx.bogusZeroServerCount == 0U);
    assert(appsQrtr.findRemote(400U) >= 0);
}

// Verify Linux net/qrtr/af_qrtr.c:1111-1138 RESUME_TX flow control and link-flap reset.
void testQrtrResumeTxAndLinkFlap() {
    std::vector<std::vector<uint8_t>> emitted;
    auto captureSend = [](void *ctx, const uint8_t *pkt, uint32_t len) -> int {
        auto *out = static_cast<std::vector<std::vector<uint8_t>> *>(ctx);
        out->emplace_back(pkt, pkt + len);
        return 0;
    };
    uint32_t rxHits = 0U;
    auto onAlsData = [](void *ctx, QrtrRouter *, uint32_t port, uint32_t node, uint32_t fromPort,
                        const uint8_t *data, uint32_t len) {
        assert(port == kQrtrPortSscAls && node == 9U && fromPort == 15U);
        assert(len == 4U && data[0] == 0xAAU);
        ++(*static_cast<uint32_t *>(ctx));
    };
    auto noopRx = [](void *, QrtrRouter *, uint32_t, uint32_t, uint32_t,
                     const uint8_t *, uint32_t) {};

    QrtrRouter q{};
    q.init(kQrtrLocalNode, captureSend, &emitted);
    assert(q.addService(kServLocService, kServLocInstance, kQrtrPortServLoc, noopRx, nullptr) == 0);
    assert(q.addClient(kQrtrPortSscCtrl, noopRx, nullptr) == 0);
    assert(q.addClient(kQrtrPortSscAls, onAlsData, &rxHits) == 0);

    // 1. Handshake: HELLO -> remote HELLO -> ONLY ServLoc NEW_SERVER emitted (zero service=0!).
    q.start();
    assert(emitted.size() == 1U && readLe32(emitted[0].data() + 4U) == kQrtrTypeHello);

    uint8_t remHello[kQrtrHeaderBytes + kQrtrCtrlBytes]{};
    writeLe32(remHello + 0U, 1U);
    writeLe32(remHello + 4U, kQrtrTypeHello);
    writeLe32(remHello + 8U, 9U);
    writeLe32(remHello + 12U, kQrtrPortCtrl);
    writeLe32(remHello + 20U, kQrtrCtrlBytes);
    writeLe32(remHello + 24U, kQrtrNodeBroadcast);
    writeLe32(remHello + 28U, kQrtrPortCtrl);
    writeLe32(remHello + kQrtrHeaderBytes, kQrtrTypeHello);
    assert(q.receive(remHello, sizeof(remHello)) == 0);
    assert(q.helloReceived && q.remoteNode == 9U);
    assert(emitted.size() == 2U);
    assert(readLe32(emitted[1].data() + 4U) == kQrtrTypeNewServer);
    assert(readLe32(emitted[1].data() + kQrtrHeaderBytes + 4U) == kServLocService);
    assert(readLe32(emitted[1].data() + kQrtrHeaderBytes + 16U) == kQrtrPortServLoc);

    // 2. Incoming DATA from SLPI (9, 15) -> APSS (1, 3) with confirm_rx=1 MUST trigger
    //    RESUME_TX from=(1, 3) -> to=(9, 15) with payload {RESUME_TX, 1, 3, 0, 0}!
    uint8_t ind[kQrtrHeaderBytes + 4U]{};
    writeLe32(ind + 0U, 1U);
    writeLe32(ind + 4U, kQrtrTypeData);
    writeLe32(ind + 8U, 9U);                // src_node = SLPI
    writeLe32(ind + 12U, 15U);              // src_port = SSC service port
    writeLe32(ind + 16U, 1U);               // confirm_rx = 1
    writeLe32(ind + 20U, 4U);               // size = 4
    writeLe32(ind + 24U, kQrtrLocalNode);   // dst_node = 1
    writeLe32(ind + 28U, kQrtrPortSscAls);  // dst_port = 3
    ind[kQrtrHeaderBytes] = 0xAAU;
    assert(q.receive(ind, sizeof(ind)) == 0);
    assert(rxHits == 1U && q.resumesSent == 1U && emitted.size() == 3U);

    const auto &rtx = emitted[2];
    assert(rtx.size() == kQrtrHeaderBytes + kQrtrCtrlBytes);
    assert(readLe32(rtx.data() + 0U) == 1U);
    assert(readLe32(rtx.data() + 4U) == kQrtrTypeResumeTx);
    assert(readLe32(rtx.data() + 8U) == kQrtrLocalNode);   // src_node = 1
    assert(readLe32(rtx.data() + 12U) == kQrtrPortSscAls); // src_port = 3
    assert(readLe32(rtx.data() + 16U) == 0U);              // confirm_rx = 0
    assert(readLe32(rtx.data() + 20U) == kQrtrCtrlBytes);  // size = 20
    assert(readLe32(rtx.data() + 24U) == 9U);              // dst_node = 9
    assert(readLe32(rtx.data() + 28U) == 15U);             // dst_port = 15
    assert(readLe32(rtx.data() + kQrtrHeaderBytes + 0U) == kQrtrTypeResumeTx);
    assert(readLe32(rtx.data() + kQrtrHeaderBytes + 4U) == kQrtrLocalNode);
    assert(readLe32(rtx.data() + kQrtrHeaderBytes + 8U) == kQrtrPortSscAls);
    assert(readLe32(rtx.data() + kQrtrHeaderBytes + 12U) == 0U);
    assert(readLe32(rtx.data() + kQrtrHeaderBytes + 16U) == 0U);

    // 3. Link flap: resetLink() clears handshake & remote table, preserves local endpoints,
    //    and start() re-sends HELLO cleanly!
    q.resetLink();
    assert(!q.helloSent && !q.helloReceived && q.remoteCount == 0U && q.localCount == 3U);
    q.start();
    assert(q.helloSent && emitted.size() == 4U && readLe32(emitted[3].data() + 4U) == kQrtrTypeHello);
}

// Helper to encode a reverse-RPC inbufs + outbuf-lengths frame (listener_buf.h)
std::vector<uint8_t> buildListenerInFrame(const std::vector<std::vector<uint8_t>> &inBufs,
                                          const std::vector<uint32_t> &outLens) {
    std::vector<uint8_t> buf;
    auto pushU32 = [&](uint32_t v) {
        buf.push_back(static_cast<uint8_t>(v & 0xFFU));
        buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
        buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFU));
        buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFU));
    };
    for (const auto &b : inBufs) {
        pushU32(static_cast<uint32_t>(b.size()));
        if (!b.empty()) {
            while (buf.size() & 7U) buf.push_back(0U);
            buf.insert(buf.end(), b.begin(), b.end());
        }
    }
    for (uint32_t ol : outLens) pushU32(ol);
    return buf;
}

void testFrpcHappyPathAndZeroKaslrLeak() {
    alignas(4096) static uint8_t dma[kFrpcDmaBytes]{};
    static uint8_t inScratch[kFrpcInBufCap]{};
    static uint8_t outEnc[kFrpcOutBufCap]{};
    constexpr uint64_t kDmaAddr = 0x110000000ULL;

    FrpcSession frpc{};
    std::vector<FrpcMsg> sent;
    bool injectAgainOnce = true;
    auto sendFn = [&](const void *p, uint32_t len) -> int {
        assert(len == sizeof(FrpcMsg));
        if (injectAgainOnce) {
            injectAgainOnce = false;
            return QcomGlinkAgain;
        }
        FrpcMsg m{};
        memcpy(&m, p, sizeof(m));
        sent.push_back(m);
        return 0;
    };

    auto reply = [&](uint64_t ctx, int32_t rv) {
        FrpcRsp rsp{ctx, rv, 0U};
        frpc.onRx(reinterpret_cast<const uint8_t *>(&rsp), sizeof(rsp));
    };

    uint32_t appsStdHits = 0U;
    auto appsStdFn = [&](uint32_t sc, ListenerArg (&args)[kFrpcMaxArgs]) -> uint32_t {
        ++appsStdHits;
        assert(scMethod(sc) == 0U && scInBufs(sc) == 3U && scOutBufs(sc) == 1U);
        assert(isCstrArg(args[1]) && strcmp(reinterpret_cast<const char *>(args[1].ptr), "/vendor/etc/sensors/sns_reg_config") == 0);
        writeLe32(args[3].ptr, 7U);
        return kAeeSuccess;
    };

    // 1. INIT_ATTACH (hits QcomGlinkAgain once, then flushes cleanly).
    assert(frpc.startAttach(dma, kDmaAddr, sizeof(dma), sendFn));
    assert(frpc.pendingTx && sent.empty());
    assert(frpc.flushPending(sendFn));
    assert(!frpc.pendingTx && sent.size() == 1U);
    assert(sent.back().client_id == 0 && sent.back().handle == kFrpcHandleInit &&
           scMethod(sent.back().sc) == kFrpcRmidAttach && sent.back().addr == kDmaAddr);
    // Verify rpra[0].pv uses kDmaAddr+off (NEVER host kernel VA!).
    const auto *rpra = reinterpret_cast<const FrpcRemoteBuf *>(dma);
    assert((rpra[0].pv >> 16) == (kDmaAddr >> 16));
    assert(rpra[0].pv != reinterpret_cast<uintptr_t>(dma + (rpra[0].pv & 0xFFFFU)));

    // Stray response and PD notify must be ignored cleanly.
    reply(kFrpcPdNotifyCtx, 0);
    reply(0xDEADBEEFULL, -1);
    assert(!frpc.rspReady && frpc.pdNotifyCnt == 1U && frpc.strayCnt == 1U);

    // 2. Attach OK -> Open adsp_default_listener.
    reply(sent.back().ctx, 0);
    assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, appsStdFn));
    assert(frpc.stage == FrpcStage::OpenDefSent && frpc.attached && sent.size() == 2U);
    assert(sent.back().handle == kFrpcHandleRemCtl && sent.back().client_id == kFrpcClientId);

    // 3. Open OK (hdl=42, dlerr=0) -> Register default listener.
    writeLe32(dma + frpc.curOutOff[0] + 0, 42U);
    writeLe32(dma + frpc.curOutOff[0] + 4, 0U);
    reply(sent.back().ctx, 0);
    assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, appsStdFn));
    assert(frpc.stage == FrpcStage::RegDefSent && frpc.defHdl == 42U && sent.back().handle == 42U);

    // 4. Register OK -> adsp_listener_init2 (handle 3, mid 3).
    reply(sent.back().ctx, 0);
    assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, appsStdFn));
    assert(frpc.stage == FrpcStage::Init2Sent &&
           sent.back().handle == kFrpcHandleListen && scMethod(sent.back().sc) == kFrpcMidInit2);

    // 5. init2 OK -> first adsp_listener_next2 (handle 3, mid 4).
    reply(sent.back().ctx, 0);
    assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, appsStdFn));
    assert(frpc.stage == FrpcStage::Next2Sent &&
           sent.back().handle == kFrpcHandleListen && scMethod(sent.back().sc) == kFrpcMidNext2);

    // 6. Reverse RPC #1: localctl open("apps_std") -> hdl=1, dlerr=0.
    {
        const char mod[] = "apps_std";
        std::vector<uint8_t> hdr(8U, 0U);
        writeLe32(hdr.data() + 0, static_cast<uint32_t>(sizeof(mod)));
        writeLe32(hdr.data() + 4, 32U);
        auto frame = buildListenerInFrame({hdr, std::vector<uint8_t>(mod, mod + sizeof(mod))}, {8U, 32U});
        writeLe32(dma + frpc.curOutOff[0] + 0, 0x111U);
        writeLe32(dma + frpc.curOutOff[0] + 4, kRevHandleLocalCtl);
        writeLe32(dma + frpc.curOutOff[0] + 8, frpcScalars(0U, 2U, 2U));
        writeLe32(dma + frpc.curOutOff[0] + 12, static_cast<uint32_t>(frame.size()));
        memcpy(dma + frpc.curOutOff[1], frame.data(), frame.size());
        reply(sent.back().ctx, 0);
        assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, appsStdFn));
        assert(frpc.stage == FrpcStage::Next2Sent && frpc.revCalls == 1U);
        // Verify next2 carries rctx=0x111, res=0, and encoded out0 hdl=1, dlerr=0!
        const auto *r = reinterpret_cast<const FrpcRemoteBuf *>(dma);
        const uint32_t primOff = static_cast<uint32_t>(r[0].pv - kDmaAddr);
        const uint32_t encOff = static_cast<uint32_t>(r[1].pv - kDmaAddr);
        assert(readLe32(dma + primOff + 0) == 0x111U);
        assert(readLe32(dma + primOff + 4) == kAeeSuccess);
        assert(readLe32(dma + encOff + 0) == 8U); // out0 len
        assert(readLe32(dma + encOff + 8) == kRevHandleAppsStd);
        assert(readLe32(dma + encOff + 12) == 0U);
    }

    // 7. Reverse RPC #2: apps_std fopen("/vendor/etc/sensors/sns_reg_config", "r") -> fd=7.
    {
        const char path[] = "/vendor/etc/sensors/sns_reg_config";
        const char mode[] = "r";
        std::vector<uint8_t> hdr(8U, 0U);
        auto frame = buildListenerInFrame({
            hdr,
            std::vector<uint8_t>(path, path + sizeof(path)),
            std::vector<uint8_t>(mode, mode + sizeof(mode)),
        }, {4U});
        writeLe32(dma + frpc.curOutOff[0] + 0, 0x222U);
        writeLe32(dma + frpc.curOutOff[0] + 4, kRevHandleAppsStd);
        writeLe32(dma + frpc.curOutOff[0] + 8, frpcScalars(0U, 3U, 1U));
        writeLe32(dma + frpc.curOutOff[0] + 12, static_cast<uint32_t>(frame.size()));
        memcpy(dma + frpc.curOutOff[1], frame.data(), frame.size());
        reply(sent.back().ctx, 0);
        assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, appsStdFn));
        assert(appsStdHits == 1U && frpc.revCalls == 2U);
        const auto *r = reinterpret_cast<const FrpcRemoteBuf *>(dma);
        const uint32_t encOff = static_cast<uint32_t>(r[1].pv - kDmaAddr);
        assert(readLe32(dma + encOff + 0) == 4U);
        assert(readLe32(dma + encOff + 8) == 7U);
    }
}

// Verify FASTRPC_RMID_INIT_RELEASE is ALWAYS sent on ANY pre-next2 failure or timeout!
void testInitReleaseOnEveryPreNext2Failure() {
    alignas(4096) static uint8_t dma[kFrpcDmaBytes]{};
    static uint8_t inScratch[kFrpcInBufCap]{};
    static uint8_t outEnc[kFrpcOutBufCap]{};
    constexpr uint64_t kDmaAddr = 0x110000000ULL;

    for (int failAt = 0; failAt < 4; ++failAt) {
        FrpcSession frpc{};
        std::vector<FrpcMsg> sent;
        auto sendFn = [&](const void *p, uint32_t len) -> int {
            assert(len == sizeof(FrpcMsg));
            FrpcMsg m{};
            memcpy(&m, p, sizeof(m));
            sent.push_back(m);
            return 0;
        };
        auto reply = [&](uint64_t ctx, int32_t rv) {
            FrpcRsp rsp{ctx, rv, 0U};
            frpc.onRx(reinterpret_cast<const uint8_t *>(&rsp), sizeof(rsp));
        };
        auto noopAppsStd = [](uint32_t, ListenerArg (&)[kFrpcMaxArgs]) -> uint32_t {
            return kAeeEUnsupported;
        };

        assert(frpc.startAttach(dma, kDmaAddr, sizeof(dma), sendFn));
        reply(sent.back().ctx, 0); // Attach OK -> attached == true
        assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
        assert(frpc.stage == FrpcStage::OpenDefSent && frpc.attached);

        if (failAt == 0) {
            // Failure at OpenDefSent (dlerr != 0)
            writeLe32(dma + frpc.curOutOff[0] + 0, 0U);
            writeLe32(dma + frpc.curOutOff[0] + 4, 5U);
            reply(sent.back().ctx, 0);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
        } else if (failAt == 1) {
            // Timeout at OpenDefSent -> explicit abortWithRelease
            frpc.abortWithRelease(-60, dma, kDmaAddr, sizeof(dma), sendFn);
        } else if (failAt == 2) {
            // Failure at RegDefSent
            writeLe32(dma + frpc.curOutOff[0] + 0, 7U);
            writeLe32(dma + frpc.curOutOff[0] + 4, 0U);
            reply(sent.back().ctx, 0);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
            assert(frpc.stage == FrpcStage::RegDefSent);
            reply(sent.back().ctx, -1);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
        } else {
            // Failure at Init2Sent
            writeLe32(dma + frpc.curOutOff[0] + 0, 7U);
            writeLe32(dma + frpc.curOutOff[0] + 4, 0U);
            reply(sent.back().ctx, 0);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
            reply(sent.back().ctx, 0);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
            assert(frpc.stage == FrpcStage::Init2Sent);
            reply(sent.back().ctx, -2);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
        }

        // Every single failure path MUST have sent FASTRPC_RMID_INIT_RELEASE
        // on the disjoint reserved top 4 KiB DMA page (dmaAddr + 0xF000)!
        assert(frpc.stage == FrpcStage::Releasing && frpc.releaseSent == 1U);
        assert(sent.back().client_id == 0 && sent.back().handle == kFrpcHandleInit &&
               scMethod(sent.back().sc) == kFrpcRmidRelease && scInBufs(sent.back().sc) == 1U);
        assert(sent.back().addr == kDmaAddr + kFrpcInvokeDmaBytes &&
               sent.back().size == kFrpcReleaseDmaBytes);

        // Complete release response -> stage == Released, attached == false.
        reply(sent.back().ctx, 0);
        assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
        assert(frpc.stage == FrpcStage::Released && !frpc.attached && frpc.releaseRv == 0);
        assert(frpc.canReleaseDma());
    }

    // Negative RELEASE reply (rv == -5) across all 4 pre-Next2 failure paths MUST
    // keep attached == true, stage == Failed, releaseRv == -5, canReleaseDma() == false!
    for (int failAt = 0; failAt < 4; ++failAt) {
        FrpcSession frpc{};
        std::vector<FrpcMsg> sent;
        auto sendFn = [&](const void *p, uint32_t len) -> int {
            assert(len == sizeof(FrpcMsg));
            FrpcMsg m{};
            memcpy(&m, p, sizeof(m));
            sent.push_back(m);
            return 0;
        };
        auto reply = [&](uint64_t ctx, int32_t rv) {
            FrpcRsp rsp{ctx, rv, 0U};
            frpc.onRx(reinterpret_cast<const uint8_t *>(&rsp), sizeof(rsp));
        };
        auto noopAppsStd = [](uint32_t, ListenerArg (&)[kFrpcMaxArgs]) -> uint32_t {
            return kAeeEUnsupported;
        };

        assert(frpc.startAttach(dma, kDmaAddr, sizeof(dma), sendFn));
        reply(sent.back().ctx, 0);
        assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));

        if (failAt == 0) {
            writeLe32(dma + frpc.curOutOff[0] + 0, 0U);
            writeLe32(dma + frpc.curOutOff[0] + 4, 5U);
            reply(sent.back().ctx, 0);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
        } else if (failAt == 1) {
            frpc.abortWithRelease(-60, dma, kDmaAddr, sizeof(dma), sendFn, false);
        } else if (failAt == 2) {
            writeLe32(dma + frpc.curOutOff[0] + 0, 7U);
            writeLe32(dma + frpc.curOutOff[0] + 4, 0U);
            reply(sent.back().ctx, 0);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
            reply(sent.back().ctx, -1);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
        } else {
            writeLe32(dma + frpc.curOutOff[0] + 0, 7U);
            writeLe32(dma + frpc.curOutOff[0] + 4, 0U);
            reply(sent.back().ctx, 0);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
            reply(sent.back().ctx, 0);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
            reply(sent.back().ctx, -2);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
        }

        assert(frpc.stage == FrpcStage::Releasing && frpc.releaseSent == 1U);
        reply(sent.back().ctx, -5);
        assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
        assert(frpc.releaseRv == -5 && frpc.stage == FrpcStage::Failed &&
               frpc.attached && !frpc.canReleaseDma());
    }
}

void testTimeoutDisjointReleasePageLateReplyAndDmaRetention() {
    alignas(4096) static uint8_t dma[kFrpcDmaBytes]{};
    static uint8_t savedInvokeWindow[kFrpcInvokeDmaBytes]{};
    static uint8_t inScratch[kFrpcInBufCap]{};
    static uint8_t outEnc[kFrpcOutBufCap]{};
    constexpr uint64_t kDmaAddr = 0x110000000ULL;

    // Test OpenDefSent (0), RegDefSent (1), Init2Sent (2) timeouts with both rv==0 and rv==-5 RELEASE replies.
    for (int stageIdx = 0; stageIdx < 3; ++stageIdx) {
        for (int relRv : {0, -5}) {
            memset(dma, 0x5A, sizeof(dma));
            FrpcSession frpc{};
            std::vector<FrpcMsg> sent;
            auto sendFn = [&](const void *p, uint32_t len) -> int {
                assert(len == sizeof(FrpcMsg));
                FrpcMsg m{};
                memcpy(&m, p, sizeof(m));
                sent.push_back(m);
                return 0;
            };
            auto reply = [&](uint64_t ctx, int32_t rv) {
                FrpcRsp rsp{ctx, rv, 0U};
                frpc.onRx(reinterpret_cast<const uint8_t *>(&rsp), sizeof(rsp));
            };
            auto noopAppsStd = [](uint32_t, ListenerArg (&)[kFrpcMaxArgs]) -> uint32_t {
                return kAeeEUnsupported;
            };

            assert(frpc.startAttach(dma, kDmaAddr, sizeof(dma), sendFn));
            reply(sent.back().ctx, 0);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
            assert(frpc.stage == FrpcStage::OpenDefSent);

            if (stageIdx >= 1) {
                writeLe32(dma + frpc.curOutOff[0] + 0, 7U);
                writeLe32(dma + frpc.curOutOff[0] + 4, 0U);
                reply(sent.back().ctx, 0);
                assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
                assert(frpc.stage == FrpcStage::RegDefSent);
            }
            if (stageIdx >= 2) {
                reply(sent.back().ctx, 0);
                assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
                assert(frpc.stage == FrpcStage::Init2Sent);
            }

            const FrpcMsg timedOutMsg = sent.back();
            assert(timedOutMsg.addr == kDmaAddr);
            assert(timedOutMsg.size <= kFrpcInvokeDmaBytes);
            memcpy(savedInvokeWindow, dma, kFrpcInvokeDmaBytes);

            // Timeout triggers abortWithRelease(..., fromTimeout=true).
            frpc.abortWithRelease(-60, dma, kDmaAddr, sizeof(dma), sendFn, true);
            assert(frpc.stage == FrpcStage::Releasing && frpc.timedOut && frpc.releaseSent == 1U);
            assert(!frpc.canReleaseDma());

            const FrpcMsg relMsg = sent.back();
            assert(relMsg.handle == kFrpcHandleInit && scMethod(relMsg.sc) == kFrpcRmidRelease);
            assert(relMsg.addr == kDmaAddr + kFrpcInvokeDmaBytes && relMsg.addr != timedOutMsg.addr);
            assert(relMsg.size == kFrpcReleaseDmaBytes);
            assert(relMsg.ctx != timedOutMsg.ctx);
            // Strictly 0 bytes of the timed-out invoke's DMA pages may be modified!
            assert(memcmp(savedInvokeWindow, dma, kFrpcInvokeDmaBytes) == 0);

            // Late reply carrying timed-out oldCtx must be counted as stray and ignored!
            reply(timedOutMsg.ctx, 0);
            assert(frpc.strayCnt == 1U && !frpc.rspReady &&
                   frpc.stage == FrpcStage::Releasing && !frpc.canReleaseDma());
            assert(!frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));

            // Matching releaseCtx reply: even when rv==0, timeout path MUST retain DMA!
            reply(relMsg.ctx, relRv);
            assert(frpc.rspReady);
            assert(frpc.stepResponse(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopAppsStd));
            assert(frpc.releaseRv == relRv);
            if (relRv == 0) {
                assert(frpc.stage == FrpcStage::Released && !frpc.attached);
            } else {
                assert(frpc.stage == FrpcStage::Failed && frpc.attached);
            }
            assert(!frpc.canReleaseDma());
        }
    }
}

void testQrtrTxQueueOrderingAndBackpressure() {
    QrtrTxQueue q{};
    std::vector<uint8_t> delivered;
    bool busy = true;
    auto sendFn = [&](const uint8_t *p, uint32_t n) -> int {
        if (busy) return QcomGlinkAgain;
        assert(n == 4U);
        delivered.push_back(p[0]);
        return QcomGlinkOk;
    };

    // Enqueue 16 packets while GLINK is busy (QcomGlinkAgain).
    for (uint8_t i = 0U; i < QrtrTxQueue::kSlots; ++i) {
        uint8_t pkt[4]{i, 1U, 2U, 3U};
        assert(q.sendOrQueue(pkt, sizeof(pkt), sendFn) == 0);
    }
    assert(q.count == QrtrTxQueue::kSlots && q.queued == QrtrTxQueue::kSlots && q.dropped == 0U);
    // 17th packet overflows cleanly without corrupting queue.
    uint8_t extra[4]{99U, 0U, 0U, 0U};
    assert(q.sendOrQueue(extra, sizeof(extra), sendFn) == -1);
    assert(q.dropped == 1U);
    // Oversize packet rejected cleanly.
    uint8_t big[513]{};
    assert(q.sendOrQueue(big, sizeof(big), sendFn) == -1);
    assert(q.dropped == 2U);

    // Flush delivers all 16 packets in exact FIFO order.
    busy = false;
    assert(q.flush(sendFn) == QrtrTxQueue::kSlots);
    assert(q.count == 0U && q.flushed == QrtrTxQueue::kSlots && delivered.size() == QrtrTxQueue::kSlots);
    for (uint8_t i = 0U; i < QrtrTxQueue::kSlots; ++i) assert(delivered[i] == i);

    // Channel-down error clears queued packets cleanly.
    busy = true;
    assert(q.sendOrQueue(extra, sizeof(extra), sendFn) == 0);
    assert(q.count == 1U);
    assert(q.flush([](const uint8_t *, uint32_t) -> int { return QcomGlinkNotOpen; }) == 0U);
    assert(q.count == 0U && q.dropped == 3U);
}

// Build a valid minimal sorted GK3SVFS1 pack for end-to-end FrpcSession + slpi_vfs loopback.
std::vector<uint8_t> buildMiniPack(const std::vector<std::pair<const char *, const char *>> &files) {
    const uint32_t n = static_cast<uint32_t>(files.size());
    const uint32_t eOff = gaokun::slpi_vfs::kPackHeaderBytes;
    const uint32_t dOff = (eOff + n * gaokun::slpi_vfs::kPackEntryBytes + 7U) & ~7U;
    std::vector<uint8_t> out(dOff, 0U);
    std::vector<uint32_t> pOff(n), pLen(n), fOff(n), fLen(n);
    for (uint32_t i = 0U; i < n; ++i) {
        pOff[i] = static_cast<uint32_t>(out.size());
        pLen[i] = static_cast<uint32_t>(strlen(files[i].first));
        out.insert(out.end(), files[i].first, files[i].first + pLen[i] + 1U);
    }
    while (out.size() & 7U) out.push_back(0U);
    for (uint32_t i = 0U; i < n; ++i) {
        fLen[i] = static_cast<uint32_t>(strlen(files[i].second));
        if (fLen[i] > 0U) {
            while (out.size() & 7U) out.push_back(0U);
            fOff[i] = static_cast<uint32_t>(out.size());
            out.insert(out.end(), files[i].second, files[i].second + fLen[i]);
        }
    }
    while (out.size() & 7U) out.push_back(0U);
    memcpy(out.data(), "GK3SVFS1", 8U);
    writeLe32(out.data() + 8U, 1U);
    writeLe32(out.data() + 12U, 0U);
    writeLe32(out.data() + 16U, n);
    writeLe32(out.data() + 20U, eOff);
    writeLe32(out.data() + 24U, dOff);
    writeLe32(out.data() + 28U, static_cast<uint32_t>(out.size()));
    for (uint32_t i = 0U; i < n; ++i) {
        uint8_t *ent = out.data() + eOff + i * gaokun::slpi_vfs::kPackEntryBytes;
        writeLe32(ent + 0U, pOff[i]);
        writeLe32(ent + 4U, pLen[i]);
        writeLe32(ent + 8U, fOff[i]);
        writeLe32(ent + 12U, fLen[i]);
    }
    return out;
}

void testFrpcRawDispatchWithRealSlpiVfsPack() {
    auto packBytes = buildMiniPack({
        {"/usr/lib/qcom/adsp/RSCS.bin", "RSCSDATA"},
        {"/vendor/etc/sensors/sns_reg_config", "soc_id=449\n"},
    });
    gaokun::slpi_vfs::Pack pack{};
    assert(pack.mount(packBytes.data(), static_cast<uint32_t>(packBytes.size())));
    gaokun::slpi_vfs::Session vfs{};
    vfs.init(&pack);

    alignas(4096) static uint8_t dma[kFrpcDmaBytes]{};
    static uint8_t inScratch[kFrpcInBufCap]{};
    static uint8_t outEnc[kFrpcOutBufCap]{};
    static uint8_t readScratch[gaokun::slpi_vfs::kMaxReadBytes]{};
    constexpr uint64_t kDmaAddr = 0x110000000ULL;

    FrpcSession frpc{};
    std::vector<FrpcMsg> sent;
    auto sendFn = [&](const void *p, uint32_t len) -> int {
        assert(len == sizeof(FrpcMsg));
        FrpcMsg m{};
        memcpy(&m, p, sizeof(m));
        sent.push_back(m);
        return 0;
    };
    auto reply = [&](uint64_t ctx, int32_t rv) {
        FrpcRsp rsp{ctx, rv, 0U};
        frpc.onRx(reinterpret_cast<const uint8_t *>(&rsp), sizeof(rsp));
    };
    auto rawDispatch = [&](uint32_t hdl, uint32_t sc, const uint8_t *inBuf, uint32_t inLen,
                           uint8_t *outBuf, uint32_t outCap, uint32_t &res, uint32_t &oenc) {
        vfs.dispatchReverse(hdl, sc, inBuf, inLen, outBuf, outCap,
                            readScratch, sizeof(readScratch), res, oenc);
    };

    // Fast-forward handshake to Next2Sent
    assert(frpc.startAttach(dma, kDmaAddr, sizeof(dma), sendFn));
    reply(sent.back().ctx, 0);
    assert(frpc.stepResponseRaw(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, rawDispatch));
    writeLe32(dma + frpc.curOutOff[0] + 0U, 9U);
    writeLe32(dma + frpc.curOutOff[0] + 4U, 0U);
    reply(sent.back().ctx, 0);
    assert(frpc.stepResponseRaw(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, rawDispatch));
    reply(sent.back().ctx, 0);
    assert(frpc.stepResponseRaw(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, rawDispatch));
    reply(sent.back().ctx, 0);
    assert(frpc.stepResponseRaw(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, rawDispatch));
    assert(frpc.stage == FrpcStage::Next2Sent);

    auto invokeRev = [&](uint32_t rctx, uint32_t hdl, uint32_t sc, const std::vector<uint8_t> &frame,
                         uint32_t &outRes, uint32_t &outEncLen, const uint8_t *&outEncPtr) {
        writeLe32(dma + frpc.curOutOff[0] + 0U, rctx);
        writeLe32(dma + frpc.curOutOff[0] + 4U, hdl);
        writeLe32(dma + frpc.curOutOff[0] + 8U, sc);
        writeLe32(dma + frpc.curOutOff[0] + 12U, static_cast<uint32_t>(frame.size()));
        memcpy(dma + frpc.curOutOff[1], frame.data(), frame.size());
        reply(sent.back().ctx, 0);
        assert(frpc.stepResponseRaw(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, rawDispatch));
        const auto *r = reinterpret_cast<const FrpcRemoteBuf *>(dma);
        const uint32_t primOff = static_cast<uint32_t>(r[0].pv - kDmaAddr);
        assert(readLe32(dma + primOff + 0U) == rctx);
        outRes = readLe32(dma + primOff + 4U);
        outEncLen = readLe32(dma + primOff + 8U);
        outEncPtr = (outEncLen > 0U && r[1].pv >= kDmaAddr)
                        ? (dma + static_cast<uint32_t>(r[1].pv - kDmaAddr))
                        : nullptr;
    };

    uint32_t res = 0U, oenc = 0U;
    const uint8_t *op = nullptr;

    // 1. localctl_open("unknown_mod") -> -5 WITH output buffer preserved!
    {
        const char mod[] = "unknown_mod";
        std::vector<uint8_t> hdr(8U, 0U);
        writeLe32(hdr.data() + 0U, static_cast<uint32_t>(sizeof(mod)));
        writeLe32(hdr.data() + 4U, 16U);
        auto frame = buildListenerInFrame({hdr, std::vector<uint8_t>(mod, mod + sizeof(mod))}, {8U, 16U});
        invokeRev(0x10U, kRevHandleLocalCtl, frpcScalars(0U, 2U, 2U), frame, res, oenc, op);
        assert(res == gaokun::slpi_vfs::kAeeENoSuchInterface && oenc > 0U);
        assert(readLe32(op + 8U) == 0U && readLe32(op + 12U) == gaokun::slpi_vfs::kAeeENoSuchInterface);
    }

    // 2. apps_std::fopen with Windows '\r' segments -> fd=1
    uint32_t fd = 0U;
    {
        const char path[] = "/system/vendor/etc/sensors\r/sns_reg_config\r";
        const char mode[] = "rb";
        std::vector<uint8_t> hdr(8U, 0U);
        auto frame = buildListenerInFrame({
            hdr,
            std::vector<uint8_t>(path, path + sizeof(path)),
            std::vector<uint8_t>(mode, mode + sizeof(mode)),
        }, {4U});
        invokeRev(0x11U, kRevHandleAppsStd, frpcScalars(0U, 3U, 1U), frame, res, oenc, op);
        assert(res == kAeeSuccess && oenc >= 12U);
        fd = readLe32(op + 8U);
        assert(fd == 1U && vfs.diag.openOk == 1U);
    }

    // 3. apps_std::fread(fd=1, reqSz=32) -> exact "soc_id=449\n" (11 B, eof=1)
    {
        std::vector<uint8_t> in0(8U, 0U);
        writeLe32(in0.data() + 0U, fd);
        writeLe32(in0.data() + 4U, 32U);
        auto frame = buildListenerInFrame({in0}, {8U, 32U});
        invokeRev(0x12U, kRevHandleAppsStd, frpcScalars(4U, 1U, 2U), frame, res, oenc, op);
        assert(res == kAeeSuccess && vfs.diag.readCnt == 1U);
        assert(readLe32(op + 0U) == 8U);
        assert(readLe32(op + 8U) == 11U && readLe32(op + 12U) == 1U);
        assert(memcmp(op + 24U, "soc_id=449\n", 11U) == 0);
    }

    // 4. apps_std::fwrite -> strictly refused (read-only VFS)
    {
        std::vector<uint8_t> in0(8U, 0U);
        writeLe32(in0.data() + 0U, fd);
        auto frame = buildListenerInFrame({in0, {1U, 2U, 3U}}, {8U});
        invokeRev(0x13U, kRevHandleAppsStd, frpcScalars(5U, 2U, 1U), frame, res, oenc, op);
        assert(res == kAeeEUnsupported && oenc == 0U && vfs.diag.refusedCnt == 1U);
    }

    // 5. apps_std::stat (extended method 31) -> exact 96 B struct with size == 8 ("RSCSDATA")
    {
        const char path[] = "RSCS.bin\r";
        std::vector<uint8_t> hdr(8U, 0U);
        writeLe32(hdr.data() + 0U, 31U);
        writeLe32(hdr.data() + 4U, static_cast<uint32_t>(sizeof(path)));
        auto frame = buildListenerInFrame({hdr, std::vector<uint8_t>(path, path + sizeof(path))}, {96U});
        invokeRev(0x14U, kRevHandleAppsStd, frpcScalars(31U, 2U, 1U), frame, res, oenc, op);
        assert(res == kAeeSuccess && oenc >= 104U && vfs.diag.statCnt == 1U);
        assert(readLe64(op + 8U + 40U) == 8ULL);
    }
}

void testCanReleaseDmaSafety() {
    alignas(4096) static uint8_t dma[kFrpcDmaBytes]{};
    static uint8_t inScratch[kFrpcInBufCap]{};
    static uint8_t outEnc[kFrpcOutBufCap]{};
    constexpr uint64_t kDmaAddr = 0x110000000ULL;
    std::vector<FrpcMsg> sent;
    auto sendFn = [&](const void *p, uint32_t len) -> int {
        FrpcMsg m{};
        memcpy(&m, p, len);
        sent.push_back(m);
        return 0;
    };
    auto noopDispatch = [](uint32_t, uint32_t, const uint8_t *, uint32_t,
                           uint8_t *, uint32_t, uint32_t &res, uint32_t &oenc) {
        res = kAeeEUnsupported; oenc = 0U;
    };

    // Case 1: synchronous INIT_ATTACH error (rv != 0) -> safe to release DMA.
    {
        FrpcSession f{};
        assert(f.startAttach(dma, kDmaAddr, sizeof(dma), sendFn));
        FrpcRsp rsp{sent.back().ctx, -1, 0U};
        f.onRx(reinterpret_cast<const uint8_t *>(&rsp), sizeof(rsp));
        assert(f.stepResponseRaw(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopDispatch));
        assert(f.stage == FrpcStage::Failed && !f.attached && f.canReleaseDma());
    }
    // Case 2: AttachSent timeout -> MUST NOT release DMA (prevents DMA UAF).
    {
        FrpcSession f{};
        assert(f.startAttach(dma, kDmaAddr, sizeof(dma), sendFn));
        f.markTimeout(-60);
        assert(f.stage == FrpcStage::Failed && !f.canReleaseDma());
    }
    // Case 3: Releasing timeout -> MUST NOT release DMA (prevents DMA UAF).
    {
        FrpcSession f{};
        assert(f.startAttach(dma, kDmaAddr, sizeof(dma), sendFn));
        FrpcRsp rsp{sent.back().ctx, 0, 0U};
        f.onRx(reinterpret_cast<const uint8_t *>(&rsp), sizeof(rsp));
        assert(f.stepResponseRaw(dma, kDmaAddr, sizeof(dma), inScratch, outEnc, sendFn, noopDispatch));
        f.abortWithRelease(-60, dma, kDmaAddr, sizeof(dma), sendFn);
        assert(f.stage == FrpcStage::Releasing && !f.canReleaseDma());
        f.markTimeout(-60);
        assert(f.stage == FrpcStage::Failed && !f.canReleaseDma());
    }
}

// Helper to wrap a protobuf client event payload inside a QMI 0x0021 Indication SDU.
std::vector<uint8_t> wrapQmiClientInd(gaokun::slpi_qmi::Suid suid, uint32_t msgId,
                                      const std::vector<uint8_t> &innerPayload) {
    uint8_t suidPb[24]{};
    gaokun::slpi_qmi::PbWriter ws{suidPb, 0U, sizeof(suidPb), false};
    ws.putTag(1U, 1U); ws.putFixed64(suid.lo);
    ws.putTag(2U, 1U); ws.putFixed64(suid.hi);

    uint8_t evPb[160]{};
    gaokun::slpi_qmi::PbWriter we{evPb, 0U, sizeof(evPb), false};
    we.putTag(1U, 5U); we.putFixed32(msgId);
    we.putBytes(3U, innerPayload.data(), static_cast<uint32_t>(innerPayload.size()));

    uint8_t topPb[224]{};
    gaokun::slpi_qmi::PbWriter wt{topPb, 0U, sizeof(topPb), false};
    wt.putBytes(1U, suidPb, ws.pos);
    wt.putBytes(2U, evPb, we.pos);
    assert(!ws.err && !we.err && !wt.err);

    const uint32_t tlvValLen = 2U + wt.pos;
    const uint32_t tlvTotal = 3U + tlvValLen;
    std::vector<uint8_t> sdu(gaokun::slpi_qmi::kQmiHeaderBytes + tlvTotal, 0U);
    sdu[0] = gaokun::slpi_qmi::kQmiTypeInd;
    gaokun::slpi_qmi::wr16(sdu.data() + 1U, 1U);
    gaokun::slpi_qmi::wr16(sdu.data() + 3U, gaokun::slpi_qmi::kQmiMsgRepSmall);
    gaokun::slpi_qmi::wr16(sdu.data() + 5U, static_cast<uint16_t>(tlvTotal));
    sdu[7] = 0x02U;
    gaokun::slpi_qmi::wr16(sdu.data() + 8U, static_cast<uint16_t>(tlvValLen));
    gaokun::slpi_qmi::wr16(sdu.data() + 10U, static_cast<uint16_t>(wt.pos));
    memcpy(sdu.data() + 12U, topPb, wt.pos);
    return sdu;
}

void testSscControllerFullAlsDiscoveryAndSkipBuggy() {
    QrtrRouter qrtr{};
    qrtr.helloReceived = true;
    qrtr.remoteCount = 1U;
    qrtr.remote[0] = {gaokun::slpi_qmi::kSscServiceId, 0U, 9U, 15U};

    SscController ssc{};
    uint8_t sdu[320]{};
    struct SentQmi { uint32_t fromPort; std::vector<uint8_t> bytes; };
    std::vector<SentQmi> tx;
    auto sendQmi = [&](uint32_t fromPort, uint32_t node, uint32_t port,
                       const uint8_t *data, uint32_t len) -> int {
        assert(node == 9U && port == 15U);
        tx.push_back({fromPort, std::vector<uint8_t>(data, data + len)});
        return 0;
    };

    // Tick 1 at t=1000 ms: discovers service 0x190, probes "registry".
    ssc.tick(qrtr, 1000ULL, sdu, sizeof(sdu), sendQmi);
    assert(ssc.stage == 1U && tx.size() == 1U && tx[0].fromPort == kQrtrPortSscCtrl);

    // Feed "registry" SUID event.
    {
        uint8_t pay[64]{};
        gaokun::slpi_qmi::PbWriter w{pay, 0U, sizeof(pay), false};
        w.putBytes(1U, "registry", 8U);
        uint8_t u[24]{};
        gaokun::slpi_qmi::PbWriter wu{u, 0U, sizeof(u), false};
        wu.putTag(1U, 1U); wu.putFixed64(0x1111ULL);
        wu.putTag(2U, 1U); wu.putFixed64(0x2222ULL);
        w.putBytes(2U, u, wu.pos);
        auto ind = wrapQmiClientInd(gaokun::slpi_qmi::kSuidLookup, gaokun::slpi_qmi::kMsgRspSuid,
                                    std::vector<uint8_t>(pay, pay + w.pos));
        ssc.onRx(ind.data(), static_cast<uint32_t>(ind.size()));
        assert(ssc.tracker.regFound == 1U);
    }

    // Tick 2 at t=3100 ms: probes "ambient_light" + passive "rgb".
    ssc.tick(qrtr, 3100ULL, sdu, sizeof(sdu), sendQmi);
    assert(ssc.stage == 1U && tx.size() == 3U && ssc.rgbProbed);

    // Feed "ambient_light" SUID event with buggy ON_CHANGE SUID FIRST, continuous SUID SECOND!
    constexpr gaokun::slpi_qmi::Suid kGoodAls{0x1122334455667788ULL, 0x99AABBCCDDEEFF01ULL};
    {
        uint8_t pay[96]{};
        gaokun::slpi_qmi::PbWriter w{pay, 0U, sizeof(pay), false};
        w.putBytes(1U, "ambient_light", 13U);
        auto pushUid = [&](gaokun::slpi_qmi::Suid u) {
            uint8_t ub[24]{};
            gaokun::slpi_qmi::PbWriter wu{ub, 0U, sizeof(ub), false};
            wu.putTag(1U, 1U); wu.putFixed64(u.lo);
            wu.putTag(2U, 1U); wu.putFixed64(u.hi);
            w.putBytes(2U, ub, wu.pos);
        };
        pushUid(gaokun::slpi_qmi::kBuggyTcs3701Als);
        pushUid(kGoodAls);
        auto ind = wrapQmiClientInd(gaokun::slpi_qmi::kSuidLookup, gaokun::slpi_qmi::kMsgRspSuid,
                                    std::vector<uint8_t>(pay, pay + w.pos));
        ssc.onRx(ind.data(), static_cast<uint32_t>(ind.size()));
        assert(ssc.tracker.canEnableAls() && ssc.tracker.alsSkippedBuggy == 1U);
        assert(ssc.tracker.alsSuid == kGoodAls);
    }

    // Tick 3 at t=3200 ms: sends GetAttributes on kQrtrPortSscAls -> stage 2.
    ssc.tick(qrtr, 3200ULL, sdu, sizeof(sdu), sendQmi);
    assert(ssc.stage == 2U && tx.back().fromPort == kQrtrPortSscAls);

    // Tick 4 at t=6300 ms (> 3000 ms attr timeout fallback): sends EnableContinuous 2 Hz -> stage 3.
    ssc.tick(qrtr, 6300ULL, sdu, sizeof(sdu), sendQmi);
    assert(ssc.stage == 3U && ssc.alsEnabled == 1U && tx.back().fromPort == kQrtrPortSscAls);

    // Feed live ALS measurement: 250.5 lux (0x437a8000) + raw clear 1024.0 (0x44800000), accuracy=3.
    {
        uint8_t pay[32]{};
        gaokun::slpi_qmi::PbWriter w{pay, 0U, sizeof(pay), false};
        w.putTag(1U, 5U); w.putFixed32(0x437A8000U); // 250.5f lux
        w.putTag(1U, 5U); w.putFixed32(0x44800000U); // 1024.0f raw
        w.putTag(2U, 0U); w.putVarint(3U);           // accuracy=3
        auto ind = wrapQmiClientInd(kGoodAls, gaokun::slpi_qmi::kMsgRepMeas,
                                    std::vector<uint8_t>(pay, pay + w.pos));
        ssc.onRx(ind.data(), static_cast<uint32_t>(ind.size()));
        assert(ssc.tracker.alsMeasCnt == 1U);
        assert(ssc.tracker.alsMilliLux == 250500);
        assert(ssc.tracker.alsLux == 250U && ssc.tracker.alsRaw == 1024U);
        assert(ssc.tracker.alsChannelCount == 2U && ssc.tracker.alsChannels[1] == 1024000);
        assert(ssc.tracker.alsStatus == 3U);
    }
}

void testSnapshotFormatter() {
    SlpiSnapshot s{};
    char buf[768]{};
    int n = formatSlpiInfo(s, buf, sizeof(buf));
    assert(n > 0 && strcmp(buf, "GK3SLPI off pre=-1 dis=0") == 0);

    // Worst-case full-width fields must fit comfortably inside the 768 B sysctl buffer.
    s.pre = 0;
    s.phase = 7U;
    s.error = -123;
    s.itemMask = 0x31FU;
    s.slaveBits = 6;
    s.ipccIrqs = 999999U;
    s.glinkVer = 1U;
    s.glinkRx = 99999U;
    s.glinkTx = 99999U;
    s.ipcrtrUp = 1U;
    s.frpcUp = 1U;
    s.qrtrHello = 1U;
    s.qrtrNode = 15U;
    s.qrtrRemCnt = 32U;
    s.servlocReq = 99U;
    s.qrtrQueued = 99U;
    s.qrtrDropped = 0U;
    s.packLoaded = 1U;
    s.packFiles = 35U;
    s.smmuRc = -16;
    s.smmuSlot = 211U;
    s.smmuDiagFlags = 0x7U;
    s.smmuDiagMatches = 1U;
    s.smmuDiagUsers = 0U;
    s.smmuDiagNested = 0U;
    s.smmuDiagAttr = 0x20000U;
    s.smmuDiagAttr2 = 0U;
    s.smmuDiagSmr = 0x80000521U;
    s.smmuDiagS2cr = 0x20000U;
    s.frpcStage = 5;
    s.frpcRel = 1U;
    s.frpcRelRv = -5;
    s.frpcRev = 999U;
    s.vfsOpenOk = 99U;
    s.vfsOpenFail = 99U;
    s.vfsReads = 999U;
    s.vfsRefused = 3U;
    s.sscStage = 3U;
    s.sscPort = 99U;
    s.sscTx = 99U;
    s.sscRsp = 99U;
    s.sscInd = 9999U;
    s.rgbFound = 1U;
    s.alsFound = 1U;
    s.alsSkippedBuggy = 1U;
    s.alsLo = 0x1122334455667788ULL;
    s.alsHi = 0x99AABBCCDDEEFF00ULL;
    s.alsStreamType = 0;
    s.alsEnabled = 1U;
    s.alsMilliLux = 100000000;
    s.alsRawCount = 4U;
    s.alsRaw[0] = 100000000;
    s.alsRaw[1] = 100000000;
    s.alsRaw[2] = 100000000;
    s.alsRaw[3] = 100000000;
    s.alsAcc = 3;
    s.alsSamples = 99999U;
    strlcpy(s.alsName, "tcs3701_ambient_light_012345678", sizeof(s.alsName));
    strlcpy(s.crashText, "SFR Init: wdog or kernel error suspected.", sizeof(s.crashText));
    n = formatSlpiInfo(s, buf, sizeof(buf));
    assert(n > 0 && n < 640);
    assert(strstr(buf, "ph=7") && strstr(buf, "sb1") && strstr(buf, "mlux=100000000") &&
           strstr(buf, "frpc=5/0/rel1/-5/rev999") &&
           strstr(buf, "sv=7/1/0/0/20000/0/80000521/20000") &&
           strstr(buf, "name=[tcs3701_ambient_light_012345678]") &&
           strstr(buf, "suid=1122334455667788:99aabbccddeeff00") &&
           strstr(buf, " hid=") == nullptr);

    // Step 4 HID ALS diagnostic suffix fits comfortably inside 768 B buffer.
    s.hidState = 1U;
    s.hidTx = 42U;
    s.hidCopy = 3U;
    s.hidSetProps = 2U;
    s.hidReportIntervalUs = 250000U;
    s.hidLastLux = 69;
    n = formatSlpiInfo(s, buf, sizeof(buf));
    assert(n > 0 && n < 700);
    assert(strstr(buf, " hid=1/tx42/cp3/sp2/ri250000/l69") != nullptr);
}

} // namespace

int main() {
    testAttachSafetyAndSmp2p();
    testAttachGlinkQrtrServLocLoopback();
    testQrtrResumeTxAndLinkFlap();
    testFrpcHappyPathAndZeroKaslrLeak();
    testInitReleaseOnEveryPreNext2Failure();
    testTimeoutDisjointReleasePageLateReplyAndDmaRetention();
    testQrtrTxQueueOrderingAndBackpressure();
    testFrpcRawDispatchWithRealSlpiVfsPack();
    testCanReleaseDmaSafety();
    testSscControllerFullAlsDiscoveryAndSkipBuggy();
    testSnapshotFormatter();
    std::puts("PASS gaokun_slpi_transport_host");
    return 0;
}
