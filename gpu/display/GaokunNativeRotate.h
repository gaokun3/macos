// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include "NativeAdrenoClient.h"
#include <IOKit/IOKitLib.h>
#include <IOSurface/IOSurfaceRef.h>

namespace gaokun::rotate {

// One exclusive, linear pair. The renderer holds the source/consumer leases
// throughout each operation. A seed check does not replace the producer fence.
class NativePair final {
public:
    enum class State { Empty, Ready, InFlight, Quarantined };
    NativePair() = default;
    ~NativePair() { if (state_==State::Ready) detach(); }
    NativePair(const NativePair &) = delete;
    NativePair &operator=(const NativePair &) = delete;
    State state() const { return state_; }
    uint32_t fence() const { return fence_; }
    // Borrow the verified accelerator service (not the render connection)
    // from the Metal plugin. Own only the second IOKit connection.
    bool attachRenderer(io_service_t accelerator, IOSurfaceRef source, IOSurfaceRef output);
    // Do not drop the client/window after an ambiguous submission. The owner
    // must keep the entire pair alive until GPU teardown in that case.
    bool attach(io_connect_t ownedConnection, IOSurfaceRef source, IOSurfaceRef output);
    bool attach(const NativeAdrenoTransport &, IOSurfaceRef source, IOSurfaceRef output);
    bool submit(); // source retired, output exclusively held and not scanning
    bool retire(); // bounded wait + in-band marker, only true permits consumption
    // Use a non-null counter for commissioning. A rejected frame must never
    // reach the display. Only Ready permits another submission or detach.
    bool copyFrame(uint32_t *mismatchPixels=nullptr);
    bool detach(); // only once the output consumer has finished
private:
    State state_ = State::Empty;
    NativeAdrenoClient client_;
    IOSurfaceRef source_ = nullptr, output_ = nullptr;
    void *storage_ = nullptr;
    uint64_t handles_[5]{};
    uint64_t base_ = 0;
    io_connect_t owned_ = MACH_PORT_NULL;
    uint32_t fence_ = 0, marker_ = 0, words_ = 0;
    bool release();
    bool quarantine() { state_ = State::Quarantined; return false; }
};

} // namespace gaokun::rotate
