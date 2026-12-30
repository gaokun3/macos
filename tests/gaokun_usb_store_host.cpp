// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 Gaokun3 macOS contributors
// Host unit tests for GaokunUsbStoreCore invariants (P0/P1 safety & parsers).

#include "GaokunUsbStoreCore.h"
#include "GaokunUsbLink.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

namespace {

using namespace GaokunUsbStoreCore;

void testHighSpeedLink() {
    constexpr uint32_t enabled = (3U<<10) | 0x263U;
    unsigned writes = 0, delays = 0;
    const auto write = [&](uint32_t bits) {
        assert(writes == delays);
        assert(bits == (0x0e000200U | (1U<<16) | (writes ? 0U : 15U<<5)));
        ++writes;
    };
    const auto wait = [&](unsigned ms) {
        assert(writes == delays+1 && ms == (delays ? 2U : 20U));
        ++delays;
    };
    assert(!gkusb::resumeUsb2IfU3(enabled & ~0x1e0U, write, wait));
    assert(!gkusb::resumeUsb2IfU3(enabled & ~1U, write, wait));
    assert(!gkusb::resumeUsb2IfU3((4U<<10)|0x263U, write, wait));
    assert(!gkusb::resumeUsb2IfU3(UINT32_MAX, write, wait));
    assert(gkusb::resumeUsb2IfU3(enabled | 0x0efe0000U, write, wait));
    assert(writes==2 && delays==2);
    assert(initialMediaRetry({true,6,0x29,0}) && initialMediaRetry({true,2,4,1}));
    assert(!initialMediaRetry({false,6,0x29,0}) && !initialMediaRetry({true,3,0x11,0}));
    assert(!initialMediaRetry({true,2,0x3a,0}));
}

void testColdMediaStatus() {
    const uint8_t becomingReady[] = {0x70,0,2,0,0,0,0,10,0,0,0,0,4,1,0,0,0,0};
    assert(initialRetryMs(parseScsiSense(becomingReady, sizeof(becomingReady))) == 1000);
    assert(initialRetryMs({true,6,0x29,0}) == 150);
    assert(!initialRetryMs({true,2,4,3})); // manual intervention
    assert(!initialRetryMs({true,3,0x11,0}));
    // A zero-length packet on bulk IN can precede the real CSW.
    for (int mode=0; mode<6; ++mode) {
        int calls=0;
        int got=readBulkStatus([&](bool *stall) {
            ++calls;
            *stall = false;
            if (mode==0) return 13;
            if (mode==1) return calls==1 ? 0 : 13;
            if (mode==2) {
                if (calls==1) return 0;
                *stall = calls==2;
                return calls==2 ? -1 : 13;
            }
            if (mode==3) return 5;
            if (mode==4) return -1;
            return 0;
        });
        const int expected[] = {13,13,13,5,-1,0}, reads[] = {1,2,3,1,1,2};
        assert(got==expected[mode] && calls==reads[mode]);
    }
}

void testExternalPortOwnership() {
    ExternalPortTable table;
    assert(table.owner(0) == ExternalPortOwner::Free);
    assert(table.owner(1) == ExternalPortOwner::Free);
    assert(table.owner(2) == ExternalPortOwner::Quarantined);

    // Mutually exclusive CAS claim.
    assert(table.tryClaim(0, ExternalPortOwner::UsbStore));
    assert(table.owner(0) == ExternalPortOwner::UsbStore);
    assert(!table.tryClaim(0, ExternalPortOwner::Cover));
    assert(!table.tryClaim(0, ExternalPortOwner::UsbStore));

    // Wrong owner cannot release.
    assert(!table.release(0, ExternalPortOwner::Cover));
    assert(table.owner(0) == ExternalPortOwner::UsbStore);

    // Correct owner releases back to Free, then Cover can claim.
    assert(table.release(0, ExternalPortOwner::UsbStore));
    assert(table.owner(0) == ExternalPortOwner::Free);
    assert(table.tryClaim(0, ExternalPortOwner::Cover));
    assert(table.owner(0) == ExternalPortOwner::Cover);
    assert(!table.tryClaim(0, ExternalPortOwner::UsbStore));

    // Quarantine is terminal and prevents any future claim or release.
    table.quarantine(1);
    assert(table.owner(1) == ExternalPortOwner::Quarantined);
    assert(!table.tryClaim(1, ExternalPortOwner::UsbStore));
    assert(!table.tryClaim(1, ExternalPortOwner::Cover));
    assert(!table.release(1, ExternalPortOwner::UsbStore));
    assert(!table.release(1, ExternalPortOwner::Cover));
    assert(table.owner(1) == ExternalPortOwner::Quarantined);

    // Out-of-range ports fail safely.
    assert(!table.tryClaim(2, ExternalPortOwner::UsbStore));
    assert(!table.release(2, ExternalPortOwner::UsbStore));
}

void testFallbackGate() {
    // Off by default without explicit gaokun-usb-store=1 opt-in.
    assert(!shouldAttemptUsbFallback(false, true, false, "no-shared-store"));
    assert(!shouldAttemptUsbFallback(false, true, false, "absent"));

    // Disabled when I/O is disabled.
    assert(!shouldAttemptUsbFallback(true, false, false, "no-shared-store"));

    // Never fire after internal NVMe already published / served (post-handoff exit).
    assert(!shouldAttemptUsbFallback(true, true, true, "no-shared-store"));
    assert(!shouldAttemptUsbFallback(true, true, true, "absent"));
    assert(!shouldAttemptUsbFallback(true, true, true, "io-error"));

    // Reject internal corruption / ambiguity states even with opt-in.
    assert(!shouldAttemptUsbFallback(true, true, false, "layout-mismatch"));
    assert(!shouldAttemptUsbFallback(true, true, false, "wrong-shared-store"));
    assert(!shouldAttemptUsbFallback(true, true, false, "bad-nxsb"));
    assert(!shouldAttemptUsbFallback(true, true, false, "overlap"));
    assert(!shouldAttemptUsbFallback(true, true, false, "profile"));
    assert(!shouldAttemptUsbFallback(true, true, false, "read"));
    assert(!shouldAttemptUsbFallback(true, true, false, nullptr));

    // Accept only explicit early no-matching-volume states with opt-in.
    assert(rootPath(0, false) == RootPath::Internal);
    assert(rootPath(1, true) == RootPath::Internal);
    assert(rootPath(2, true) == RootPath::UsbOnly);
    assert(rootPath(2, false) == RootPath::Reject);
    assert(rootPath(3, true) == RootPath::Reject);
    assert(!shouldAttemptUsbFallback(2, true, false, "no-shared-store"));
    assert(shouldAttemptUsbFallback(1, true, false, "no-shared-store"));
    assert(!shouldAttemptUsbFallback(true, true, false, "absent"));
    assert(!shouldAttemptUsbFallback(true, true, false, "link"));
    assert(!shouldAttemptUsbFallback(true, true, false, "class"));
}

void testMscSyncSensePolicy() {
    uint8_t sense[18] = {};

    // Direct SCSI GOOD.
    assert(evaluateMscSync(0, false, sense, sizeof(sense), false) == MscSyncOutcome::Ok);

    // Transport / phase error must fail.
    assert(evaluateMscSync(-1, true, sense, sizeof(sense), false) == MscSyncOutcome::Fail);
    assert(evaluateMscSync(2, true, sense, sizeof(sense), false) == MscSyncOutcome::Fail);

    // CHECK CONDITION when REQUEST SENSE itself failed -> FAIL (never lie to APFS).
    assert(evaluateMscSync(1, false, sense, sizeof(sense), false) == MscSyncOutcome::Fail);

    // CHECK CONDITION with invalid response code -> FAIL.
    std::memset(sense, 0, sizeof(sense));
    assert(evaluateMscSync(1, true, sense, sizeof(sense), false) == MscSyncOutcome::Fail);

    // Fixed sense 0x70: ILLEGAL REQUEST (0x05) + Invalid Command Operation Code (0x20).
    std::memset(sense, 0, sizeof(sense));
    sense[0] = 0x70; sense[7] = 10;
    sense[2] = 0x05;
    sense[12] = 0x20;
    assert(evaluateMscSync(1, true, sense, sizeof(sense), false) == MscSyncOutcome::Fail);

    // Fixed sense 0x70: ILLEGAL REQUEST (0x05) + Invalid Field in CDB (0x24).
    sense[12] = 0x24;
    assert(evaluateMscSync(1, true, sense, sizeof(sense), false) == MscSyncOutcome::Fail);

    // Descriptor sense 0x72: ILLEGAL REQUEST + ASC 0x20.
    std::memset(sense, 0, sizeof(sense));
    sense[0] = 0x72;
    sense[1] = 0x05;
    sense[2] = 0x20;
    assert(evaluateMscSync(1, true, sense, sizeof(sense), false) == MscSyncOutcome::Fail);

    // ILLEGAL REQUEST with unrelated ASC (e.g. 0x21 LBA out of range) -> FAIL.
    std::memset(sense, 0, sizeof(sense));
    sense[0] = 0x70; sense[7] = 10;
    sense[2] = 0x05;
    sense[12] = 0x21;
    assert(evaluateMscSync(1, true, sense, sizeof(sense), false) == MscSyncOutcome::Fail);

    // UNIT ATTENTION (0x06): retry once, then fail on repeat.
    std::memset(sense, 0, sizeof(sense));
    sense[0] = 0x70; sense[7] = 10;
    sense[2] = 0x06;
    sense[12] = 0x28;
    assert(evaluateMscSync(1, true, sense, sizeof(sense), false) == MscSyncOutcome::Fail);
    sense[12] = 0x29;
    assert(evaluateMscSync(1, true, sense, 13, false) == MscSyncOutcome::Fail);
    assert(evaluateMscSync(1, true, sense, sizeof(sense), false) == MscSyncOutcome::RetryOnce);
    assert(evaluateMscSync(1, true, sense, sizeof(sense), true) == MscSyncOutcome::Fail);

    // Real storage failures MUST fail (NOT READY, MEDIUM ERROR, HARDWARE ERROR, DATA PROTECT, ABORTED).
    const uint8_t fatalKeys[] = {0x02, 0x03, 0x04, 0x07, 0x0B};
    for (uint8_t sk : fatalKeys) {
        std::memset(sense, 0, sizeof(sense));
        sense[0] = 0x70; sense[7] = 10;
        sense[2] = sk;
        sense[12] = 0x00;
        assert(evaluateMscSync(1, true, sense, sizeof(sense), false) == MscSyncOutcome::Fail);
    }

    // End-to-end executeMscSync() + flush success counter invariants:
    // failures (command error, transport error, timeout, hot-unplug) MUST NOT increment counter.
    uint32_t flushes = 0;
    assert(executeMscSync([]() { return 0; },
                          [](uint8_t *, size_t) { return false; }, &flushes));
    assert(flushes == 1);

    // Unsupported sync cannot prove that previous writes are durable.
    assert(!executeMscSync(
        []() { return 1; },
        [](uint8_t *buf, size_t len) {
            std::memset(buf, 0, len);
            buf[0] = 0x70; buf[7] = 10;
            buf[2] = 0x05; // ILLEGAL REQUEST
            buf[12] = 0x20; // INVALID COMMAND OPERATION CODE
            return true;
        },
        &flushes));
    assert(flushes == 1);

    // UNIT ATTENTION once then GOOD -> retries exactly once and increments counter.
    unsigned uaCalls = 0;
    assert(executeMscSync(
        [&]() { return (uaCalls++ == 0) ? 1 : 0; },
        [](uint8_t *buf, size_t len) {
            std::memset(buf, 0, len);
            buf[0] = 0x70; buf[7] = 10;
            buf[2] = 0x06; // UNIT ATTENTION
            buf[12] = 0x29;
            return true;
        },
        &flushes));
    assert(uaCalls == 2 && flushes == 2);

    // Repeated UNIT ATTENTION -> fails after single retry; counter unchanged.
    uaCalls = 0;
    assert(!executeMscSync(
        [&]() { ++uaCalls; return 1; },
        [](uint8_t *buf, size_t len) {
            std::memset(buf, 0, len);
            buf[0] = 0x70; buf[7] = 10;
            buf[2] = 0x06;
            buf[12] = 0x29;
            return true;
        },
        &flushes));
    assert(uaCalls == 2 && flushes == 2);

    // Command failure (MEDIUM ERROR 0x03) -> fails; counter unchanged.
    assert(!executeMscSync(
        []() { return 1; },
        [](uint8_t *buf, size_t len) {
            std::memset(buf, 0, len);
            buf[0] = 0x70; buf[7] = 10;
            buf[2] = 0x03;
            buf[12] = 0x0C; // WRITE ERROR
            return true;
        },
        &flushes));
    assert(flushes == 2);

    // Transport failure / timeout (botCommand returns -1) -> fails without invoking sense; counter unchanged.
    bool senseCalled = false;
    assert(!executeMscSync(
        []() { return -1; },
        [&](uint8_t *, size_t) { senseCalled = true; return true; },
        &flushes));
    assert(!senseCalled && flushes == 2);

    // Phase error (botCommand returns 2) -> fails; counter unchanged.
    assert(!executeMscSync(
        []() { return 2; },
        [](uint8_t *, size_t) { return true; },
        &flushes));
    assert(flushes == 2);

    // Hot-unplug mid-sync (CHECK CONDITION followed by REQUEST SENSE transport failure) -> fails; counter unchanged.
    assert(!executeMscSync(
        []() { return 1; },
        [](uint8_t *, size_t) { return false; },
        &flushes));
    assert(flushes == 2);
}

void testTeardownQuarantinePolicy() {
    // Clean quiesce + SMMU release -> safe to free DMA/PT and release port.
    assert(shouldReleaseSmmu(true, true));
    auto clean = evaluateTeardown(true, true, true);
    assert(clean.freeDma);
    assert(clean.freePageTables);
    assert(clean.releasePort);
    assert(!clean.quarantinePort);

    // Clean quiesce with no SMMU grant (e.g. failed before SMMU setup).
    assert(!shouldReleaseSmmu(true, false));
    auto noGrant = evaluateTeardown(true, false, false);
    assert(noGrant.freeDma);
    assert(noGrant.freePageTables);
    assert(noGrant.releasePort);
    assert(!noGrant.quarantinePort);

    // Halt/reset failure -> MUST NOT touch SMMU, MUST pin DMA + PT and quarantine port.
    assert(!shouldReleaseSmmu(false, true));
    auto haltFail = evaluateTeardown(false, true, false);
    assert(!haltFail.freeDma);
    assert(!haltFail.freePageTables);
    assert(!haltFail.releasePort);
    assert(haltFail.quarantinePort);

    // Halt succeeded, SMMU restore/TLB sync failed -> MUST pin DMA + PT and quarantine port.
    auto smmuFail = evaluateTeardown(true, true, false);
    assert(!smmuFail.freeDma);
    assert(!smmuFail.freePageTables);
    assert(!smmuFail.releasePort);
    assert(smmuFail.quarantinePort);
}

void testSmmuBankSelectionAndArenaTables() {
    // Explicit bank reservations.
    assert(isReservedAppsSmmuCb(0));
    assert(isReservedAppsSmmuCb(99));
    assert(isReservedAppsSmmuCb(kCbCover)); // CB100
    assert(isReservedAppsSmmuCb(kCbIris));  // CB101
    assert(isReservedAppsSmmuCb(102));
    assert(isReservedAppsSmmuCb(103));
    assert(isReservedAppsSmmuCb(104));
    assert(!isReservedAppsSmmuCb(105));
    assert(!isReservedAppsSmmuCb(119));
    assert(isReservedAppsSmmuCb(120));
    assert(isReservedAppsSmmuCb(126));

    // Simulate SC8280XP APPS_SMMU state with 128 CBs and 128 SMRs.
    uint32_t smr[128] = {};
    uint32_t s2cr[128] = {};
    uint32_t cbar[128] = {};
    uint32_t cbSctlr[128] = {};
    uint32_t cbFsr[128] = {};

    smr[6] = 0x80000820U;
    smr[7] = 0x80000860U;
    s2cr[6] = s2cr[7] = 6;
    assert(usbRoute(0x820, 128, smr, s2cr) == 6);
    assert(usbRoute(0x860, 128, smr, s2cr) == 7);
    assert(usbRoute(0x800, 128, smr, s2cr) < 0);
    smr[8] = 0x80600800;
    assert(usbRoute(0x820, 128, smr, s2cr) < 0);
    smr[8] = 0;
    s2cr[6] = 1U << 16;
    assert(usbRoute(0x820, 128, smr, s2cr) < 0);
    s2cr[6] = 6;

    // Default all CBs to SC8280XP idle NS Stage-1 signature (TYPE=2, VMID=0, non-RAZ/WI SCTLR).
    for (uint32_t cb = 0; cb < 128; ++cb) {
        cbar[cb] = (2U << 16);
        cbSctlr[cb] = 0x000000E0U;
        cbFsr[cb] = 0U;
    }
    // CB100 (Cover), CB101 (Iris), CB104 (SLPI) are reserved even if idle.
    // Mark CB108 used by S2CR[10], CB109 enabled, CB105 RAZ/WI (0/0), CB106 faulted, CB107 nested target.
    smr[10] = (1U << 31) | 0x0800U;
    s2cr[10] = 108U;
    cbSctlr[109] = 0x000000E1U;
    cbSctlr[105] = 0U;
    cbFsr[105] = 0U;
    cbFsr[106] = (1U << 1); // TF fault bit
    cbar[20] = (3U << 16) | (107U << 8); // nested Stage-2 target CB107

    const int32_t picked = selectFreeAppsSmmuCb(128, 128, smr, s2cr, cbar, cbSctlr, cbFsr);
    assert(picked == 110);

    // Exhaust all CB105..119 -> must fail without touching CB100..104 or CB120..127.
    for (uint32_t cb = kUsbStoreCbFirst; cb <= kUsbStoreCbLast; ++cb) {
        cbSctlr[cb] = 0x000000E1U;
    }
    assert(selectFreeAppsSmmuCb(128, 128, smr, s2cr, cbar, cbSctlr, cbFsr) < 0);

    // Arena-only 3-level Stage-1 page tables: test normal, 2 MiB straddle, and 1 GiB straddle.
    const uint64_t arenaCases[] = {
        0x180000000ULL, // aligned
        0x1801F0000ULL, // straddles 2 MiB boundary (0x180200000)
        0x1BFFE0000ULL, // straddles 1 GiB boundary (0x1C0000000)
    };
    const uint64_t arenaBytes = 256ULL * 1024ULL;
    const uint64_t ptBasePhys = 0x190000000ULL;
    std::vector<uint64_t> ptMem(kArenaPtPages * 512U, 0ULL);

    for (uint64_t dmaPhys : arenaCases) {
        assert(buildArenaStage1Tables(dmaPhys, arenaBytes, ptBasePhys, ptMem.data(), kArenaPtPages));
        // Every 4 KiB page inside [dmaPhys, dmaPhys + arenaBytes) must translate 1:1 with UXN|PXN|ISH|RW.
        for (uint64_t off = 0; off < arenaBytes; off += 4096ULL) {
            uint64_t pa = 0;
            uint64_t attrs = 0;
            assert(walkArenaStage1(ptMem.data(), ptBasePhys, dmaPhys + off, &pa, &attrs));
            assert(pa == dmaPhys + off);
            assert((attrs & (1ULL << 54)) != 0); // UXN
            assert((attrs & (1ULL << 53)) != 0); // PXN
            assert((attrs & (3ULL << 8)) == (3ULL << 8)); // ISH
            assert((attrs & (3ULL << 6)) == (1ULL << 6)); // AP=RW
        }
        // Adjacent & arbitrary outside addresses MUST fault (unmapped).
        uint64_t pa = 0;
        const uint64_t outside[] = {
            0x0ULL,
            0x80000000ULL,
            dmaPhys - 4096ULL,
            dmaPhys + arenaBytes,
            dmaPhys + arenaBytes + 4096ULL,
            0x200000000ULL,
            0x0FFFFFF000ULL,
            (1ULL << 36),
        };
        for (uint64_t badVa : outside) {
            assert(!walkArenaStage1(ptMem.data(), ptBasePhys, badVa, &pa, nullptr));
        }
    }

    // Invalid table/arena inputs rejected.
    assert(!buildArenaStage1Tables(0x180000001ULL, arenaBytes, ptBasePhys, ptMem.data(), kArenaPtPages));
    assert(!buildArenaStage1Tables(0x180000000ULL, 0, ptBasePhys, ptMem.data(), kArenaPtPages));
    assert(!buildArenaStage1Tables(0x180000000ULL, arenaBytes, ptBasePhys, ptMem.data(), 4));
    assert(!buildArenaStage1Tables(0x1000000000ULL, arenaBytes, ptBasePhys, ptMem.data(), kArenaPtPages));
}

void buildValidExfatSharedRawSet(uint8_t out[96], uint32_t firstCluster, uint64_t dataLen, bool noFatChain) {
    std::memset(out, 0, 96);
    // Entry 0: 0x85 File directory entry (secondaryCount = 2).
    out[0] = 0x85;
    out[1] = 2;
    // Entry 1: 0xC0 Stream Extension.
    uint8_t *e1 = out + 32;
    e1[0] = 0xC0;
    e1[1] = static_cast<uint8_t>(0x01U | (noFatChain ? 0x02U : 0x00U));
    e1[3] = 10; // strlen("SHARED.RAW")
    writeLe64(e1 + 8, dataLen);
    writeLe32(e1 + 20, firstCluster);
    writeLe64(e1 + 24, dataLen);
    // Entry 2: 0xC1 File Name ("Shared.raw").
    uint8_t *e2 = out + 64;
    e2[0] = 0xC1;
    const char *name = "Shared.raw";
    for (size_t i = 0; i < 10; ++i) {
        writeLe16(e2 + 2 + i * 2, static_cast<uint16_t>(name[i]));
    }
    // Compute exact exFAT SetChecksum.
    const uint16_t csum = exfatEntrySetChecksum(out, 3);
    writeLe16(out + 2, csum);
}

void testExfatChecksumsAndClusterChains() {
    const uint32_t clusterBytes = 32768; // 32 KiB
    const uint32_t clusterCount = 100;
    const uint64_t fileLen = 4ULL * clusterBytes;

    uint8_t set[96];
    buildValidExfatSharedRawSet(set, 3, fileLen, false);

    const ExfatFileMatch match =
        validateExfatFileEntrySet(set, 3, clusterCount, clusterBytes, "SHARED.RAW");
    assert(match.valid);
    assert(match.firstCluster == 3);
    assert(match.dataLength == fileLen);
    assert(!match.noFatChain);

    uint8_t partial[96];
    std::memcpy(partial, set, sizeof(set));
    writeLe64(partial + 40, fileLen - 1);
    writeLe16(partial + 2, exfatEntrySetChecksum(partial, 3));
    assert(!validateExfatFileEntrySet(partial, 3, clusterCount, clusterBytes, "SHARED.RAW").valid);
    writeLe64(partial + 40, fileLen);
    writeLe16(partial + 4, 1);
    writeLe16(partial + 2, exfatEntrySetChecksum(partial, 3));
    assert(!validateExfatFileEntrySet(partial, 3, clusterCount, clusterBytes, "SHARED.RAW").valid);

    // Corrupt a single bit in each entry -> SetChecksum MUST reject.
    for (size_t byteIdx : {size_t(4), size_t(32 + 20), size_t(64 + 6)}) {
        uint8_t bad[96];
        std::memcpy(bad, set, sizeof(bad));
        bad[byteIdx] ^= 0x01U;
        assert(!validateExfatFileEntrySet(bad, 3, clusterCount, clusterBytes, "SHARED.RAW").valid);
    }

    // Wrong filename with recalculated valid checksum -> rejected.
    uint8_t wrongName[96];
    std::memcpy(wrongName, set, sizeof(wrongName));
    writeLe16(wrongName + 64 + 2, 'X');
    writeLe16(wrongName + 2, exfatEntrySetChecksum(wrongName, 3));
    assert(!validateExfatFileEntrySet(wrongName, 3, clusterCount, clusterBytes, "SHARED.RAW").valid);

    // Directory attribute (0x0010) with recalculated checksum -> rejected.
    uint8_t dirEntry[96];
    std::memcpy(dirEntry, set, sizeof(dirEntry));
    writeLe16(dirEntry + 4, 0x0010U);
    writeLe16(dirEntry + 2, exfatEntrySetChecksum(dirEntry, 3));
    assert(!validateExfatFileEntrySet(dirEntry, 3, clusterCount, clusterBytes, "SHARED.RAW").valid);

    // Fragmented valid FAT chain: 3 -> 4 -> 10 -> 11 -> EOF (coalesces to 2 extents).
    uint32_t fat[128] = {};
    fat[3] = 4;
    fat[4] = 10;
    fat[10] = 11;
    fat[11] = 0xFFFFFFFFU;
    auto readFat = [&](uint32_t c, uint32_t *next) -> bool {
        if (c >= 128) return false;
        *next = fat[c];
        return true;
    };

    ClusterExtent exts[16];
    uint32_t extCount = 0;
    assert(buildValidatedExfatChain(3, false, fileLen, clusterBytes, clusterCount, exts, 16, &extCount, readFat));
    assert(extCount == 2);
    assert(exts[0].startCluster == 3 && exts[0].clusterCount == 2);
    assert(exts[1].startCluster == 10 && exts[1].clusterCount == 2);

    // Physical extent conversion & strict partition-boundary enforcement.
    const uint64_t clusterSec512 = clusterBytes / 512ULL;
    const uint64_t heapStart512 = 4096ULL;
    const uint64_t partEnd512 = heapStart512 + uint64_t(clusterCount) * clusterSec512;
    PhysicalExtent physExts[16];
    uint32_t physCount = 0;
    assert(clustersToPhysicalExtents(exts, extCount, fileLen / 512ULL, clusterSec512,
                                     heapStart512, partEnd512, physExts, 16, &physCount));
    assert(physCount == 2);
    assert(physExts[0].physLba512 == heapStart512 + 1ULL * clusterSec512 &&
           physExts[0].count512 == 2ULL * clusterSec512);
    assert(physExts[1].physLba512 == heapStart512 + 8ULL * clusterSec512 &&
           physExts[1].count512 == 2ULL * clusterSec512);
    // Truncated partition boundary MUST reject out-of-partition physical extents.
    assert(!clustersToPhysicalExtents(exts, extCount, fileLen / 512ULL, clusterSec512,
                                      heapStart512, heapStart512 + 9ULL * clusterSec512, physExts, 16, &physCount));

    // Self-loop cycle (3 -> 3) -> REJECTED.
    std::memset(fat, 0, sizeof(fat));
    fat[3] = 3;
    assert(!buildValidatedExfatChain(3, false, fileLen, clusterBytes, clusterCount, exts, 16, &extCount, readFat));

    // Multi-hop cycle (3 -> 4 -> 10 -> 3) -> REJECTED.
    std::memset(fat, 0, sizeof(fat));
    fat[3] = 4;
    fat[4] = 10;
    fat[10] = 3;
    assert(!buildValidatedExfatChain(3, false, fileLen, clusterBytes, clusterCount, exts, 16, &extCount, readFat));

    // Overlapping revisit into an already-recorded earlier extent (3 -> 4 -> 10 -> 4) -> REJECTED.
    std::memset(fat, 0, sizeof(fat));
    fat[3] = 4;
    fat[4] = 10;
    fat[10] = 4;
    assert(!buildValidatedExfatChain(3, false, fileLen, clusterBytes, clusterCount, exts, 16, &extCount, readFat));

    // Bad cluster marker 0xFFFFFFF7 -> REJECTED.
    std::memset(fat, 0, sizeof(fat));
    fat[3] = 4;
    fat[4] = 0xFFFFFFF7U;
    assert(!buildValidatedExfatChain(3, false, fileLen, clusterBytes, clusterCount, exts, 16, &extCount, readFat));

    // Out-of-range cluster (>= 2 + clusterCount) -> REJECTED.
    std::memset(fat, 0, sizeof(fat));
    fat[3] = 2 + clusterCount;
    assert(!buildValidatedExfatChain(3, false, fileLen, clusterBytes, clusterCount, exts, 16, &extCount, readFat));

    // Premature EOF (only 2 clusters for 4-cluster file) -> REJECTED.
    std::memset(fat, 0, sizeof(fat));
    fat[3] = 4;
    fat[4] = 0xFFFFFFFFU;
    assert(!buildValidatedExfatChain(3, false, fileLen, clusterBytes, clusterCount, exts, 16, &extCount, readFat));

    // Contiguous NoFatChain overflow past clusterCount -> REJECTED.
    assert(!buildValidatedExfatChain(100, true, fileLen, clusterBytes, clusterCount, exts, 16, &extCount, readFat));
    assert(buildValidatedExfatChain(98, true, fileLen, clusterBytes, clusterCount, exts, 16, &extCount, readFat));
    assert(extCount == 1 && exts[0].startCluster == 98 && exts[0].clusterCount == 4);
}

void testVirtualGptDualCrcAndCorruption() {
    const uint8_t storeGuid[16] = {
        0x80, 0x82, 0x0C, 0x6A, 0x30, 0x27, 0x62, 0x4C,
        0x9A, 0x69, 0x00, 0x00, 0x26, 0xC6, 0x20, 0x06
    };
    const uint64_t rawSectors = 75497472ULL; // 36 GiB

    VirtualGpt vg{};
    assert(!buildVirtualGpt(0, storeGuid, 0, &vg));
    assert(buildVirtualGpt(rawSectors, storeGuid, 0, &vg));
    assert(!vg.hasEsp);
    assert(vg.totalBlocks == kVgptDataLba + rawSectors + kVgptTailSectors);
    assert(verifyVirtualGpt(vg, rawSectors, storeGuid, 0));

    // Also verify layout with read-only companion FAT32 MAC27EFI partition.
    const uint64_t espSectors = 2097152ULL; // 1 GiB
    VirtualGpt vgEsp{};
    assert(buildVirtualGpt(rawSectors, storeGuid, espSectors, &vgEsp));
    assert(vgEsp.hasEsp);
    assert(vgEsp.espVirtStart512 >= kVgptDataLba + rawSectors);
    assert((vgEsp.espVirtStart512 & 7ULL) == 0ULL);
    assert(verifyVirtualGpt(vgEsp, rawSectors, storeGuid, espSectors));
    // Mismatched expected raw sector count or GUID MUST fail verification.
    assert(!verifyVirtualGpt(vgEsp, rawSectors - 8ULL, storeGuid, espSectors));
    uint8_t wrongGuid[16];
    std::memcpy(wrongGuid, storeGuid, sizeof(wrongGuid));
    wrongGuid[0] ^= 0x01U;
    assert(!verifyVirtualGpt(vgEsp, rawSectors, wrongGuid, espSectors));

    // Verify primary & backup GPT headers individually and confirm 1-byte corruption fails CRC check.
    uint8_t hdr1[512];
    uint8_t hdr2[512];
    assert(readVirtualGptSector(vg, 1ULL, hdr1));
    assert(readVirtualGptSector(vg, vg.totalBlocks - 1ULL, hdr2));
    assert(verifyGptHeaderCrc(hdr1));
    assert(verifyGptHeaderCrc(hdr2));

    // Corrupt a single byte in primary header -> MUST fail both header CRC and full verification.
    VirtualGpt badPri = vg;
    badPri.priHdr[40] ^= 0x80U;
    assert(!verifyGptHeaderCrc(badPri.priHdr));
    assert(!verifyVirtualGpt(badPri, rawSectors, storeGuid, 0));

    // Corrupt a single byte in backup header -> MUST fail both header CRC and full verification.
    VirtualGpt badBak = vg;
    badBak.bakHdr[56] ^= 0x01U;
    assert(!verifyGptHeaderCrc(badBak.bakHdr));
    assert(!verifyVirtualGpt(badBak, rawSectors, storeGuid, 0));

    // Corrupt a single byte in partition entry 0 -> MUST fail entry array CRC verification.
    VirtualGpt badEnt = vg;
    badEnt.entry0[32] ^= 0x01U;
    assert(!verifyVirtualGpt(badEnt, rawSectors, storeGuid, 0));

    // Corrupt MBR boot signature -> MUST fail protective MBR check.
    VirtualGpt badMbr = vg;
    badMbr.mbr[510] = 0x00U;
    assert(!verifyVirtualGpt(badMbr, rawSectors, storeGuid, 0));

    // End-to-end rollback contract: rejected media releases port cleanly if
    // quiesce + SMMU rollback succeed (allowing Cover handoff), or quarantines
    // the port if teardown is unconfirmed.
    ExternalPortTable ports;
    assert(ports.tryClaim(0, ExternalPortOwner::UsbStore));
    assert(!verifyVirtualGpt(badPri, rawSectors, storeGuid, 0));
    const TeardownDecision clean = evaluateTeardown(true, true, true);
    assert(clean.releasePort && !clean.quarantinePort && clean.freeDma && clean.freePageTables);
    assert(ports.release(0, ExternalPortOwner::UsbStore));
    assert(ports.tryClaim(0, ExternalPortOwner::Cover));
    assert(ports.release(0, ExternalPortOwner::Cover));

    assert(ports.tryClaim(0, ExternalPortOwner::UsbStore));
    const TeardownDecision unsafe = evaluateTeardown(true, true, false);
    assert(unsafe.quarantinePort && !unsafe.releasePort && !unsafe.freeDma && !unsafe.freePageTables);
    ports.quarantine(0);
    assert(!ports.tryClaim(0, ExternalPortOwner::Cover));
}

} // namespace

int main() {
    testHighSpeedLink();
    testColdMediaStatus();
    testExternalPortOwnership();
    testFallbackGate();
    testMscSyncSensePolicy();
    testTeardownQuarantinePolicy();
    testSmmuBankSelectionAndArenaTables();
    testExfatChecksumsAndClusterChains();
    testVirtualGptDualCrcAndCorruption();
    std::printf("gaokun_usb_store_host: PASS (all 9 suites)\n");
    return 0;
}
