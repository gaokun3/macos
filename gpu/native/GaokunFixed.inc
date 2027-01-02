// SPDX-License-Identifier: BSD-2-Clause-Patent
// The four pinned CP ranges have no user BO handles and can never be freed
// by BoFree. Include them in all later overlap checks and table audits.
IOReturn NativeAdrenoVm::installCp(const ArmSmmu4KRange *fixed,size_t n) {
    if (!fixed || (n!=4 && n!=5) || !attached_ || poisoned_ || spanCount() || objects_ ||
        capacity_<n || !regions_[0].arena || regions_[1].arena)
        return kIOReturnBadArgument;
    auto low=region(0);
    ArmSmmu4KLiveResult result{};
    auto status=ArmSmmu4KLiveUpdateContextBatch(&io_, streams_->bank, context_, &low,
        nullptr,0,&visibility_[0],fixed,n,1,budget_,&result);
    if(status)return fail(status);
    memcpy(ranges_,fixed,n*sizeof(*fixed));
    insert(n,0);
    status=observe();
    return status?fail(status):kIOReturnSuccess;
}
#if GK3_MAIN
#include "../../board/gaokun3/display/GaokunDpuPacked.h"
// Same CB0 transaction as installCp, after CP self-test but before any
// mutable renderer mapping. NC outer-shareable, no executable aliases.
// Both physical halves already belong to PE_current_console. Neither is
// part of the user allocation window. Retain until the device is reset.
IOReturn NativeAdrenoVm::installScanPair(bool ubwcFull) {
    namespace rgb=gaokun::packed;
    constexpr uint64_t ubwcBytes=0xfb4000ULL;
    constexpr uint64_t ubwcGpu0=0x90000000ULL, ubwcGpu1=0x91000000ULL;
    constexpr uint64_t ubwcPa0=0xc6200000ULL, ubwcPa1=0xc7200000ULL;
    const uint64_t endVa=ubwcFull?(ubwcGpu1+ubwcBytes):(rgb::gpu(1)+rgb::bytes);
    const size_t n=spanCount();
    if(!attached_ || poisoned_ || (n!=4 && n!=5) || objects_ || capacity_<n+2 ||
       !regions_[0].arena || regions_[1].arena || ranges_[0].iova<=endVa)
        return kIOReturnBadArgument;
    auto low=region(0);
    ArmSmmu4KRange *pair=ranges_+n;
    if(ubwcFull) {
        const uint64_t gpus[2]={ubwcGpu0,ubwcGpu1};
        const uint64_t pas[2]={ubwcPa0,ubwcPa1};
        for(unsigned i=0;i<2;++i) {
            if(regions_[0].tables->overlaps(pas[i],ubwcBytes))return kIOReturnBadArgument;
            pair[i]={gpus[i],pas[i],ubwcBytes,ArmSmmu4KRead|ArmSmmu4KWrite,0,2};
        }
    } else {
        for(unsigned i=0;i<2;++i) {
            if(regions_[0].tables->overlaps(rgb::plane(i),rgb::bytes))return kIOReturnBadArgument;
            pair[i]={rgb::gpu(i),rgb::plane(i),rgb::bytes,ArmSmmu4KRead|ArmSmmu4KWrite,0,2};
        }
    }
    ArmSmmu4KLiveResult result{};
    auto rc=ArmSmmu4KLiveUpdateContextBatch(&io_,streams_->bank,context_,&low,
        nullptr,0,&visibility_[0],pair,2,1,budget_,&result);
    if(rc)return fail(rc);
    insert(2,0);
    rc=observe();
    return rc?fail(rc):kIOReturnSuccess;
}
#endif

IOReturn NativeAdrenoVm::removeCp() {
    const size_t n=spanCount();
    if (!attached_ || poisoned_ || (n!=4 && n!=5) || objects_ || !regions_[0].arena)
        return kIOReturnBadArgument;
    auto low=region(0);
    ArmSmmu4KLiveResult result{};
    auto status=ArmSmmu4KLiveUpdateContextBatch(&io_, streams_->bank, context_, &low,
        nullptr,0,&visibility_[0],ranges_,n,0,budget_,&result);
    if(status)return fail(status);
    erase(0,n,0);
    return kIOReturnSuccess;
}
IOReturn NativeAdrenoVm::invalidateAsid() {
    if (!attached_ || poisoned_) return kIOReturnNotReady;
    uint64_t offset=0;
    for (const auto &r:regions_) if (r.state && r.state->context_offset) offset=r.state->context_offset;
    if (!offset) return kIOReturnNotReady;
    ArmSmmu4KProgramResult r{};
    const auto status=ArmSmmu4KSyncContextTlb(&io_,offset,context_->asid,0,budget_,&r);
    return status?fail(status):kIOReturnSuccess;
}
