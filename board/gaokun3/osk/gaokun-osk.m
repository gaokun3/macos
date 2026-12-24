// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. See ../LICENSE-oneplus.
// Gaokun3 adaptation of 43924be userland/osk/erhai-osk.m. No event taps,
// keystrokes, screen images, window titles or device identities.
#include <sys/sysctl.h>
#import <Foundation/Foundation.h>
#import <AppKit/NSRunningApplication.h>
#import <AppKit/NSWorkspace.h>
#import <CoreGraphics/CoreGraphics.h>
#include <IOKit/IOKitLib.h>
#include <IOKit/IOMessage.h>
#include <IOKit/hid/IOHIDKeys.h>
#include <IOKit/hid/IOHIDUsageTables.h>
#include <dispatch/dispatch.h>
#include <dlfcn.h>
#include <os/log.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "OskPolicy.h"

_Static_assert(ERHAI_OSK_HID_PAGE_GENERIC_DESKTOP == kHIDPage_GenericDesktop &&
                   ERHAI_OSK_HID_USAGE_GD_KEYBOARD == kHIDUsage_GD_Keyboard,
               "OskPolicy.h HID keyboard usage constants must match IOHIDUsageTables.h");

#define APP_ID "org.gaokun3.osk"
#define COVER_CLASS "GaokunBoardHid"
#define COVER_ATTACH_KEY "GaokunKeyboardReady"
// Posted to the distributed center by UAVirtualKeyboardSetEnabled (UniversalAccessCore) after it writes the setting,
// with the poster's pid in userInfo (libUAPreferences UAPreferencesSendNotification).
#define UA_DOMAIN CFSTR("com.apple.universalaccess")
#define UA_CHANGED CFSTR("UniversalAccessDomainAssistiveControlSettingsDidChangeNotification")
#define SCREEN_LOCK CFSTR("com.apple.screenIsLocked")
#define SCREEN_UNLOCK CFSTR("com.apple.screenIsUnlocked")
#define ASSIST_ID @"com.apple.inputmethod.AssistiveControl"

typedef Boolean (*UABoolGetFn)(void);
typedef void (*UAVirtualKeyboardSetFn)(Boolean enabled,
                                       Boolean dwell,
                                       Boolean startStopAssistiveControl,
                                       Boolean startStopDwell);

typedef struct {
    bool ready;
    const char *library;
    UABoolGetFn isEnabled;
    UAVirtualKeyboardSetFn setEnabled;
    UABoolGetFn switchControlEnabled;
    UABoolGetFn outsideLoginWindow;
    UABoolGetFn dwellEnabled;
    UABoolGetFn touchEnabled;
    void (*syncAssistive)(void);
    void (*stopAssistive)(void);
    char error[160];
} UaBackend;

static UaBackend gUa;
static ErhaiOskPolicy gPolicy;
static IONotificationPortRef port;
static io_iterator_t added, removed;
static io_service_t cover;
static io_object_t interest;
static bool openedByUs;
static GaokunOskLock gLock;

static bool loadUaBackend(void) {
    static const char *const kLibs[] = {
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/Versions/A/Frameworks/UniversalAccessCore.framework/Versions/A/UniversalAccessCore",
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/Frameworks/UniversalAccessCore.framework/UniversalAccessCore",
        "/System/Library/PrivateFrameworks/UniversalAccess.framework/UniversalAccess",
        "/usr/lib/libUniversalAccess.dylib",
    };
    memset(&gUa, 0, sizeof(gUa));
    for (size_t i = 0; i < sizeof(kLibs) / sizeof(kLibs[0]); ++i) {
        void *handle = dlopen(kLibs[i], RTLD_LAZY | RTLD_LOCAL);
        if (!handle) continue;
        UABoolGetFn isEn = (UABoolGetFn)dlsym(handle, "UAVirtualKeyboardIsEnabled");
        UAVirtualKeyboardSetFn setEn = (UAVirtualKeyboardSetFn)dlsym(handle, "UAVirtualKeyboardSetEnabled");
        if (!isEn || !setEn) continue;
        gUa.ready = true;
        gUa.library = kLibs[i];
        gUa.isEnabled = isEn;
        gUa.setEnabled = setEn;
        gUa.switchControlEnabled = (UABoolGetFn)dlsym(handle, "UASwitchControlIsEnabled");
        gUa.outsideLoginWindow = (UABoolGetFn)dlsym(handle, "UAIsRunningOutsideLoginWindowSession");
        gUa.dwellEnabled = (UABoolGetFn)dlsym(handle, "UADwellIsEnabled");
        gUa.syncAssistive = (void (*)(void))dlsym(handle, "UAStartStopAssistiveControlProcessAsNeeded");
        return true;
    }
    snprintf(gUa.error, sizeof(gUa.error),
             "UniversalAccessCore symbols UAVirtualKeyboardIsEnabled/SetEnabled unavailable");
    return false;
}

