// SPDX-License-Identifier: BSD-2-Clause-Patent
// Host ASan+UBSan test suite for SC8280XP CDSP0 (remoteproc_nsp0) attach-only
// SMEM/SMP2P/GLINK transport, concurrent 16-slot FastRPC router, disjoint
// 3-window argument packer, PR #135 timeout quarantine, and sysctl formatter.
#include "GaokunCdsp.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

using namespace gaokun::cdsp;

namespace {

void testAttachGateAndSmp2p() {
    constexpr char kSfrInit[] = "SFR Init: wdog or kernel error suspected.";
    // Must require gk-nsp0-pre == 0 AND gk-cdsp != 0 (disabled == 0).
    assert(!mayAttach(-1, 0U, -1, ""));
    assert(!mayAttach(1, 0U, 6, kSfrInit));
    assert(!mayAttach(0, 1U, 6, kSfrInit)); // gk-cdsp=0 disables completely!
    assert(mayAttach(0, 0U, -1, ""));
    assert(mayAttach(0, 0U, 6, kSfrInit));
    assert(!mayAttach(0, 0U, 2, "cdsp fatal crash"));
    assert(!mayAttach(0, 0U, 3, kSfrInit)); // fatal bit 0
    assert(!mayAttach(0, 0U, 8, ""));       // stop-ack bit 3
    assert(!mayAttach(0, 0U, 128, ""));     // stop bit 7

    // SMP2P item 94 atomic snapshot for remote-pid = 5.
    QcomSmp2p peer{};
    uint32_t item[QCOM_SMP2P_ITEM_BYTES / 4U]{};
    qcom_smp2p_init_out(&peer, item, kSmemRemotePid, kHostApps);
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
    // Torn/corrupted count word rejected
    item[3] = UINT32_MAX;
    assert(!snap.load(item, sizeof(item)));
}

void testAttachGlinkLoopbackPreservingCursors() {
    static uint8_t fifoA2C[16384]{}, fifoC2A[16384]{};
    uint32_t dA2C[2]{24U, 24U}, dC2A[2]{16U, 16U}; // non-zero cursors!
    QcomGlink apps{}, cdsp{};
    auto noopKick = [](void *) {};

    assert(attachGlink(apps, {&dA2C[1], &dA2C[0], fifoA2C, sizeof(fifoA2C)},
                             {&dC2A[1], &dC2A[0], fifoC2A, sizeof(fifoC2A)}, noopKick));
    assert(dA2C[0] == 24U && dA2C[1] == 24U && dC2A[0] == 16U && dC2A[1] == 16U);

    assert(attachGlink(cdsp, {&dC2A[1], &dC2A[0], fifoC2A, sizeof(fifoC2A)},
                             {&dA2C[1], &dA2C[0], fifoA2C, sizeof(fifoA2C)}, noopKick));

    static uint8_t appsBuf[kFrpcIntentSize * kFrpcIntentCount]{};
    static uint8_t cdspBuf[kFrpcIntentSize * kFrpcIntentCount]{};
    bool appsUp = false, cdspUp = false;
    uint32_t cdspRxCount = 0U, appsRxCount = 0U;
    FrpcMsg lastReq{};
    FrpcRsp lastRsp{};

    struct PeerCtx {
        bool *up;
        uint32_t *rxCnt;
        FrpcMsg *req;
    } peerCtx{&cdspUp, &cdspRxCount, &lastReq};
    struct HostCtx {
        bool *up;
        uint32_t *rxCnt;
        FrpcRsp *rsp;
    } hostCtx{&appsUp, &appsRxCount, &lastRsp};

    QcomGlinkClient appsCli{
        [](void *c, QcomGlinkChannel *, int up) { *static_cast<HostCtx *>(c)->up = (up != 0); },
        [](void *c, QcomGlinkChannel *, const uint8_t *d, uint32_t n) {
            auto *hc = static_cast<HostCtx *>(c);
            assert(n == sizeof(FrpcRsp));
            memcpy(hc->rsp, d, sizeof(FrpcRsp));
            ++(*hc->rxCnt);
        },
    };
    QcomGlinkClient cdspCli{
        [](void *c, QcomGlinkChannel *, int up) { *static_cast<PeerCtx *>(c)->up = (up != 0); },
        [](void *c, QcomGlinkChannel *, const uint8_t *d, uint32_t n) {
            auto *pc = static_cast<PeerCtx *>(c);
            assert(n == sizeof(FrpcMsg));
            memcpy(pc->req, d, sizeof(FrpcMsg));
            ++(*pc->rxCnt);
        },
    };

    QcomGlinkChannel *aCh = qcom_glink_channel(&apps, kGlinkChannel, kFrpcIntentSize, kFrpcIntentCount, appsBuf, &appsCli, &hostCtx, 0);
    QcomGlinkChannel *cCh = qcom_glink_channel(&cdsp, kGlinkChannel, kFrpcIntentSize, kFrpcIntentCount, cdspBuf, &cdspCli, &peerCtx, 1);
    assert(aCh && cCh);

    for (unsigned step = 0U; step < 32U && (!appsUp || !cdspUp); ++step) {
        assert(qcom_glink_poll(&apps) >= 0);
        assert(qcom_glink_poll(&cdsp) >= 0);
    }
    assert(appsUp && cdspUp);

    // Send a 40 B FrpcMsg over "fastrpcglink-apps-dsp" and receive a 16 B FrpcRsp back.
    FrpcMsg msg{0, 200, 0x00010100ULL, kFrpcHandleInit, frpcScalars(kFrpcRmidAttach, 1U, 0U),
                0x0000000110000000ULL, 4096ULL};
    assert(qcom_glink_send(&apps, aCh, &msg, sizeof(msg)) == QcomGlinkOk);
    for (unsigned step = 0U; step < 16U && cdspRxCount == 0U; ++step) {
        assert(qcom_glink_poll(&cdsp) >= 0);
        assert(qcom_glink_poll(&apps) >= 0);
    }
    assert(cdspRxCount == 1U && lastReq.ctx == msg.ctx && lastReq.addr == msg.addr);

    FrpcRsp rsp{msg.ctx, 0, 0U};
    assert(qcom_glink_send(&cdsp, cCh, &rsp, sizeof(rsp)) == QcomGlinkOk);
    for (unsigned step = 0U; step < 16U && appsRxCount == 0U; ++step) {
        assert(qcom_glink_poll(&apps) >= 0);
        assert(qcom_glink_poll(&cdsp) >= 0);
    }
    assert(appsRxCount == 1U && lastRsp.ctx == msg.ctx && lastRsp.retval == 0);
}

void testConcurrentFrpcRouterAndStaleSeqGuard() {
    FrpcRouter router{};
    router.reset();

    // Allocate all 16 concurrent slots (17th returns 0).
    uint64_t ctxs[FrpcRouter::kMaxSlots]{};
    uint32_t ids[FrpcRouter::kMaxSlots]{};
    for (uint32_t i = 0U; i < FrpcRouter::kMaxSlots; ++i) {
        ids[i] = router.allocSlot(i & 1U, ctxs[i]);
        assert(ids[i] == i + 1U);
        assert(((ctxs[i] >> 8) & 0xFFU) == ids[i]);
        assert((ctxs[i] & 0xFFU) == (i & 1U));
        assert((ctxs[i] >> 16) >= 1ULL);
    }
    uint64_t overflowCtx = 0ULL;
    assert(router.allocSlot(kPdUser, overflowCtx) == 0U);

    // PD-exit sentinel 0xABCDABCD must be ignored without waking any slot!
    uint8_t raw[16]{};
    writeLe32(raw + 0, static_cast<uint32_t>(kFrpcPdNotifyCtx & 0xFFFFFFFFULL));
    writeLe32(raw + 4, static_cast<uint32_t>(kFrpcPdNotifyCtx >> 32));
    writeLe32(raw + 8, 0U);
    assert(router.onRx(raw, 16U) == 0U && router.pdNotifyCnt == 1U);

    // Out-of-order completion: complete slot 8 (ListenerNext) and slot 3 (Invoke).
    auto feedRsp = [&](uint64_t ctx, int32_t rv) -> uint32_t {
        uint8_t buf[16]{};
        writeLe32(buf + 0, static_cast<uint32_t>(ctx & 0xFFFFFFFFULL));
        writeLe32(buf + 4, static_cast<uint32_t>(ctx >> 32));
        writeLe32(buf + 8, static_cast<uint32_t>(rv));
        return router.onRx(buf, sizeof(buf));
    };
    assert(feedRsp(ctxs[7], 0) == 8U && router.slots[7].done && router.slots[7].retval == 0);
    assert(feedRsp(ctxs[2], -5) == 3U && router.slots[2].done && router.slots[2].retval == -5);
    // Duplicate reply for already-done slot 3 must be dropped as stray!
    assert(feedRsp(ctxs[2], 0) == 0U && router.strayCnt == 1U);

    // CRITICAL STALE-SEQ GUARD: simulate timeout releasing slot 1 (oldCtx),
    // recycling slot 1 for a new call (newCtx), then receiving a late reply
    // for oldCtx — MUST BE DROPPED so it NEVER wakes the new call!
    const uint64_t oldCtx = ctxs[0];
    router.releaseSlot(1U);
    uint64_t newCtx = 0ULL;
    assert(router.allocSlot(kPdUser, newCtx) == 1U);
    assert(newCtx != oldCtx && (newCtx >> 16) > (oldCtx >> 16));
    assert(feedRsp(oldCtx, 0) == 0U && !router.slots[0].done);
    assert(feedRsp(newCtx, 42) == 1U && router.slots[0].done && router.slots[0].retval == 42);

    // Short / malformed RX dropped safely
    assert(router.onRx(raw, 8U) == 0U);
    assert(router.onRx(nullptr, 16U) == 0U);

    // TX ring FIFO + backpressure bound
    for (uint32_t i = 0U; i < FrpcRouter::kTxCap; ++i) {
        FrpcMsg m{};
        m.ctx = i + 1ULL;
        assert(router.enqueueTx(m));
    }
    FrpcMsg extra{};
    assert(!router.enqueueTx(extra) && router.txDropped == 1U);
    FrpcMsg peeked{};
    assert(router.peekTx(peeked) && peeked.ctx == 1ULL);
    router.popTx();
    assert(router.peekTx(peeked) && peeked.ctx == 2ULL);

    // abortAll wakes remaining active waiters and clears TX queue
    router.abortAll(-5);
    assert(router.slots[4].done && router.slots[4].retval == -5);
    assert(router.txCount == 0U);
}

void testDisjoint3WindowPackAndAdversarialBounds() {
    std::vector<uint8_t> scratch(kFrpcScratchBytes, 0xAAU);
    constexpr uint32_t kCbReg = 2U;
    constexpr uint64_t kScratchDsp = (uint64_t(kCbReg) << 32) | 0x10000000ULL;
    constexpr uint64_t kExtBufDsp  = (uint64_t(kCbReg) << 32) | 0x20000000ULL;
    constexpr uint32_t kExtBufLen  = 65536U;

    // 1. Pack forward Invoke into Window 0 (mixed inline + zero-copy external + DMA handle)
    const uint8_t in0[12] = {1,2,3,4,5,6,7,8,9,10,11,12};
    FrpcArgSpec fwdSpecs[4]{};
    fwdSpecs[0].inlineIn = in0;
    fwdSpecs[0].len = 12U;
    fwdSpecs[1].external = true;
    fwdSpecs[1].extHandle = 7U;
    fwdSpecs[1].extOffset = 4096U;
    fwdSpecs[1].extDspAddr = kExtBufDsp;
    fwdSpecs[1].extMappedLen = kExtBufLen;
    fwdSpecs[1].len = 8192U;
    fwdSpecs[2].len = 32U; // inline output
    fwdSpecs[3].external = true;
    fwdSpecs[3].extHandle = 9U;
    fwdSpecs[3].extOffset = 0U;
    fwdSpecs[3].extDspAddr = kExtBufDsp;
    fwdSpecs[3].extMappedLen = kExtBufLen;
    fwdSpecs[3].len = 16384U; // DMA handle arg

    FrpcMsg fwdMsg{};
    FrpcPackedLayout fwdLay{};
    const uint32_t fwdSc = frpcScalars(2U, 2U, 1U, 1U, 0U);
    assert(packInvoke(scratch.data() + kFrpcFwdOff, kScratchDsp + kFrpcFwdOff, kFrpcFwdBytes,
                      201, 201, false, 0x00010101ULL, 25U, fwdSc, fwdSpecs, 4U, fwdMsg, fwdLay));
    assert(fwdMsg.addr == kScratchDsp);
    assert(fwdMsg.size <= kFrpcFwdBytes && (fwdMsg.size & 4095U) == 0U);
    assert(fwdLay.outExternal[0] == false && fwdLay.outLen[0] == 32U && fwdLay.outOff[0] >= kFrpcAlign);

    // Verify rpra[0].pv uses DSP IOVA (ZERO host pointer / KASLR leak!) and rpra[1].pv is zero-copy external IOVA!
    const auto *rpra = reinterpret_cast<const FrpcRemoteArg *>(scratch.data() + kFrpcFwdOff);
    assert((rpra[0].buf.pv >> 32) == kCbReg);
    assert(rpra[0].buf.pv >= kScratchDsp && rpra[0].buf.pv < kScratchDsp + kFrpcFwdBytes);
    assert(rpra[1].buf.pv == kExtBufDsp + 4096ULL);
    assert(rpra[3].dma.fd == 9 && rpra[3].dma.len == 16384U);

    // 2. Pack concurrent ListenerNext into Window 1 -> verify Window 0 untouched!
    std::vector<uint8_t> snapWin0(scratch.begin(), scratch.begin() + kFrpcFwdBytes);
    uint8_t primIn[16]{};
    FrpcArgSpec lstSpecs[4]{};
    lstSpecs[0].inlineIn = primIn;
    lstSpecs[0].len = 16U;
    lstSpecs[1].len = 0U;
    lstSpecs[2].len = 16U;
    lstSpecs[3].external = true;
    lstSpecs[3].extHandle = 3U;
    lstSpecs[3].extOffset = 0U;
    lstSpecs[3].extDspAddr = kExtBufDsp;
    lstSpecs[3].extMappedLen = kExtBufLen;
    lstSpecs[3].len = kFrpcMaxListenerCap;

    FrpcMsg lstMsg{};
    FrpcPackedLayout lstLay{};
    assert(packInvoke(scratch.data() + kFrpcLstOff, kScratchDsp + kFrpcLstOff, kFrpcLstBytes,
                      201, 201, false, 0x00020201ULL, kFrpcHandleListener,
                      frpcScalars(kFrpcMidNext2, 2U, 2U), lstSpecs, 4U, lstMsg, lstLay));
    assert(lstMsg.addr == kScratchDsp + kFrpcLstOff);
    assert(memcmp(scratch.data(), snapWin0.data(), kFrpcFwdBytes) == 0);

    // 3. Pack FASTRPC_RMID_INIT_RELEASE into disjoint Window 2 (top 4 KiB page) ->
    //    verify BOTH Window 0 AND Window 1 are byte-for-byte UNTOUCHED!
    std::vector<uint8_t> snapLower(scratch.begin(), scratch.begin() + kFrpcRelOff);
    FrpcMsg relMsg{};
    assert(packInitRelease(scratch.data(), kScratchDsp, kFrpcScratchBytes, 201, 0x00030301ULL, relMsg));
    assert(relMsg.addr == kScratchDsp + kFrpcRelOff);
    assert(relMsg.size == kFrpcRelBytes);
    assert(relMsg.client_id == 0 && relMsg.tid == 201); // kernel invoke!
    assert(relMsg.handle == kFrpcHandleInit && relMsg.sc == frpcScalars(kFrpcRmidRelease, 1U, 0U));
    assert(memcmp(scratch.data(), snapLower.data(), kFrpcRelOff) == 0);

    // 4. Adversarial bounds / overflow / forbidden cb_reg checks:
    FrpcMsg badMsg{};
    FrpcPackedLayout badLay{};
    // Forbidden cb_reg = 9 on scratch window
    assert(!packInvoke(scratch.data(), (9ULL << 32) | 0x10000000ULL, kFrpcFwdBytes,
                       201, 201, false, 1ULL, 25U, frpcScalars(0U, 0U, 0U), nullptr, 0U, badMsg, badLay));
    // Scratch window crossing 0xf0000000 ceiling
    assert(!packInvoke(scratch.data(), (1ULL << 32) | 0xefff8000ULL, kFrpcFwdBytes,
                       201, 201, false, 1ULL, 25U, frpcScalars(0U, 0U, 0U), nullptr, 0U, badMsg, badLay));
    // External arg cb_reg mismatch
    FrpcArgSpec mismatch{};
    mismatch.external = true;
    mismatch.extDspAddr = (3ULL << 32) | 0x20000000ULL; // cb_reg=3 != scratch cb_reg=2!
    mismatch.extMappedLen = 65536U;
    mismatch.len = 4096U;
    assert(!packInvoke(scratch.data(), kScratchDsp, kFrpcFwdBytes,
                       201, 201, false, 1ULL, 25U, frpcScalars(0U, 1U, 0U), &mismatch, 1U, badMsg, badLay));
    // External arg offset + len wraparound (uint32_t overflow attempt!)
    FrpcArgSpec wrap{};
    wrap.external = true;
    wrap.extDspAddr = kExtBufDsp;
    wrap.extMappedLen = 65536U;
    wrap.extOffset = 65536U;
    wrap.len = 0xFFFFFFFFU;
    assert(!packInvoke(scratch.data(), kScratchDsp, kFrpcFwdBytes,
                       201, 201, false, 1ULL, 25U, frpcScalars(0U, 1U, 0U), &wrap, 1U, badMsg, badLay));
    // Too many scalars (> 16)
    assert(!packInvoke(scratch.data(), kScratchDsp, kFrpcFwdBytes,
                       201, 201, false, 1ULL, 25U, frpcScalars(0U, 17U, 0U), nullptr, 17U, badMsg, badLay));
    // computeUserPdInitMemBytes overflow & rounding checks
    assert(computeUserPdInitMemBytes(0U) == 2U * 1024U * 1024U);
    assert(computeUserPdInitMemBytes(512U * 1024U) == 2U * 1024U * 1024U);
    assert(computeUserPdInitMemBytes(600U * 1024U) == 3U * 1024U * 1024U);
    assert(computeUserPdInitMemBytes(kFrpcInitFileLenMax) == 8U * 1024U * 1024U);
    assert(computeUserPdInitMemBytes(kFrpcInitFileLenMax + 1U) == 0U);
    assert(computeUserPdInitMemBytes(UINT32_MAX) == 0U);
    assert(computeUserPdInitMemAlign(2U * 1024U * 1024U) == 2U * 1024U * 1024U);
    assert(computeUserPdInitMemAlign(3U * 1024U * 1024U) == 4U * 1024U * 1024U);
    assert(computeUserPdInitMemAlign(4U * 1024U * 1024U) == 4U * 1024U * 1024U);
    assert(computeUserPdInitMemAlign(5U * 1024U * 1024U) == 8U * 1024U * 1024U);
    assert(computeUserPdInitMemAlign(8U * 1024U * 1024U) == 8U * 1024U * 1024U);
    assert(computeMmapAlign(16U * 1024U) == 16U * 1024U);
    assert(computeMmapAlign(64U * 1024U) == 64U * 1024U);
    assert(computeMmapAlign(100U * 1024U) == 128U * 1024U);
    assert(computeMmapAlign(1024U * 1024U) == 1024U * 1024U);
    assert(computeMmapAlign(32U * 1024U * 1024U) == 16U * 1024U * 1024U);

    // 5. Verify Window-1 FASTRPC_RMID_INIT_MMAP (2-in 1-out, num=16) &
    //    FASTRPC_RMID_INIT_MUNMAP (1-in 0-out) wire packing leaves Window 0 & Window 2 intact!
    std::vector<uint8_t> snapW0BeforeMmap(scratch.begin(), scratch.begin() + kFrpcFwdBytes);
    std::vector<uint8_t> snapW2BeforeMmap(scratch.begin() + kFrpcRelOff, scratch.end());
    FrpcMmapReqMsg mmapReq{};
    mmapReq.client_id = 201;
    mmapReq.flags = GAOKUN_CDSP_MMAP_ADD_PAGES;
    mmapReq.vaddr = 0ULL;
    mmapReq.num = static_cast<int32_t>(sizeof(FrpcPhyPage));
    mmapReq.pad0 = 0U;
    FrpcPhyPage mmapPage{kExtBufDsp, 4096ULL};
    FrpcArgSpec mmapSpecs[3]{};
    mmapSpecs[0].inlineIn = reinterpret_cast<const uint8_t *>(&mmapReq);
    mmapSpecs[0].len = sizeof(mmapReq);
    mmapSpecs[1].inlineIn = reinterpret_cast<const uint8_t *>(&mmapPage);
    mmapSpecs[1].len = sizeof(mmapPage);
    mmapSpecs[2].len = sizeof(FrpcMmapRspMsg);
    FrpcMsg mmapMsg{};
    FrpcPackedLayout mmapLay{};
    assert(packInvoke(scratch.data() + kFrpcLstOff, kScratchDsp + kFrpcLstOff, kFrpcLstBytes,
                      201, 201 + kFrpcListenerTidOff, true, 0x00040401ULL,
                      kFrpcHandleInit, frpcScalars(kFrpcRmidMmap, 2U, 1U),
                      mmapSpecs, 3U, mmapMsg, mmapLay));
    assert(mmapMsg.client_id == 0 && mmapMsg.tid == 201 + kFrpcListenerTidOff);
    assert(mmapMsg.handle == kFrpcHandleInit && mmapMsg.sc == frpcScalars(4U, 2U, 1U));
    assert(mmapMsg.addr == kScratchDsp + kFrpcLstOff && mmapMsg.size == kFrpcPageSize);
    assert(mmapLay.outLen[0] == sizeof(FrpcMmapRspMsg) && !mmapLay.outExternal[0]);
    const auto *mmapRpra = reinterpret_cast<const FrpcRemoteArg *>(scratch.data() + kFrpcLstOff);
    assert(mmapRpra[0].buf.len == 24U && mmapRpra[1].buf.len == 16U && mmapRpra[2].buf.len == 8U);
    const uint32_t mmapIn0Off = static_cast<uint32_t>(mmapRpra[0].buf.pv - (kScratchDsp + kFrpcLstOff));
    const uint32_t mmapIn1Off = static_cast<uint32_t>(mmapRpra[1].buf.pv - (kScratchDsp + kFrpcLstOff));
    FrpcMmapReqMsg decodedMmap{};
    FrpcPhyPage decodedPage{};
    memcpy(&decodedMmap, scratch.data() + kFrpcLstOff + mmapIn0Off, sizeof(decodedMmap));
    memcpy(&decodedPage, scratch.data() + kFrpcLstOff + mmapIn1Off, sizeof(decodedPage));
    assert(decodedMmap.client_id == 201 && decodedMmap.flags == 0x1000U && decodedMmap.num == 16);
    assert(decodedPage.addr == kExtBufDsp && decodedPage.size == 4096ULL);
    assert(memcmp(scratch.data(), snapW0BeforeMmap.data(), kFrpcFwdBytes) == 0);
    assert(memcmp(scratch.data() + kFrpcRelOff, snapW2BeforeMmap.data(), kFrpcRelBytes) == 0);

    FrpcMunmapReqMsg munmapReq{};
    munmapReq.client_id = 201;
    munmapReq.pad0 = 0U;
    munmapReq.vaddr = 0x80001000ULL;
    munmapReq.size = 4096ULL;
    FrpcArgSpec munmapSpec{};
    munmapSpec.inlineIn = reinterpret_cast<const uint8_t *>(&munmapReq);
    munmapSpec.len = sizeof(munmapReq);
    FrpcMsg munmapMsg{};
    FrpcPackedLayout munmapLay{};
    assert(packInvoke(scratch.data() + kFrpcLstOff, kScratchDsp + kFrpcLstOff, kFrpcLstBytes,
                      201, 201 + kFrpcListenerTidOff, true, 0x00050501ULL,
                      kFrpcHandleInit, frpcScalars(kFrpcRmidMunmap, 1U, 0U),
                      &munmapSpec, 1U, munmapMsg, munmapLay));
    assert(munmapMsg.client_id == 0 && munmapMsg.tid == 201 + kFrpcListenerTidOff);
    assert(munmapMsg.handle == kFrpcHandleInit && munmapMsg.sc == frpcScalars(5U, 1U, 0U));
    assert(munmapMsg.addr == kScratchDsp + kFrpcLstOff && munmapMsg.size == kFrpcPageSize);
    const auto *munmapRpra = reinterpret_cast<const FrpcRemoteArg *>(scratch.data() + kFrpcLstOff);
    assert(munmapRpra[0].buf.len == 24U);
    const uint32_t munmapIn0Off = static_cast<uint32_t>(munmapRpra[0].buf.pv - (kScratchDsp + kFrpcLstOff));
    FrpcMunmapReqMsg decodedMunmap{};
    memcpy(&decodedMunmap, scratch.data() + kFrpcLstOff + munmapIn0Off, sizeof(decodedMunmap));
    assert(decodedMunmap.client_id == 201 && decodedMunmap.vaddr == 0x80001000ULL && decodedMunmap.size == 4096ULL);
    assert(memcmp(scratch.data(), snapW0BeforeMmap.data(), kFrpcFwdBytes) == 0);
    assert(memcmp(scratch.data() + kFrpcRelOff, snapW2BeforeMmap.data(), kFrpcRelBytes) == 0);
}

void testSessionDmaGuardAndSysctlFormatter() {
    // PR #135 strict release guard vs active-session health predicate
    SessionDmaGuard g{};
    assert(g.isHealthy());
    assert(g.canReleaseDma()); // unattached, no timeout, no poison
    g.attached = true;
    // While attached & healthy: active ops (AllocDma/ImportIOSurface/UnmapBuf/Invoke/ListenerNext)
    // MUST be permitted (isHealthy() == true), while bank/session teardown MUST wait for INIT_RELEASE!
    assert(g.isHealthy());
    assert(!g.canReleaseDma()); // attached but not released
    g.released = true;
    g.releaseRv = -5;
    assert(g.isHealthy());
    assert(!g.canReleaseDma()); // release returned non-zero rv!
    g.releaseRv = 0;
    assert(g.isHealthy());
    assert(g.canReleaseDma());  // clean release rv == 0!
    g.timedOut = true;
    assert(!g.isHealthy());     // ANY prior timeout permanently fails active ops too!
    assert(!g.canReleaseDma()); // ANY prior timeout permanently blocks DMA free!
    g.timedOut = false;
    g.smmuPoison = true;
    assert(!g.isHealthy());     // SMMU poison permanently fails active ops!
    assert(!g.canReleaseDma()); // SMMU poison permanently blocks DMA free!

    // Sysctl & ABI info formatting
    char buf[768]{};
    CdspSnapshot off{};
    off.pre = -1;
    off.disabled = 0U;
    assert(formatCdspInfo(off, buf, sizeof(buf)) > 0);
    assert(strcmp(buf, "GK3CDSP off pre=-1 dis=0") == 0);

    CdspSnapshot live{};
    live.pre = 0;
    live.phase = 4U;
    live.smp2pReady = 1U;
    live.glinkUp = 1U;
    live.servicePublished = 1U;
    live.lastProbe = 3U;
    live.itemMask = 0x31fU;
    live.slaveBits = 6;
    live.cbReg = 1U;
    live.smmuBank = 105U;
    live.smmuSlot = 210U;
    live.sid = 0x3181U;
    live.smmuFault = 0x408U;
    live.smmuFar = 0x10400000ULL;
    live.smmuFsynr0 = 0x40U;
    live.smmuGfsr = 0x2U;
    live.lastRxCtx = 0x10101ULL;
    live.lastRxRv = -5;
    live.pdUnsigned = 1U;
    live.dspArchVer = 0x68U;
    live.dspHvx128 = 1U;
    live.dspVtcmPage = 256U;
    live.dspVtcmCount = 1U;
    live.dspUnsignedCap = 1U;
    live.dspHmxDepth = 1U;
    live.invokeCount = 123456789ULL;
    live.invokeErrCount = 0ULL;
    live.mappedBytes = 4194304ULL;
    live.iosurfaceHits = 999ULL;
    const int n = formatCdspInfo(live, buf, sizeof(buf));
    assert(n > 0 && static_cast<size_t>(n) <= sizeof(buf));
    assert(strstr(buf, "up=1 glink=1") != nullptr);
    assert(strstr(buf, "arch=68 hvx=1 vtcm=256x1") != nullptr);
    assert(strstr(buf, "fsr408/far10400000/syn40/gfsr2") != nullptr);
    assert(strstr(buf, "rx=10101/-5") != nullptr);

    gaokun_cdsp_info_t abi{};
    fillCdspAbiInfo(live, abi);
    assert(abi.abi_version == GAOKUN_CDSP_ABI_VERSION);
    assert(abi.stage == 4U && abi.smp2p_ready == 1U && abi.glink_up == 1U);
    assert(abi.cb_reg == 1U && abi.smmu_cb_idx == 105U && abi.sid == 0x3181U);
    assert(abi.pd_unsigned == 1U && abi.invoke_count == 123456789ULL && abi.iosurface_hits == 999ULL);
}

} // namespace

int main() {
    testAttachGateAndSmp2p();
    testAttachGlinkLoopbackPreservingCursors();
    testConcurrentFrpcRouterAndStaleSeqGuard();
    testDisjoint3WindowPackAndAdversarialBounds();
    testSessionDmaGuardAndSysctlFormatter();
    std::puts("PASS gaokun_cdsp_transport_host (attach gate, SMP2P pid=5, GLINK loopback, 16-slot FrpcRouter stale-seq, 3-window disjoint release, overflow bounds)");
    return 0;
}
