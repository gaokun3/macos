// SPDX-License-Identifier: BSD-2-Clause-Patent
// Check the production ticket boundaries without issuing a GPU command.
#include "GaokunFence.h"
#include <cassert>
#include <cstdint>

int main() {
    using Window = GaokunFenceWindow;
    Window w{};
    uint32_t retired = 0;
    auto noRead = [](uint32_t *) { assert(false); return false; };
    assert(w.observe(11, retired, noRead) == Window::Outside);
    w.begin(11);
    assert(w.observe(0, retired, noRead) == Window::Outside);
    assert(w.observe(10, retired, noRead) == Window::Outside);
    assert(w.observe(12, retired, noRead) == Window::Outside);
    auto observe = [&](uint32_t v, bool valid) {
        return w.observe(11, retired, [=](uint32_t *word) { *word = v; return valid; });
    };
    assert(observe(0, true) == Window::Changed);
    assert(observe(12, true) == Window::Changed);
    assert(observe(11, false) == Window::Changed);
    assert(retired == 0);
    assert(observe(10, true) == Window::Pending && retired == 10);
    assert(w.observe(11, retired, [&](uint32_t *word) {
        *word = 11;
        w.end();
        w.begin(11); // a different publication with the same upper bound
        return true;
    }) == Window::Changed);
    assert(retired == 10);
    assert(observe(11, true) == Window::Complete && retired == 11);
    w.end();
    w.generation = UINT32_MAX;
    w.begin(11);
    assert(w.observe(11, retired, noRead) == Window::Outside);
}