static const char *sessionName(void) {
    if (!gUa.outsideLoginWindow) return "unknown";
    return gUa.outsideLoginWindow() ? "aqua" : "loginwindow";
}

static bool readBoolProperty(io_service_t service, CFStringRef key, bool *out) {
    if (!service) return false;
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFBooleanGetTypeID()) {
            *out = CFBooleanGetValue((CFBooleanRef)v) != false;
            ok = true;
        } else if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongType, &n)) {
                *out = (n != 0);
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static bool readUint32Property(io_service_t service, CFStringRef key, uint32_t *out) {
    if (!service) return false;
    CFTypeRef v = IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    bool ok = false;
    if (v) {
        if (CFGetTypeID(v) == CFNumberGetTypeID()) {
            long long n = 0;
            if (CFNumberGetValue((CFNumberRef)v, kCFNumberLongLongType, &n) && n >= 0) {
                *out = (uint32_t)n;
                ok = true;
            }
        }
        CFRelease(v);
    }
    return ok;
}

static void readStringProperty(io_service_t service, CFStringRef key, bool searchParents, char *out, size_t cap) {
    if (!cap) return;
    out[0] = '\0';
    if (!service) return;
    CFTypeRef v = searchParents
        ? IORegistryEntrySearchCFProperty(service, kIOServicePlane, key, kCFAllocatorDefault,
                                          kIORegistryIterateRecursively | kIORegistryIterateParents)
        : IORegistryEntryCreateCFProperty(service, key, kCFAllocatorDefault, 0);
    if (v) {
        if (CFGetTypeID(v) == CFStringGetTypeID()) {
            CFStringGetCString((CFStringRef)v, out, (CFIndex)cap, kCFStringEncodingUTF8);
        }
        CFRelease(v);
    }
}

static bool reconcile(void);
static void coverChanged(void *ref, io_service_t service, natural_t message, void *arg) {
    (void)ref; (void)service; (void)arg;
    if (message == kIOMessageServicePropertyChange || message == kIOMessageServiceIsTerminated)
        dispatch_async(dispatch_get_main_queue(), ^{ reconcile(); });
}

static bool reconcile(void) {
    @autoreleasepool {
        io_iterator_t it = 0;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &it)
            != KERN_SUCCESS) return false;
        unsigned physical = 0;
        bool live = false;
        io_service_t found = 0;
        for (io_service_t s; (s = IOIteratorNext(it));) {
            bool builtIn = false;
            uint32_t page = 0, usage = 0, vid = 0, pid = 0;
            char transport[64] = {};
            readBoolProperty(s, CFSTR(kIOHIDBuiltInKey), &builtIn);
            readUint32Property(s, CFSTR(kIOHIDPrimaryUsagePageKey), &page);
            readUint32Property(s, CFSTR(kIOHIDPrimaryUsageKey), &usage);
            readUint32Property(s, CFSTR(kIOHIDVendorIDKey), &vid);
            readUint32Property(s, CFSTR(kIOHIDProductIDKey), &pid);
            readStringProperty(s, CFSTR(kIOHIDTransportKey), true, transport, sizeof(transport));
            if (!found && IOObjectConformsTo(s, COVER_CLASS) && vid == 0x12d1 && pid == 0x10b8) {
                found = s;
                continue;
            }
            physical += erhai_osk_is_external_keyboard(builtIn, vid, pid, transport, page, usage);
            IOObjectRelease(s);
        }
        const bool complete = IOIteratorIsValid(it);
        IOObjectRelease(it);
        if (!complete) {
            if (found) IOObjectRelease(found);
            return false;
        }
        if (cover != found || (cover && !interest)) {
            if (interest) IOObjectRelease(interest);
            interest = 0;
            if (found) IOServiceAddInterestNotification(port, found, kIOGeneralInterest,
                                                         coverChanged, NULL, &interest);
        }
        if (cover) IOObjectRelease(cover);
        cover = found;
        if (cover && interest) readBoolProperty(cover, CFSTR(COVER_ATTACH_KEY), &live);
        const bool enabled = gUa.isEnabled();
        const bool switches = gUa.switchControlEnabled();
        const ErhaiOskDecision d = erhai_osk_evaluate(&gPolicy, live, physical, enabled, switches);
        if (d.action == ERHAI_OSK_SHOW) {
            gUa.setEnabled(true, false, true, true);
            openedByUs = gUa.isEnabled();
        } else if (d.action == ERHAI_OSK_HIDE && openedByUs) {
            gUa.setEnabled(false, false, true, true);
            openedByUs = false;
        }
        return !d.hasKeyboard && !switches && d.action == ERHAI_OSK_NONE && enabled;
    }
}

