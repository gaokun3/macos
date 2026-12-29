// SPDX-License-Identifier: BSD-2-Clause-Patent
// The static arm64e kernel link needs definitions even for imported optional
// callbacks. A negative result delegates to AppleKeyStoreState's platform
// defaults. Keep the existing probe's aggregate counters and discard details.
#include <stdint.h>

extern "C" {
int native_aks_per_user_not_found(void) { return -1; }
int native_aks_soft_screen_lock(void) { return -1; }
void native_aks_call_detail(uint32_t, uint32_t, uint64_t, int32_t) {}
}
