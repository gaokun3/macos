// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <algorithm>
#include <cstddef>
#include <span>

namespace gktm {
// Slots include IBs, imports and event points. NativeAdreno's ordinary
// submission has room for 128 IBs; its Flex path has a separate limit.
constexpr size_t nativeIbs = 128;
constexpr size_t slots = 255;
constexpr size_t jobEnd(std::span<const size_t> starts,size_t count,
                        size_t first,size_t room,size_t signals) {
    if(first>=count || room>slots)return first;
    const auto available=std::min(room,nativeIbs);
    const auto left=count-first;
    if(left<=available && signals<=room-left)return count;
    const auto last=first+std::min(available,left-1);
    const auto high=std::upper_bound(starts.begin(),starts.end(),last);
    if(high==starts.begin() || high[-1]<=first)return first;
    return high[-1];
}
}
