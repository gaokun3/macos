// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

// The panel owner, SPI worker and backlight must agree on the raw boot
// value. In particular, normalising the pair only in the session leaves
// the backlight without the DSI command lock (#92306, #92915).
namespace GaokunPanelMode {
// View selection only. Descriptor matching, page attributes, producer
// completion and both scanout fences are checked separately, on every frame.
enum class View { Copyback, Seed, Active };
constexpr View sourceView(bool enabled, bool healthy, bool ready, bool preserveSeed) {
    if (!enabled || !healthy) return View::Copyback;
    if (ready) return View::Active;
    return preserveSeed ? View::Seed : View::Copyback;
}
constexpr bool pack(unsigned p) { return p == 5 || p == 6; }
constexpr bool postFence(unsigned p) { return p == 9; }
constexpr bool descriptor(unsigned p) { return p == 8 || postFence(p); }
constexpr bool imports(unsigned p) { return p == 7 || descriptor(p); }
constexpr bool needsLease(unsigned p) { return p == 4 || pack(p) || imports(p); }
constexpr bool runtime(unsigned p) { return p == 3 || needsLease(p); }
constexpr unsigned scanout(unsigned p) { return needsLease(p) ? 4u : p; }
}