// The same Aqua session can lock without a HID or UA preference change.
// Distributed notifications are hints only. Check WindowServer's session
// again before taking any action, including when starting already locked.
static bool lockedConsole(void) {
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    NSNumber *uid = session[(__bridge NSString *)kCGSessionUserIDKey];
    return uid && uid.unsignedIntValue == getuid() &&
        [session[(__bridge NSString *)kCGSessionOnConsoleKey] boolValue] &&
        [session[(__bridge NSString *)kCGSessionLoginDoneKey] boolValue] &&
        [session[@"CGSSessionScreenIsLocked"] boolValue];
}

static enum GaokunPanel panelState(pid_t helper) {
    // Only the system keyboard and loginwindow geometry are considered.
    // An unavailable list cannot justify a service restart.
    NSArray *windows = CFBridgingRelease(CGWindowListCopyWindowInfo(
        kCGWindowListOptionOnScreenOnly, kCGNullWindowID));
    if (!windows.count) return GK_PANEL_UNKNOWN;
    CGRect display = CGDisplayBounds(CGMainDisplayID());
    if (CGRectIsEmpty(display)) return GK_PANEL_UNKNOWN;
    NSArray<NSRunningApplication *> *logins =
        [NSRunningApplication runningApplicationsWithBundleIdentifier:@"com.apple.loginwindow"];
    pid_t login = logins.count == 1 ? logins.firstObject.processIdentifier : -1;
    for (NSDictionary *w in windows) {
        pid_t owner = [w[(__bridge NSString *)kCGWindowOwnerPID] intValue];
        if (owner <= 0 || (owner != helper && owner != login)) continue;
        CGRect frame;
        NSDictionary *bounds = w[(__bridge NSString *)kCGWindowBounds];
        NSNumber *alpha = w[(__bridge NSString *)kCGWindowAlpha];
        if (!bounds || !alpha ||
            !CGRectMakeWithDictionaryRepresentation((__bridge CFDictionaryRef)bounds, &frame))
            return GK_PANEL_UNKNOWN;
        // CGWindow lists on-screen windows front to back, including those
        // behind loginwindow. This is a visibility hint, not pixel evidence.
        if (owner == login && alpha.doubleValue == 1 && CGRectContainsRect(frame, display))
            return GK_PANEL_MISSING;
        if (owner == helper && alpha.doubleValue > 0 && CGRectIntersectsRect(display, frame))
            return GK_PANEL_PRESENT;
    }
    return GK_PANEL_MISSING;
}

