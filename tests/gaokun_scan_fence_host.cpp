// SPDX-License-Identifier: BSD-2-Clause-Patent
#include "../board/gaokun3/display/GaokunPanelMode.h"
#include "../board/gaokun3/display/GaokunParallel.h"
#include "../board/gaokun3/display/GaokunSwapDispatch.h"
#include "../gpu/native/GaokunPresentProof.h"
#include <cassert>
#include <cstdio>
#include <initializer_list>

int main() {
    using gkproof::ScanFence;
    // The last complete surface fits. One page farther would reach
    // another client in the shared VM or the rotation guard in CB0.
    for(bool isolated : {false,true}) {
        const auto end=gkproof::windowEnd(isolated);
        constexpr auto frame=gkproof::bytes;
        assert(end==(isolated ? 0x80000000ULL : 0x60000000ULL));
        assert(gkproof::frameAddress(gkproof::frameBase,frame,end));
        assert(gkproof::frameAddress(end-frame,frame,end));
        assert(!gkproof::frameAddress(end-frame+4096,frame,end));
        assert(!gkproof::frameAddress(gkproof::frameBase-4096,frame,end));
        assert(!gkproof::frameAddress(end-frame-1,frame,end));
        assert(!gkproof::frameAddress(end,frame,end));
        assert(!gkproof::frameAddress(UINT64_MAX-4095,frame,end));
        assert(!gkproof::frameAddress(gkproof::frameBase,UINT64_MAX,end));
        assert(!gkproof::frameAddress(gkproof::frameBase,0,end));
        assert(gkproof::frameAddress(0x70000000,frame,end)==isolated);
    }
    assert(gkproof::exact(gkproof::rgbaHalf,2560,1600,20480,0x70000000,gkproof::bytes));
    assert(!gkproof::exact(gkproof::rgbaHalf,2560,1600,20480,0x80000000,gkproof::bytes));
    ScanFence scan;
    gkproof::Handoff grant{};
    assert(!scan.eligible(false,false)); // gkh=7 never reserves the scan queue
    assert(!scan.reserve(42,0));
    assert(grant.begin({41,0x20000000},11,100,6000));
    assert(!scan.eligible(true,grant.active()));
    assert(grant.guardLeft(150,450,6000)==5700);
    assert(grant.guardLeft(150,6150,6000)==0);
    assert(grant.end(41,11,0x20000000)==gkproof::Handoff::Queued);
    assert(grant.begin({42,0x20001000},12,6200));
    assert(!grant.waitLeft(150,149));
    assert(grant.waitLeft(150,6200)==25950);
    assert(!grant.waitLeft(150,32150) && grant.remaining(32150)==6050);
    assert(grant.end(43,12,0x20001000)==gkproof::Handoff::Different);
    assert(scan.eligible(true,grant.active()));
    uint64_t time=100;
    auto now=[&] {return time;};
    auto noSleep=[](unsigned) {assert(false);return false;};
    auto complete=[](uint32_t &seen) {seen=43;return true;};
    // A second client, then the switch back to the compositor VM. The
    // rotation must be numbered after both, even on an immediate hit.
    uint32_t producer=41;
    assert(scan.follow(producer,43,now,complete,noSleep));
    assert(producer==43 && !scan.active());

    // A wake may indicate a partial completion or no progress at all.
    uint32_t dma=43;
    unsigned waits=0;
    auto poll=[&](uint32_t &seen) {seen=dma;return true;};
    auto pause=[&](unsigned left) {
        assert(scan.active()==45 && left==ScanFence::budgetUs-100*waits);
        time+=100;
        if(waits++)++dma;
        return true;
    };
    assert(scan.follow(producer,45,now,poll,pause));
    assert(waits==3 && producer==45 && !scan.active());

    // A late submit, shutdown, lost wait channel or timeout must release
    // submitters without changing the captured producer.
    auto expired=[&](unsigned left) {
        assert(scan.active()==46 && left==ScanFence::budgetUs);
        time+=left;
        assert(!scan.remaining(time));
        return true;
    };
    assert(!scan.follow(producer,46,now,poll,expired));
    assert(producer==45 && !scan.active());
    assert(!scan.follow(producer,46,now,poll,[](unsigned) {return false;}));
    assert(producer==45 && !scan.active());
    bool healthy=true;
    auto valid=[&](uint32_t &seen) {seen=dma;return healthy;};
    assert(!scan.follow(producer,46,now,valid,[&](unsigned) {healthy=false;return true;}));
    assert(producer==45 && !scan.active());
    for(uint32_t invalid : {44u,47u}) {
        dma=invalid;
        assert(!scan.follow(producer,46,now,poll,noSleep));
        assert(producer==45 && !scan.active());
    }
    for(uint32_t tail : {0u,44u,45u,UINT32_MAX})
        assert(!scan.follow(producer,tail,now,poll,noSleep));
    dma=46;
    assert(scan.follow(producer,46,now,poll,noSleep));
    assert(producer==46 && !scan.active());

    // A duplicate poll cannot extend a pending swap. A late cancellation
    // cannot release the next producer, even if its DMA timestamp is ready.
    assert(!scan.reserve(0,time) && !scan.reserve(UINT32_MAX,time));
    assert(scan.reserve(46,time));
    time+=1300;
    assert(!scan.reserve(46,time) && !scan.reserve(47,time));
    assert(scan.remaining(time)==ScanFence::budgetUs-1300);
    assert(scan.release(46) && !scan.release(46));
    assert(scan.reserve(47,time) && !scan.release(46));
    assert(!scan.follow(producer,48,now,poll,noSleep));
    assert(scan.active()==47 && producer==46);
    assert(scan.release(47));

    // A switch back to CB0 may append a NOP. Keep the original reservation
    // across the unlock, and charge the wait to the original time budget.
    assert(scan.reserve(producer,time));
    time+=21000;
    assert(scan.follow(producer,47,now,poll,[&](unsigned left) {
        assert(scan.active()==46 && left==ScanFence::budgetUs-21000);
        dma=47;
        return true;
    }));
    assert(producer==47 && !scan.active());
    assert(scan.reserve(producer,time));
    time+=ScanFence::budgetUs;
    assert(!scan.follow(producer,48,now,poll,noSleep));
    assert(producer==47 && !scan.active());

    // A cancellation during a wait cannot re-arm or grant completion.
    assert(scan.reserve(producer,time));
    assert(!scan.follow(producer,48,now,poll,[&](unsigned) {
        assert(scan.release(producer));
        dma=48;
        return true;
    }));
    assert(producer==47 && !scan.active());
    // Live cover gating: enable flex/WSQ/A2O on daily cover once host is ready,
    // never on unopted cover, non-postFence pair modes, or before coverHostReady().
    static_assert(GaokunPanelMode::liveWithCover(1,true,9,5,true,false));
    static_assert(!GaokunPanelMode::liveWithCover(1,false,9,5,true,false));
    static_assert(GaokunPanelMode::liveReady(0,false,false));
    static_assert(!GaokunPanelMode::liveReady(1,false,true));
    static_assert(!GaokunPanelMode::liveReady(1,true,false));
    static_assert(GaokunPanelMode::liveReady(1,true,true));
    static_assert(GaokunPanelMode::liveFlex(true,0,false,5));
    static_assert(GaokunPanelMode::liveFlex(true,1,true,5));
    static_assert(!GaokunPanelMode::liveFlex(true,1,false,5));
    static_assert(!GaokunPanelMode::liveFlex(false,1,true,5));
    static_assert(!GaokunPanelMode::liveFlex(true,1,true,1));
    static_assert(!GaokunPanelMode::liveFlex(true,1,true,6));
    assert(GaokunPanelMode::liveReady(1,true,true));
    assert(!GaokunPanelMode::liveReady(1,true,false));
    assert(GaokunPanelMode::liveFlex(true,1,true,5));
    assert(!GaokunPanelMode::liveFlex(true,1,false,5));
    // Active per-process GPU submits suppress parallel frame imports and
    // async swap deferral without permanently tripping Dispatch::stopped,
    // while idle background daemons with open VMs do not.
    static_assert(!GaokunPanelMode::perProcSubmitActive(0, 1000000));
    static_assert(!GaokunPanelMode::perProcSubmitActive(1000000, 999999));
    static_assert(GaokunPanelMode::perProcSubmitActive(1000000, 1000000));
    static_assert(GaokunPanelMode::perProcSubmitActive(1000000, 1249999));
    static_assert(!GaokunPanelMode::perProcSubmitActive(1000000, 1250000));
    static_assert(!GaokunPanelMode::perProcSubmitActive(1000000, 1000000, 0));
    assert(GaokunPanelMode::perProcSubmitActive(500000, 749999));
    assert(!GaokunPanelMode::perProcSubmitActive(500000, 750000));
    // Default (gk-par-perproc=1): parallel imports accept >= 2 MiB surfaces
    // even while per-process GPU submits are active; rollback (=0) restores
    // the pre-PR per-process block and 32 MiB full-frame restriction.
    static_assert(gaokunImportRange(gkLiveMask|gkImportMask,0,gkFrameBytes,false));
    static_assert(gaokunImportRange(gkLiveMask|gkImportMask,0,gkFrameBytes,true));
    static_assert(gaokunImportRange(gkLiveMask|gkImportMask,0,gkParallelImportMinBytes,true));
    static_assert(!gaokunImportRange(gkLiveMask|gkImportMask,0,gkParallelImportMinBytes-4096,true));
    static_assert(gaokunImportRange(gkLiveMask|gkImportMask,0,gkFrameBytes,false,false));
    static_assert(!gaokunImportRange(gkLiveMask|gkImportMask,0,gkFrameBytes,true,false));
    static_assert(!gaokunImportRange(gkLiveMask|gkImportMask,0,gkParallelImportMinBytes,false,false));
    assert(gaokunImportRange(gkLiveMask|gkImportMask,0,gkFrameBytes,false));
    assert(gaokunImportRange(gkLiveMask|gkImportMask,0,gkFrameBytes,true));
    assert(gaokunImportRange(gkLiveMask|gkImportMask,0,gkParallelImportMinBytes,true));
    assert(!gaokunImportRange(gkLiveMask|gkImportMask,0,gkFrameBytes,true,false));
    {
        gkswap::Dispatch d{};
        uint64_t stats[gkswap::Count]{};
        stats[gkswap::Enabled]=1;
        unsigned armed=0,woke=0,kicked=0,cancelled=0;
        // Per-process active -> eligible=false: stay synchronous, stay unstopped.
        assert(!d.defer(stats,false,100,[&]{++armed;return true;},[&]{++woke;}));
        assert(!d.pending && !d.stopped && armed==0 && woke==0);
        // Per-process exits -> eligible=true: resumes async dispatch normally.
        assert(d.defer(stats,true,200,[&]{++armed;return true;},[&]{++woke;}));
        assert(d.pending && !d.stopped && armed==1 && woke==1);
        assert(d.service(stats,true,[]() -> uint64_t {return 250;},
                         [&]{++cancelled;},[&]{++kicked;}));
        assert(!d.pending && !d.stopped && cancelled==1 && kicked==1);
        assert(stats[gkswap::Posted]==1 && stats[gkswap::Kicked]==1 &&
               stats[gkswap::Fallback]==0);
    }
    std::puts("PASS UBWC scan fence");
}
