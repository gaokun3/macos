// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/native/GaokunWifiMhi.h"

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vector>

using namespace gaokun::wifi::mhi;

struct FakeBar0 {
    uint32_t mem[0x1000 / 4]{};
    int writeCount = 0;
    int pollCount = 0;
    bool succeedOnPoll = true;

    uint32_t read32(uint32_t off) {
        assert((off & 3U) == 0U && off < sizeof(mem));
        // Simulate BHI completion after 2 status polls once IMGTXDB was rung.
        if (off == 0x200U + kBhiStatus && writeCount > 0) {
            ++pollCount;
            if (pollCount >= 2) {
                return succeedOnPoll ? (kBhiStatusSuccess << kBhiStatusShift)
                                     : (kBhiStatusError << kBhiStatusShift);
            }
        }
        return mem[off / 4U];
    }

    void write32(uint32_t off, uint32_t val) {
        assert((off & 3U) == 0U && off < sizeof(mem));
        mem[off / 4U] = val;
        ++writeCount;
    }
};

static void initValidBar0(FakeBar0 &bar) {
    bar.mem[kRegMhiCfg / 4U] = (2U << 24) | (6U << 16) | (4U << 8) | 12U;
    bar.mem[kRegChDbOff / 4U] = 0x800U;
    bar.mem[kRegErDbOff / 4U] = 0x900U;
    bar.mem[kRegBhiOffset / 4U] = 0x200U;
    bar.mem[kRegBhieOffset / 4U] = 0x300U;
    bar.mem[kRegMhiStatus / 4U] = (1U << kMhiStatusStateShift) | kMhiStatusReadyBit;
    bar.mem[(0x200U + kBhiExecEnv) / 4U] = EePbl;
    bar.mem[(0x200U + kBhiStatus) / 4U] = 0U;
    bar.mem[(0x200U + kBhiSerialNum) / 4U] = 0x12345678U;
    bar.mem[(0x300U + kBhieMsmSocId) / 4U] = 0x00100106U;
}

static void testReadOnlyProbeAndLinkDown() {
    FakeBar0 bar;
    initValidBar0(bar);

    MhiSnapshot snap{};
    auto st = probeMhiReadOnly(sizeof(bar.mem), [&](uint32_t off) { return bar.read32(off); }, &snap);
    assert(st == ProbeOk);
    assert(bar.writeCount == 0);
    assert(snap.numChannels() == 12U && snap.numEventRings() == 6U);
    assert(snap.isReady() && !snap.isSysErr() && snap.isInPbl());
    assert(snap.mappedBytes == sizeof(bar.mem) && snap.socId == 0x00100106U);

    // Link down (0xFFFFFFFF) must fail cleanly.
    bar.mem[kRegMhiCfg / 4U] = 0xFFFFFFFFU;
    assert(probeMhiReadOnly(sizeof(bar.mem), [&](uint32_t off) { return bar.read32(off); }, &snap) ==
           ProbeLinkDown);

    // SYSERR reported clearly.
    initValidBar0(bar);
    bar.mem[kRegMhiStatus / 4U] |= kMhiStatusSysErrBit;
    assert(probeMhiReadOnly(sizeof(bar.mem), [&](uint32_t off) { return bar.read32(off); }, &snap) ==
           ProbeSysErr);
}

static void testBhiGatesAndTransfer() {
    FakeBar0 bar;
    initValidBar0(bar);
    MhiSnapshot snap{};
    assert(probeMhiReadOnly(sizeof(bar.mem), [&](uint32_t off) { return bar.read32(off); }, &snap) ==
           ProbeOk);

    auto r = [&](uint32_t off) { return bar.read32(off); };
    auto w = [&](uint32_t off, uint32_t val) { bar.write32(off, val); };

    // Safety gates: SMMU not attached, BME off, and >4 GiB IOVA must ALL be blocked with 0 writes.
    assert(loadBhiImage(snap, {false, true, kWifiIovaBase, kWifiIovaLimit},
                        kWifiIovaBase, 4096U, 1U, 10U, r, w) == BhiBlockedSmmuNotAttached);
    assert(loadBhiImage(snap, {true, false, kWifiIovaBase, kWifiIovaLimit},
                        kWifiIovaBase, 4096U, 1U, 10U, r, w) == BhiBlockedBmeOff);
    assert(loadBhiImage(snap, {true, true, kWifiIovaBase, 0x100000004ULL},
                        kWifiIovaBase, 4096U, 1U, 10U, r, w) == BhiInvalidIovaWindow);
    assert(loadBhiImage(snap, {true, true, kWifiIovaBase, kWifiIovaLimit},
                        0x90000000ULL, 4096U, 1U, 10U, r, w) == BhiInvalidIovaWindow);
    assert(bar.writeCount == 0);

    const BhiTransferGate gate{true,true,kWifiIovaBase,kWifiIovaLimit};
    for (uint64_t invalid : {kWifiIovaLimit, kWifiIovaLimit+4096U,
                             kWifiIovaLimit-4095U, uint64_t(0x100000000ULL),uint64_t(UINT64_MAX)})
        assert(loadBhiImage(snap,gate,invalid,4096U,1U,10U,r,w)==BhiInvalidIovaWindow);
    assert(loadBhiImage({},gate,kWifiIovaBase,4096U,1U,10U,r,w)==BhiInvalidProbe);
    assert(loadBhiImage(snap,gate,kWifiIovaBase,4096U,1U,0U,r,w)==BhiInvalidProbe);
    bar.mem[kRegBhiOffset/4U]=0x400;
    assert(loadBhiImage(snap,gate,kWifiIovaBase,4096U,1U,10U,r,w)==BhiInvalidProbe);
    initValidBar0(bar);
    assert(bar.writeCount==0);
    // Valid BHI transfer within W2 32-bit IOVA window succeeds.
    uint32_t finalStatus = 0U;
    BhiTransferGate validGate{true, true, kWifiIovaBase, kWifiIovaLimit};
    assert(loadBhiImage(snap, validGate, kWifiIovaBase + 0x1000ULL, 65536U, 7U, 10U, r, w,
                        &finalStatus) == BhiOk);
    assert(bar.mem[(0x200U + kBhiImgAddrHigh) / 4U] == 0U);
    assert(bar.mem[(0x200U + kBhiImgAddrLow) / 4U] == 0xA0001000U);
    assert(bar.mem[(0x200U + kBhiImgSize) / 4U] == 65536U);
    assert(bar.mem[(0x200U + kBhiImgTxDb) / 4U] == 7U);
    assert(((finalStatus >> kBhiStatusShift) & kBhiStatusMask) == kBhiStatusSuccess);

    // Device error status propagates cleanly.
    FakeBar0 errBar;
    initValidBar0(errBar);
    errBar.succeedOnPoll = false;
    assert(loadBhiImage(snap, validGate, kWifiIovaBase, 4096U, 2U, 10U,
                        [&](uint32_t off) { return errBar.read32(off); },
                        [&](uint32_t off, uint32_t val) { errBar.write32(off, val); }) ==
           BhiDeviceError);
}