static void inspectLock(unsigned generation) {
    @autoreleasepool {
        if (generation != gLock.generation || !lockedConsole()) return;
        CFPreferencesAppSynchronize(UA_DOMAIN);
        if (!reconcile() || !gUa.syncAssistive) return;
        NSArray<NSRunningApplication *> *apps =
            [NSRunningApplication runningApplicationsWithBundleIdentifier:ASSIST_ID];
        if (!apps.count) {
            // SetEnabled(true, ...) alone skips the notification if already enabled.
            gUa.syncAssistive();
            return;
        }
        if (apps.count != 1) return;
        NSRunningApplication *app = apps.firstObject;
        if (app.processIdentifier <= 0 || app.terminated || !app.finishedLaunching ||
            ![app.executableURL.path isEqualToString:
                @"/System/Library/Input Methods/Assistive Control.app/Contents/MacOS/Assistive Control"]) return;
        if (app.hidden) { [app unhide]; return; }
        enum GaokunPanel panel = panelState(app.processIdentifier);
        bool shared = !gUa.dwellEnabled || gUa.dwellEnabled() ||
                      !gUa.touchEnabled || gUa.touchEnabled() || gUa.switchControlEnabled();
        os_log_info(OS_LOG_DEFAULT, "Gaokun OSK lock panel=%d shared=%d", (int)panel, shared);
        if (!gUa.stopAssistive || !lockedConsole() || app.terminated ||
            !gaokun_osk_recover(&gLock, generation, gPolicy.lastHasKeyboard,
                                 gUa.isEnabled(), shared, panel)) return;
        // Use the same service lifecycle as UniversalAccessCore (26C5035r).
        // Preserve the enabled preference across the transition. No kill,
        // password field access, custom lock window or synthetic events.
        dispatch_source_t exitSource = dispatch_source_create(DISPATCH_SOURCE_TYPE_PROC,
            (uintptr_t)app.processIdentifier, DISPATCH_PROC_EXIT, dispatch_get_main_queue());
        if (!exitSource) return;
        dispatch_source_set_event_handler(exitSource, ^{
            dispatch_source_cancel(exitSource);
            gUa.syncAssistive();
        });
        dispatch_resume(exitSource);
        gUa.stopAssistive();
        // Bound the lifetime of the exit observation if the service stays up.
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{
            if (!dispatch_source_testcancel(exitSource)) {
                dispatch_source_cancel(exitSource);
                gUa.syncAssistive();
            }
        });
    }
}

static void checkSession(void) {
    static unsigned event;
    const unsigned current = ++event;
    if (!lockedConsole()) gaokun_osk_transition(&gLock, false);
    // The notification can precede the session dictionary update. Confirm
    // it after the system's Space transition and discard superseded work.
    dispatch_after(dispatch_time(DISPATCH_TIME_NOW, NSEC_PER_SEC), dispatch_get_main_queue(), ^{
        if (event != current) return;
        gaokun_osk_transition(&gLock, lockedConsole());
        if (gLock.locked && !gLock.requested) inspectLock(gLock.generation);
    });
}

static void screenChanged(CFNotificationCenterRef center, void *observer, CFNotificationName name,
                          const void *object, CFDictionaryRef info) {
    (void)center; (void)observer; (void)name; (void)object; (void)info;
    dispatch_async(dispatch_get_main_queue(), ^{ checkSession(); });
}

// #15791: the login agent survived the transition to SecurityAgent, but
// Assistive Control exited. No screenIsLocked event or Aqua session exists
// here. Re-evaluate HID policy first, then ask UA to reconcile its own
// process if the preference was already enabled. Never stop a login helper.
static bool inLoginWindow(void) {
    if (gUa.outsideLoginWindow) return !gUa.outsideLoginWindow();
    // The plist admits only LoginWindow and Aqua. Fail closed on an
    // unknown session if the optional UA session predicate is absent.
    NSDictionary *session = CFBridgingRelease(CGSessionCopyCurrentDictionary());
    NSNumber *done = session[(__bridge NSString *)kCGSessionLoginDoneKey];
    return geteuid() == 0 && done && !done.boolValue;
}

static void checkLogin(void) {
    @autoreleasepool {
        static unsigned requests;
        if (!inLoginWindow() || requests >= 3) return;
        CFPreferencesAppSynchronize(UA_DOMAIN);
        // A SHOW decision has already called setEnabled with start=true.
        if (!reconcile()) return;
        NSArray *apps = [NSRunningApplication runningApplicationsWithBundleIdentifier:ASSIST_ID];
        if (!gaokun_osk_login_sync(&requests, inLoginWindow(), gUa.isEnabled() &&
            !gPolicy.lastHasKeyboard && !gUa.switchControlEnabled(), apps.count != 0)) return;
        if (gUa.syncAssistive) gUa.syncAssistive();
        else gUa.setEnabled(true, false, true, false);
    }
}

static void monitorLogin(void) {
    NSNotificationCenter *center = NSWorkspace.sharedWorkspace.notificationCenter;
    for (NSString *name in @[NSWorkspaceDidLaunchApplicationNotification,
                             NSWorkspaceDidTerminateApplicationNotification]) {
        [center addObserverForName:name object:nil queue:NSOperationQueue.mainQueue
            usingBlock:^(NSNotification *note) {
                NSRunningApplication *app = note.userInfo[NSWorkspaceApplicationKey];
                BOOL exiting = [note.name isEqualToString:NSWorkspaceDidTerminateApplicationNotification];
                if (exiting ? ![app.bundleIdentifier isEqualToString:ASSIST_ID] :
                    ![app.executableURL.lastPathComponent isEqualToString:@"SecurityAgent"]) return;
                dispatch_async(dispatch_get_main_queue(), ^{ checkLogin(); });
            }];
    }
    // Early LoginWindow can start before NSWorkspace receives events. Cover
    // startup and the observed 2–4 s handover, without a permanent poll.
    for (int second = 1; second <= 9; second += 4) {
        dispatch_after(dispatch_time(DISPATCH_TIME_NOW, second * NSEC_PER_SEC),
                       dispatch_get_main_queue(), ^{ checkLogin(); });
    }
}

