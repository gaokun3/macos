// SPDX-License-Identifier: BSD-2-Clause-Patent
// Adapted from yzddmr6/onepluspad-2pro-macos 43924be. See ../LICENSE-oneplus.
#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

// Policy for automatically showing macOS's Accessibility Keyboard when neither
// the magnetic cover nor an external physical keyboard is attached.
enum ErhaiOskAction {
    ERHAI_OSK_NONE = 0,
    ERHAI_OSK_SHOW = 1,
    ERHAI_OSK_HIDE = 2,
};

typedef struct {
    bool initialized;
    bool coverAttached;
    unsigned externalCount;
    bool lastHasKeyboard;
} ErhaiOskPolicy;

typedef struct {
    enum ErhaiOskAction action;
    bool hasKeyboard;
    const char *reason;
} ErhaiOskDecision;

static inline void erhai_osk_init(ErhaiOskPolicy *p) {
    memset(p, 0, sizeof(*p));
}

static inline bool erhai_osk_streq(const char *a, const char *b) {
    return a && b && strcmp(a, b) == 0;
}

// USB HID Usage Tables, Generic Desktop / Keyboard. Count only real
// transports. The internal USB cover is handled separately after first input.
#define ERHAI_OSK_HID_PAGE_GENERIC_DESKTOP 0x01u
#define ERHAI_OSK_HID_USAGE_GD_KEYBOARD 0x06u
static inline bool erhai_osk_is_external_keyboard(bool builtIn, uint32_t vendorId,
    uint32_t productId, const char *transport, uint32_t page, uint32_t usage) {
    if (builtIn || page != 1 || usage != 6) return false;
    if (vendorId == 0x12d1 && productId == 0x10b8 && erhai_osk_streq(transport, "USB")) return false;
    return erhai_osk_streq(transport, "USB") || erhai_osk_streq(transport, "Bluetooth") ||
           erhai_osk_streq(transport, "Bluetooth Low Energy");
}

static inline bool gaokun_osk_flag(const char *args, const char *key) {
    if (!args) return false;
    const size_t len = strlen(key);
    unsigned matches = 0;
    while (*args) {
        args += strspn(args, " \t\r\n");
        const size_t n = strcspn(args, " \t\r\n");
        if (n >= len && !memcmp(args, key, len)) {
            if (n != len + 1 || args[len] != '1') return false;
            ++matches;
        }
        args += n;
    }
    return matches == 1;
}

static inline bool gaokun_osk_boot(const char *args) {
    return gaokun_osk_flag(args, "gaokun-osk=");
}

// A preference is not evidence of a visible panel. One recovery per confirmed
// lock, even if loginwindow posts more than one notification for the transition.
typedef struct {
    bool locked;
    bool requested;
    unsigned generation;
} GaokunOskLock;

static inline void gaokun_osk_transition(GaokunOskLock *s, bool locked) {
    if (s->locked == locked) return;
    ++s->generation;
    s->locked = locked;
    s->requested = false;
}

enum GaokunPanel { GK_PANEL_UNKNOWN, GK_PANEL_PRESENT, GK_PANEL_MISSING };

// The LoginWindow agent is destroyed at login. Bound service starts within
// that one session, including duplicate notifications during the transition.
static inline bool gaokun_osk_login_sync(unsigned *requests, bool login,
    bool wanted, bool running) {
    if (!login || !wanted || running || *requests >= 3) return false;
    ++*requests;
    return true;
}

static inline bool gaokun_osk_recover(GaokunOskLock *s, unsigned generation,
    bool hasKeyboard, bool enabled, bool shared, enum GaokunPanel panel) {
    if (generation != s->generation || !s->locked || s->requested ||
        hasKeyboard || !enabled || shared || panel != GK_PANEL_MISSING) return false;
    s->requested = true;
    return true;
}

// Without a physical keyboard the on-screen keyboard is the only way to type, at the login window too, so it comes
// back whenever it is closed. With one, it hides when the keyboard arrives and is otherwise the user's to open.
static inline ErhaiOskDecision erhai_osk_evaluate(ErhaiOskPolicy *p,
                                                  bool coverAttached,
                                                  unsigned externalCount,
                                                  bool oskEnabled,
                                                  bool switchControlActive) {
    p->coverAttached = coverAttached;
    p->externalCount = externalCount;
    const bool hasKeyboard = coverAttached || externalCount > 0;
    ErhaiOskDecision out = {ERHAI_OSK_NONE, hasKeyboard, "unchanged"};
    const bool wasInit = p->initialized;
    const bool changed = !wasInit || (hasKeyboard != p->lastHasKeyboard);
    p->initialized = true;
    p->lastHasKeyboard = hasKeyboard;

    // Never interfere when Switch Control is active.
    if (switchControlActive) {
        if (changed) out.reason = "switch-control-active";
        return out;
    }

    if (!hasKeyboard) {
        if (oskEnabled) {
            if (changed) out.reason = wasInit ? "already-shown" : "startup-already-shown";
            return out;
        }
        out.action = ERHAI_OSK_SHOW;
        out.reason = !wasInit ? "startup-no-keyboard" : changed ? "keyboard-removed" : "closed-without-keyboard";
        return out;
    }

    if (!changed) return out;
    if (!oskEnabled) {
        out.reason = wasInit ? "already-hidden" : "startup-already-hidden";
        return out;
    }
    out.action = ERHAI_OSK_HIDE;
    out.reason = wasInit ? "keyboard-present" : "startup-keyboard-present";
    return out;
}

#ifdef __cplusplus
}
#endif
