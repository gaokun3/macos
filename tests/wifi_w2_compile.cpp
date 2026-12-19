// SPDX-License-Identifier: BSD-2-Clause-Patent
// Instantiate both templates with the target XNU compiler in an unlinked
// object. No register implementation or host-test code enters the image.
#include "GaokunWifiSmmu.h"
namespace GaokunWifi::Smmu {
struct QueueContract {
    bool exclusiveAndStopped() const;
    uint32_t read(unsigned) const;
    uint64_t read64(unsigned) const;
    void write(unsigned,uint32_t);
    void cleanRange(const void *,size_t);
    void spin() const;
};
template const char *attachWifi<QueueContract>(
    QueueContract &, Nvme::Tables &, const uint64_t *, const uint64_t *, unsigned,
    WifiTables &, const uint64_t *, const Buffer *, unsigned, uint64_t *, State &);
template const char *detachWifi<QueueContract>(
    QueueContract &, Nvme::Tables &, WifiTables &, State &);
}
