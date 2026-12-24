// SPDX-License-Identifier: MIT
// UniXNU 46e73313 scripts/macos-boot-shims/apfs_boot_util.c, adapted to the
// Gaokun3 shared container. XNU supplies these mounts before launching PID 1.
// There is no Apple internal storage controller (iSC) or xART on this board.
#include <stdio.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include "LoginKeyboard.h"

int
main(int argc, char **argv)
{
    if (argc < 2 || (strcmp(argv[1], "1") && strcmp(argv[1], "2"))) {
        fprintf(stderr, "GK3Mount unexpected phase\n");
        return 64;
    }
    // XNU checks the Data device before the firmlinks. Its statfs64 may
    // report "/" as f_mntonname under P_VFS_IOPOLICY_STATFS_NO_DATA_VOLUME.
    struct statfs data;
    if (statfs("/System/Volumes/Data", &data) != 0 ||
        strcmp(data.f_fstypename, "apfs") || (data.f_flags & (MNT_RDONLY | MNT_ROOTFS))) {
        fprintf(stderr, "GK3Mount phase=%s missing writable APFS Data\n", argv[1]);
        return 1;
    }
    static const char *const dirs[] = {
        "/private", "/System/Volumes/VM", "/System/Volumes/Hardware",
        "/System/Volumes/Preboot/Cryptexes/OS/System",
    };
    for (size_t i = 0; i < sizeof(dirs) / sizeof(dirs[0]); ++i) {
        struct stat st;
        if (stat(dirs[i], &st) != 0 || !S_ISDIR(st.st_mode)) {
            fprintf(stderr, "GK3Mount phase=%s missing %s\n", argv[1], dirs[i]);
            return 1;
        }
    }
    fprintf(stderr, "GK3Mount phase=%s data=rw vm=1 hw=1 os=1\n", argv[1]);
    // Optional pre-login configuration must never fail a required mount.
    char args[4096] = {};
    size_t size = sizeof(args);
    if (!strcmp(argv[1], "2") && !sysctlbyname("kern.bootargs", args, &size, NULL, 0) &&
        size < sizeof(args) && gk_keyboard_requested(args)) {
        bool changed = false;
        int dir = open("/System/Volumes/Data/Library/Preferences",
                       O_RDONLY | O_DIRECTORY | O_NOFOLLOW_ANY | O_CLOEXEC);
        int rc = dir < 0 ? errno : gk_keyboard_install(dir, 0, &changed);
        if (dir >= 0) close(dir);
        fprintf(stderr, "GK3LoginPrefs rc=%d changed=%d\n", rc, changed);
    }
    return 0;
}
