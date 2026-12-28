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
// Only the normal MP host is eligible. No MP diagnostics, route probes or
// changes to controller ownership belong to the display worker.
constexpr bool liveWithCover(unsigned cover, bool optIn, unsigned pair, unsigned wifi,
                             bool ubwc, bool survey) {
    return cover==1 && optIn && postFence(pair) && wifi==5 && ubwc && !survey;
}
// Wait for the one-shot cover DRV2 rail vote and hc->start() before arming
// live GPU DCVS, idle-frame omission, parallel imports, or swap dispatch.
constexpr bool liveReady(unsigned cover, bool withCover, bool coverHostReady) {
    return !cover || (withCover && coverHostReady);
}
constexpr bool liveFlex(bool adopt, unsigned cover, bool withCover, unsigned boMode) {
    return adopt && (!cover || withCover) && boMode>=2 && boMode<=5;
}
// Background macOS daemons keep idle per-process VMs open all session, so
// gate WSQ/PAR on recent non-compositor GPU submits rather than VM count.
constexpr unsigned long long kPerProcActiveWindowUs = 250000ULL;
constexpr bool perProcSubmitActive(unsigned long long lastSubmitUs, unsigned long long nowUs,
                                   unsigned long long windowUs = kPerProcActiveWindowUs) {
    return lastSubmitUs != 0ULL && windowUs != 0ULL && nowUs >= lastSubmitUs &&
           (nowUs - lastSubmitUs) < windowUs;
}
constexpr unsigned scanout(unsigned p) { return needsLease(p) ? 4u : p; }
}