static void appendLe32(std::vector<uint8_t> &buf, uint32_t v) {
    buf.push_back(static_cast<uint8_t>(v & 0xFFU));
    buf.push_back(static_cast<uint8_t>((v >> 8) & 0xFFU));
    buf.push_back(static_cast<uint8_t>((v >> 16) & 0xFFU));
    buf.push_back(static_cast<uint8_t>((v >> 24) & 0xFFU));
}

static void appendTlv(std::vector<uint8_t> &buf, uint32_t id, const uint8_t *data, size_t len) {
    appendLe32(buf, id);
    appendLe32(buf, static_cast<uint32_t>(len));
    buf.insert(buf.end(), data, data + len);
    while (buf.size() % 4U != 0U) {
        buf.push_back(0U);
    }
}

static void testBoard2ChipId18Resolver() {
    std::vector<uint8_t> blob;
    const char magic[16] = {'Q','C','A','-','A','T','H','1','1','K','-','B','O','A','R','D'};
    blob.insert(blob.end(), magic, magic + 16);
    blob.resize(20,0); // 16 chars + NUL, padded to 4 bytes

    const char *nameChip2 = "bus=pci,vendor=17cb,device=1103,qmi-chip-id=2,variant=HW_GK3";
    const char *nameChip18 = "bus=pci,vendor=17cb,device=1103,qmi-chip-id=18,variant=HW_GK3";
    const uint8_t payload2[4] = {0x22, 0x22, 0x22, 0x22};
    const uint8_t payload18[4] = {0x18, 0x18, 0x18, 0x18};

    // Container 1: upstream linux-firmware only has chip-id=2 -> must hit fallback.
    std::vector<uint8_t> inner2;
    appendTlv(inner2, kBdIeBoardName, reinterpret_cast<const uint8_t *>(nameChip2), strlen(nameChip2));
    appendTlv(inner2, kBdIeBoardData, payload2, sizeof(payload2));
    appendTlv(blob, kBdIeBoard, inner2.data(), inner2.size());

    BdfSlice s1 = findBoardDataInBlob(blob.data(), blob.size(), nameChip18, nameChip2);
    assert(s1.kind == BdfFallbackChipId2 && !s1.size && !s1.data);

    // Container 2: add gaokun3 chip-id=18 entry -> must prefer exact match!
    std::vector<uint8_t> inner18;
    appendTlv(inner18, kBdIeBoardName, reinterpret_cast<const uint8_t *>(nameChip18), strlen(nameChip18));
    appendTlv(inner18, kBdIeBoardData, payload18, sizeof(payload18));
    appendTlv(blob, kBdIeBoard, inner18.data(), inner18.size());

    BdfSlice s2 = findBoardDataInBlob(blob.data(), blob.size(), nameChip18, nameChip2);
    assert(s2.kind == BdfExactMatch && s2.size == 4U && memcmp(s2.data, payload18, 4U) == 0);

    assert(findBoardDataInBlob(blob.data(),blob.size()-1,nameChip18,nameChip2).kind==BdfBadContainer);
    auto old=blob;
    old.erase(old.begin()+16,old.begin()+20);
    assert(findBoardDataInBlob(old.data(),old.size(),nameChip18).kind==BdfBadContainer);
    auto corrupted=blob;
    corrupted[16]=1;
    assert(findBoardDataInBlob(corrupted.data(),corrupted.size(),nameChip18).kind==BdfBadContainer);
    // A second payload in the same container must not inherit the first name.
    appendTlv(inner18,kBdIeBoardData,payload2,sizeof(payload2));
    blob.resize(20);
    appendTlv(blob,kBdIeBoard,inner18.data(),inner18.size());
    BdfSlice first=findBoardDataInBlob(blob.data(),blob.size(),nameChip18);
    assert(first.kind==BdfExactMatch && first.data[0]==0x18);
    // Truncated / bad magic rejected safely.
    uint8_t bad[16] = {};
    assert(findBoardDataInBlob(bad, sizeof(bad), nameChip18, nameChip2).kind == BdfBadContainer);
}

int main() {
    testReadOnlyProbeAndLinkDown();
    testBhiGatesAndTransfer();
    testBoard2ChipId18Resolver();
    printf("PASS GaokunWifiMhi Track W3a: read-only MHI probe, 32-bit IOVA BHI gates & board-2.bin chip-id=18\n");
    return 0;
}
