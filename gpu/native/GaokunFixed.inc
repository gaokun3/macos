// SPDX-License-Identifier: BSD-2-Clause-Patent
// The four pinned CP ranges have no user BO handles and can never be freed
// by BoFree. Include them in all later overlap checks and table audits.
IOReturn NativeAdrenoVm::installCp(const ArmSmmu4KRange *fixed,size_t n) {
    if (!fixed || n!=4 || !attached_ || poisoned_ || spanCount() || objects_ ||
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
IOReturn NativeAdrenoVm::installScanPair() {
    namespace rgb=gaokun::packed;
    if(!attached_ || poisoned_ || spanCount()!=4 || objects_ || capacity_<6 ||
       !regions_[0].arena || regions_[1].arena || ranges_[0].iova<=rgb::gpu(1)+rgb::bytes)
        return kIOReturnBadArgument;
    auto low=region(0);
    ArmSmmu4KRange *pair=ranges_+4;
    for(unsigned i=0;i<2;++i) {
        if(regions_[0].tables->overlaps(rgb::plane(i),rgb::bytes))return kIOReturnBadArgument;
        pair[i]={rgb::gpu(i),rgb::plane(i),rgb::bytes,ArmSmmu4KRead|ArmSmmu4KWrite,0,2};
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
