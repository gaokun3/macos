// SPDX-License-Identifier: BSD-2-Clause-Patent
// Copyright (c) 2026 yzddMr6 and contributors. See ../LICENSE-oneplus.
// Gaokun3 adaptation of 43924be userland/osk/erhai-osk.m. No event taps,
// keystrokes or device identities. Only IORegistry service state is used.
#include <sys/sysctl.h>
#import <Foundation/Foundation.h>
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
    char error[160];
} UaBackend;

static UaBackend gUa;
static ErhaiOskPolicy gPolicy;
static IONotificationPortRef port;
static io_iterator_t added, removed;
static io_service_t cover;
static io_object_t interest;
static bool openedByUs;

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

static void reconcile(void);
static void coverChanged(void *ref, io_service_t service, natural_t message, void *arg) {
    (void)ref; (void)service; (void)arg;
    if (message == kIOMessageServicePropertyChange || message == kIOMessageServiceIsTerminated)
        dispatch_async(dispatch_get_main_queue(), ^{ reconcile(); });
}

static void reconcile(void) {
    @autoreleasepool {
        io_iterator_t it = 0;
        if (IOServiceGetMatchingServices(kIOMainPortDefault, IOServiceMatching("IOHIDDevice"), &it)
            != KERN_SUCCESS) return;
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
        IOObjectRelease(it);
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
    }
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
        if (argc > 1 && !probe) return 2;
        // An installed agent is inert on all previous kernels and when opted out.
        if (!probe) {
            char args[4096] = {};
            size_t n = sizeof(args);
            if (sysctlbyname("kern.bootargs", args, &n, NULL, 0) ||
                n >= sizeof(args) || !gaokun_osk_boot(args)) return 0;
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
        CFRunLoopRun();
        return 0;
    }
}
