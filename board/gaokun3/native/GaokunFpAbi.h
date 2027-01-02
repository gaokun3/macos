// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stdint.h>

#define GKFP_ABI_VERSION 3
#define GKFP_STR_IMPL(x) #x
#define GKFP_STR(x) GKFP_STR_IMPL(x)
#define GKFP_ABI_TOKEN " abi=" GKFP_STR(GKFP_ABI_VERSION) " "

namespace gkfp {
constexpr unsigned abiVersion = GKFP_ABI_VERSION;
// No arguments. Poll returns one scalar (0 waiting, 1 down, 2 up).
// Capture and Baseline each return one Frame. Selectors 0..5 are Phase 1.
// After Init or lift, ArmDown starts the next press. Cancel abandons
// the current press without unloading the TA. Keep the key clear for Baseline.
// ArmBioUnlock (8) arms AKS BioUnlocked (no args).
// AddAcmMatch (9) injects a verified Touch ID BiometryMatched credential into ACM.
enum Method : uint32_t {
    Init, ArmDown, Poll, Capture, ArmUp, Shutdown, Cancel, Baseline,
    ArmBioUnlock, AddAcmMatch
};
constexpr unsigned width = 36, height = 160;
struct Frame { uint16_t sample[width * height]; };
static_assert(sizeof(Frame) == 11520, "GDIX5125 frame");

constexpr unsigned acmMaxCtx = 256;
struct AcmMatch {
    uint32_t user_id;
    uint8_t identity_uuid[16];
    uint8_t catacomb_uuid[16];
    uint8_t db_hash[32];
    uint8_t keybag_uuid[16];
    uint32_t acm_context_len;
    uint32_t acm_scope;
    uint8_t acm_context[acmMaxCtx];
};
}
