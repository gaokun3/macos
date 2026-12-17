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