static void monitorLock(void) {
    void *ua = dlopen("/usr/lib/libUniversalAccess.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (ua) gUa.stopAssistive = (void (*)(void))dlsym(ua, "_UniversalAccessAssistiveControlStop");
    void *ax = dlopen("/usr/lib/libAccessibility.dylib", RTLD_LAZY | RTLD_LOCAL);
    if (ax) gUa.touchEnabled = (UABoolGetFn)dlsym(ax, "_AXSAssistiveTouchEnabled");
    CFNotificationCenterRef center = CFNotificationCenterGetDistributedCenter();
    CFNotificationCenterAddObserver(center, &gLock, screenChanged, SCREEN_LOCK,
        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
    CFNotificationCenterAddObserver(center, &gLock, screenChanged, SCREEN_UNLOCK,
        NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
    [NSWorkspace.sharedWorkspace.notificationCenter
        addObserverForName:NSWorkspaceScreensDidWakeNotification object:nil
        queue:NSOperationQueue.mainQueue usingBlock:^(NSNotification *note) {
            (void)note; checkSession();
        }];
    checkSession();
}

static void changed(void *ref, io_iterator_t it) {
    (void)ref;
    for (io_service_t s; (s = IOIteratorNext(it));) IOObjectRelease(s);
    reconcile();
}

static void uaChanged(CFNotificationCenterRef center, void *observer, CFNotificationName name,
                      const void *object, CFDictionaryRef info) {
    (void)center; (void)observer; (void)name; (void)object;
    CFNumberRef pid = info ? CFDictionaryGetValue(info, CFSTR("pid")) : NULL;
    int sender = 0;
    if (pid && CFGetTypeID(pid) == CFNumberGetTypeID() &&
        CFNumberGetValue(pid, kCFNumberIntType, &sender) && sender == getpid()) return;
    CFPreferencesAppSynchronize(UA_DOMAIN);
    dispatch_async(dispatch_get_main_queue(), ^{ reconcile(); });
}

int main(int argc, char **argv) {
    @autoreleasepool {
        const bool probe = argc == 2 && !strcmp(argv[1], "--probe");
        bool lockRecovery = false;
        if (argc > 1 && !probe) return 2;
        // An installed agent is inert on all previous kernels and when opted out.
        if (!probe) {
            char args[4096] = {};
            size_t n = sizeof(args);
            if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) ||
                n >= sizeof(args) || !gaokun_osk_boot(args)) return 0;
            lockRecovery = gaokun_osk_flag(args, "gaokun-osk-lock=");
        }
        if (!loadUaBackend() || !gUa.switchControlEnabled) return 0;
        if (probe) {
            printf("UniversalAccessCore available, session %s\n", sessionName());
            return 0;
        }
        port = IONotificationPortCreate(kIOMainPortDefault);
        if (!port) return 1;
        IONotificationPortSetDispatchQueue(port, dispatch_get_main_queue());
        if (IOServiceAddMatchingNotification(port, kIOTerminatedNotification,
                                            IOServiceMatching("IOHIDDevice"), changed, NULL, &removed) ||
            IOServiceAddMatchingNotification(port, kIOFirstMatchNotification,
                                            IOServiceMatching("IOHIDDevice"), changed, NULL, &added)) return 1;
        for (io_service_t s; (s = IOIteratorNext(removed));) IOObjectRelease(s);
        CFNotificationCenterAddObserver(CFNotificationCenterGetDistributedCenter(), NULL,
            uaChanged, UA_CHANGED, NULL, CFNotificationSuspensionBehaviorDeliverImmediately);
        changed(NULL, added);
        if (lockRecovery) {
            if (inLoginWindow()) monitorLogin();
            else if (gUa.outsideLoginWindow) monitorLock();
        }
        CFRunLoopRun();
        return 0;
    }
}
