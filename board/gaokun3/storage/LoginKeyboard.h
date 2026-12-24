// SPDX-License-Identifier: BSD-2-Clause-Patent
// LoginWindow settings from onepluspad-2pro-macos 190aa67 image/seed_settings.py.
// Run after the Data mount, before loginwindow reads its machine preferences.
#pragma once
#include <CoreFoundation/CoreFoundation.h>
#include <copyfile.h>
#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include "../osk/OskPolicy.h"

static bool
gk_keyboard_requested(const char *args)
{
    return gaokun_osk_boot(args) && gaokun_osk_flag(args, "gaokun-osk-lock=") &&
        gaokun_osk_flag(args, "gaokun-osk-login=");
}

// Keep other login and accessibility settings. A malformed existing file or a
// different assistive controller is a reason to leave it alone.
static int
gk_keyboard_settings(CFMutableDictionaryRef plist, bool *changed)
{
    CFTypeRef existing = CFDictionaryGetValue(plist, CFSTR("accessibilitySettings"));
    if (existing && CFGetTypeID(existing) != CFDictionaryGetTypeID()) return EINVAL;
    CFTypeRef kind = existing ? CFDictionaryGetValue(existing, CFSTR("AssistiveControlType")) : NULL;
    const int keyboard = 2;
    int mode = 0;
    if (kind && (CFGetTypeID(kind) != CFNumberGetTypeID() ||
        !CFNumberGetValue(kind, kCFNumberIntType, &mode))) return EINVAL;
    if (mode && mode != keyboard) return EBUSY;
    if (mode == keyboard && CFDictionaryGetValue(existing, CFSTR("virtualKeyboardOnOff")) == kCFBooleanTrue)
        return 0;
    CFMutableDictionaryRef settings = existing ? CFDictionaryCreateMutableCopy(NULL, 0, existing) :
        CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    CFNumberRef value = CFNumberCreate(NULL, kCFNumberIntType, &keyboard);
    if (!settings || !value) {
        if (settings) CFRelease(settings);
        if (value) CFRelease(value);
        return ENOMEM;
    }
    CFDictionarySetValue(settings, CFSTR("virtualKeyboardOnOff"), kCFBooleanTrue);
    CFDictionarySetValue(settings, CFSTR("AssistiveControlType"), value);
    CFDictionarySetValue(plist, CFSTR("accessibilitySettings"), settings);
    CFRelease(value);
    CFRelease(settings);
    *changed = true;
    return 0;
}

static int
gk_keyboard_install(int dir, uid_t owner, bool *changed)
{
    static const char name[] = "com.apple.loginwindow.plist";
    char tmp[] = ".gk3-login.XXXXXXXX";
    int rc = 0, out = -1;
    struct stat old, now;
    CFMutableDictionaryRef plist = NULL;
    CFDataRef encoded = NULL;
    CFPropertyListFormat fmt = kCFPropertyListBinaryFormat_v1_0;
    bool edit = false;
    *changed = false;
    if (fstat(dir, &now) || !S_ISDIR(now.st_mode) || now.st_uid != owner ||
        (now.st_mode & S_IWOTH)) return EPERM;
    int fd = openat(dir, name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
    if (fd < 0) {
        if (errno != ENOENT) return errno;
        plist = CFDictionaryCreateMutable(NULL, 0, &kCFTypeDictionaryKeyCallBacks,
                                         &kCFTypeDictionaryValueCallBacks);
    } else {
        if (fstat(fd, &old) || !S_ISREG(old.st_mode) || old.st_nlink != 1 ||
            old.st_uid != owner || (old.st_mode & 0022) ||
            old.st_size < 1 || old.st_size > 1024 * 1024) { rc = EPERM; goto done; }
        CFMutableDataRef data = CFDataCreateMutable(NULL, old.st_size);
        if (!data) { rc = ENOMEM; goto done; }
        CFDataSetLength(data, old.st_size);
        if (read(fd, CFDataGetMutableBytePtr(data), old.st_size) == old.st_size)
            plist = (CFMutableDictionaryRef)CFPropertyListCreateWithData(NULL, data,
                kCFPropertyListMutableContainers, &fmt, NULL);
        CFRelease(data);
    }
    if (!plist || CFGetTypeID(plist) != CFDictionaryGetTypeID()) { rc = EINVAL; goto done; }
    rc = gk_keyboard_settings(plist, &edit);
    if (rc || !edit) goto done;
    encoded = CFPropertyListCreateData(NULL, plist, fmt, 0, NULL);
    if (!encoded) { rc = EINVAL; goto done; }
    snprintf(tmp, sizeof(tmp), ".gk3-login.%08x", arc4random());
    out = openat(dir, tmp, O_CREAT | O_EXCL | O_WRONLY | O_NOFOLLOW, 0600);
    if (out < 0) { rc = errno; goto done; }
    if (write(out, CFDataGetBytePtr(encoded), CFDataGetLength(encoded)) != CFDataGetLength(encoded))
        { rc = EIO; goto done; }
    if ((fd < 0 ? fchmod(out, 0644) : fcopyfile(fd, out, NULL, COPYFILE_METADATA)) ||
        fsync(out)) { rc = errno; goto done; }
    if (fd >= 0 && (fstatat(dir, name, &now, AT_SYMLINK_NOFOLLOW) ||
        now.st_dev != old.st_dev || now.st_ino != old.st_ino || now.st_size != old.st_size ||
        now.st_ctimespec.tv_sec != old.st_ctimespec.tv_sec ||
        now.st_ctimespec.tv_nsec != old.st_ctimespec.tv_nsec)) { rc = EAGAIN; goto done; }
    if (renameatx_np(dir, tmp, dir, name, fd < 0 ? RENAME_EXCL : 0)) { rc = errno; goto done; }
    *changed = true;
done:
    if (out >= 0) {
        if (!*changed) unlinkat(dir, tmp, 0);
        close(out);
    }
    if (fd >= 0) close(fd);
    if (plist) CFRelease(plist);
    if (encoded) CFRelease(encoded);
    return rc;
}
