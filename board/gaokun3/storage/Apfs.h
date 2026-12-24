// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>
#include <string.h>
namespace GkApfs {
// Validate the physical NX superblock before publishing a read-only device.
// The APFS driver still has to select and validate the actual checkpoints.
inline bool valid(const uint32_t *b, uint64_t sectors) {
    if (!b || memcmp(b + 8, "NXSB", 4) || b[9] != 4096 || (b[6] & 0xffff) != 1)
        return false;
    uint64_t count = b[10] | (uint64_t(b[11]) << 32);
    if (!count || count > sectors / 8)
        return false;
    constexpr uint64_t m = 0xffffffff;
    uint64_t a = 0, c = 0;
    for (unsigned i = 2; i < 1024; ++i) {
        a += b[i];
        c += a;
    }
    uint32_t lo = m - ((a + c) % m), hi = m - ((a + lo) % m);
    return b[0] == lo && b[1] == hi;
}
} // namespace GkApfs
