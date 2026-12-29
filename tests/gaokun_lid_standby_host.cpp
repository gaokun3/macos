// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <assert.h>
#include <stdio.h>
#include <stdint.h>
#include "GaokunBacklightLevels.h"
#include "GaokunLidStandby.h"

namespace {

void testBacklightLevelsAndBlank() {
    // Explicit off requests return 0 (blank); positive sub-floor clamps to floor (82).
    assert(gaokun_bl::clamp(-10) == 0u);
    assert(gaokun_bl::clamp(0) == 0u);
    assert(gaokun_bl::clamp(1) == gaokun_bl::floor);
    assert(gaokun_bl::clamp(81) == gaokun_bl::floor);
    assert(gaokun_bl::clamp(82) == gaokun_bl::floor);
    assert(gaokun_bl::clamp(2048) == 2048u);
    assert(gaokun_bl::clamp(5000) == gaokun_bl::ceiling);

    // CoreBrightness fixed-point 16.16 nits: <= 0 blanks, positive clamps >= floor.
    assert(gaokun_bl::nitsToLevel(-1, 5, 400) == 0u);
    assert(gaokun_bl::nitsToLevel(0, 5, 400) == 0u);
    assert(gaokun_bl::nitsToLevel(1, 5, 400) == gaokun_bl::floor);
    assert(gaokun_bl::nitsToLevel(5 << 16, 5, 400) == gaokun_bl::floor);
    assert(gaokun_bl::nitsToLevel(400 << 16, 5, 400) == gaokun_bl::ceiling);

    // milliNits reports 0 when blanked, min nits at floor, max at ceiling.
    assert(gaokun_bl::milliNits(0, 5, 400) == 0u);
    assert(gaokun_bl::milliNits(gaokun_bl::floor, 5, 400) == 5000u);
    assert(gaokun_bl::milliNits(gaokun_bl::ceiling, 5, 400) == 400000u);

    // Sysctl percentToLevel(0) stays at dimmest visible floor (82), never blanks.
    assert(gaokun_bl::percentToLevel(0) == gaokun_bl::floor);
    assert(gaokun_bl::percentToLevel(100) == gaokun_bl::ceiling);
    assert(gaokun_bl::levelToPercent(0) == -1);
    assert(gaokun_bl::levelToPercent(gaokun_bl::floor) == 0);
    assert(gaokun_bl::levelToPercent(gaokun_bl::ceiling) == 100);

    // Fade to 0 never emits forbidden 1..(floor-1) DBV values, landing on 0 at end.
    for (uint64_t t = 0; t < 500; t += 16) {
        const uint32_t v = gaokun_bl::fadeStepLevel(2000, 0, t, 500);
        assert(v >= gaokun_bl::floor && v <= gaokun_bl::ceiling);
    }
    assert(gaokun_bl::fadeStepLevel(2000, 0, 500, 500) == 0u);
    assert(gaokun_bl::fadeStepLevel(0, 2000, 0, 500) == gaokun_bl::floor);
    assert(gaokun_bl::fadeStepLevel(0, 2000, 500, 500) == 2000u);
    assert(gaokun_bl::fadeStepLevel(2000, 0, 0, 0) == 0u);
    assert(gaokun_bl::payload(0) == 0xff000051u);

    // Precheck distinguishes ready, transient command-engine busy, and hard DSI faults.
    using gaokun_bl::Precheck;
    assert(gaokun_bl::precheck(3u, 0x8u, 0u, 0u) == Precheck::Ready);
    assert(gaokun_bl::available(3u, 0x8u, 0u, 0u));
    assert(gaokun_bl::precheck(3u, 0x9u, 0u, 0u) == Precheck::TransientBusy);
    assert(gaokun_bl::precheck(3u, 0x2u, 0u, 0u) == Precheck::TransientBusy);
    assert(gaokun_bl::precheck(3u, 0x4u, 0u, 0u) == Precheck::TransientBusy);
    assert(gaokun_bl::precheck(3u, 0x80000008u, 0u, 0u) == Precheck::TransientBusy);
    assert(!gaokun_bl::available(3u, 0x1u, 0u, 0u));
    assert(gaokun_bl::precheck(UINT32_MAX, 0u, 0u, 0u) == Precheck::HardFault);
    assert(gaokun_bl::precheck(1u, 0u, 0u, 0u) == Precheck::HardFault);
    assert(gaokun_bl::precheck(3u, 0u, 1u, 0u) == Precheck::HardFault);
    assert(gaokun_bl::precheck(3u, 0u, 0u, 1u) == Precheck::HardFault);
}

void testLidDebounce() {
    using gaokun_standby::ClamshellAction;
    gaokun_standby::LidDebounce d{};

    // Booted open: no spurious clamshell notification.
    assert(d.observe(false) == ClamshellAction::None);
    assert(!d.stableClosed);
    assert(d.observe(false) == ClamshellAction::None);

    // Single close glitch is ignored when next sample is open.
    assert(d.observe(true) == ClamshellAction::None);
    assert(!d.stableClosed);
    assert(d.observe(false) == ClamshellAction::None);
    assert(!d.stableClosed);

    // 2 consecutive closed samples confirm Closed once.
    assert(d.observe(true) == ClamshellAction::None);
    assert(d.observe(true) == ClamshellAction::Closed);
    assert(d.stableClosed);
    assert(d.observe(true) == ClamshellAction::None);

    // Single open glitch ignored.
    assert(d.observe(false) == ClamshellAction::None);
    assert(d.stableClosed);
    assert(d.observe(true) == ClamshellAction::None);

    // Fault reset clears stale partial transition so recovery requires 2 clean samples.
    assert(d.observe(false) == ClamshellAction::None);
    d.resetPending();
    assert(d.observe(false) == ClamshellAction::None);
    assert(d.stableClosed);

    // 2nd consecutive post-reset open sample confirms Opened once.
    assert(d.observe(false) == ClamshellAction::Opened);
    assert(!d.stableClosed);
    assert(d.observe(false) == ClamshellAction::None);

    // Booted already closed reports Closed on first sample.
    gaokun_standby::LidDebounce bootedClosed{};
    assert(bootedClosed.observe(true) == ClamshellAction::Closed);
    assert(bootedClosed.stableClosed);
    assert(bootedClosed.observe(true) == ClamshellAction::None);

    // Bounded exponential EC fault backoff keeps lid polling alive.
    assert(gaokun_standby::ecBackoffMs(0u) == 250u);
    assert(gaokun_standby::ecBackoffMs(1u) == 250u);
    assert(gaokun_standby::ecBackoffMs(2u) == 250u);
    assert(gaokun_standby::ecBackoffMs(3u) == 500u);
    assert(gaokun_standby::ecBackoffMs(4u) == 1000u);
    assert(gaokun_standby::ecBackoffMs(5u) == 2000u);
    assert(gaokun_standby::ecBackoffMs(99u) == 2000u);
}

void testTouchLidGateAndEffectiveBacklight() {
    using gaokun_standby::TouchAction;
    gaokun_standby::TouchLidGate gate{};

    assert(gate.step(false) == TouchAction::Pass);
    assert(gate.step(false) == TouchAction::Pass);

    // Closing lid emits one Release frame then Drops all subsequent contacts.
    assert(gate.step(true) == TouchAction::Release);
    assert(gate.step(true) == TouchAction::Drop);
    assert(gate.step(true) == TouchAction::Drop);

    // Reopening restores Pass immediately; re-closing emits Release again.
    assert(gate.step(false) == TouchAction::Pass);
    assert(gate.step(true) == TouchAction::Release);
    assert(gate.step(true) == TouchAction::Drop);

    // Effective backlight blanks when lid is closed while keeping level for wake.
    assert(gaokun_standby::effectiveBacklightLevel(1663, false) == 1663u);
    assert(gaokun_standby::effectiveBacklightLevel(1663, true) == 0u);
    assert(gaokun_standby::effectiveBacklightLevel(0, false) == 0u);
}

} // namespace

int main() {
    testBacklightLevelsAndBlank();
    testLidDebounce();
    testTouchLidGateAndEffectiveBacklight();
    puts("PASS gaokun_lid_standby_host (backlight blank/fade, lid debounce, touch lid gate)");
    return 0;
}
