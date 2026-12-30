// SPDX-License-Identifier: BSD-2-Clause-Patent
// macOS AIR cache selection. Only the automatic, per-user writer uses this.
#pragma once
#import <Foundation/Foundation.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <unistd.h>

static bool gk_air_owned_directory(NSString *path, bool create) {
    const char *p = path.fileSystemRepresentation;
    if (!p || p[0] != '/') return false;
    // A sandbox can grant mkdir in a particular subtree while denying
    // access(parent, W_OK). Never chmod or follow a pre-existing leaf link.
    struct stat st{};
    if (lstat(p, &st) != 0) {
        if (!create) return false;
        (void)mkdir(p, 0700);
        if (lstat(p, &st) != 0) return false;
    }
    return S_ISDIR(st.st_mode) && st.st_uid == geteuid() && !(st.st_mode & 0022);
}

static bool gk_air_probe(NSString *root, bool metal) {
    // Match air_cache.cpp's ordinary two-level shards or flat Metal layout.
    NSString *dir = root;
    if (!metal) {
        for (int i = 0; i < 2; ++i) {
            dir = [dir stringByAppendingPathComponent:@"00"];
            if (!gk_air_owned_directory(dir, true)) return false;
        }
    }
    const unsigned long long nonce = ((unsigned long long)arc4random() << 32) | arc4random();
    NSString *name = metal ? [NSString stringWithFormat:@"functions%llu.data", nonce]
                           : [NSString stringWithFormat:@"%064llx.nmir3", nonce];
    NSString *final = [dir stringByAppendingPathComponent:name];
    NSString *tmp = metal ? [final stringByAppendingString:@".tmp"]
                          : [dir stringByAppendingPathComponent:
                                 [NSString stringWithFormat:@".%016llx.%d.0.tmp", nonce, getpid()]];
    const char *src = tmp.fileSystemRepresentation;
    const char *dst = final.fileSystemRepresentation;
    if (!src || !dst) return false;
    int fd = open(src, O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = write(fd, "x", 1) == 1 && fsync(fd) == 0;
    if (close(fd) != 0 || !ok || renamex_np(src, dst, RENAME_EXCL) != 0) {
        unlink(src);
        return false;
    }
    fd = open(dst, O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
    char byte = 0;
    ok = fd >= 0 && read(fd, &byte, 1) == 1 && byte == 'x';
    if (fd >= 0) close(fd);
    return unlink(dst) == 0 && ok;
}

static NSString *gk_air_pick(NSArray<NSString *> *persistent, NSArray<NSString *> *temporary,
                             NSString *bundle, NSString *sub, BOOL *metalNaming) {
    *metalNaming = NO;
    const bool validBundle = bundle.length && ![bundle isEqualToString:@"."] &&
        ![bundle isEqualToString:@".."] && ![bundle containsString:@"/"];
    for (NSArray<NSString *> *roots in @[persistent, temporary]) {
        for (NSString *candidate in roots) {
            // Strip trailing separators without resolving links or '..'.
            NSString *root = candidate;
            while (root.length > 1 && [root hasSuffix:@"/"])
                root = [root substringToIndex:root.length - 1];
            if (![root isAbsolutePath] || [root.pathComponents containsObject:@".."] ||
                !gk_air_owned_directory(root, false)) continue;
            NSString *plain = [root stringByAppendingPathComponent:sub];
            if (gk_air_owned_directory(plain, true) && gk_air_probe(plain, false)) return plain;
            if (roots == temporary) continue;
            for (NSString *base in (validBundle ?
                     @[[root stringByAppendingPathComponent:bundle], root] : @[root])) {
                if (base != root && !gk_air_owned_directory(base, true)) continue;
                NSString *metal = [base stringByAppendingPathComponent:@"com.apple.metal"];
                if (!gk_air_owned_directory(metal, true)) continue;
                NSString *dir = [metal stringByAppendingPathComponent:sub];
                if (gk_air_owned_directory(dir, true) && gk_air_probe(dir, true)) {
                    *metalNaming = YES;
                    return dir;
                }
            }
        }
    }
    return nil;
}

static NSString *gk_air_cache_dir(NSString *sub, BOOL *metalNaming) {
    NSMutableOrderedSet<NSString *> *roots = [NSMutableOrderedSet orderedSet];
    char buf[1024];
    const size_t n = confstr(_CS_DARWIN_USER_CACHE_DIR, buf, sizeof(buf));
    if (n > 1 && n <= sizeof(buf)) {
        NSString *dir = [[NSFileManager defaultManager] stringWithFileSystemRepresentation:buf length:n-1];
        if (dir.length) [roots addObject:dir];
    }
    [roots addObjectsFromArray:NSSearchPathForDirectoriesInDomains(NSCachesDirectory, NSUserDomainMask, YES)];
    NSMutableOrderedSet<NSString *> *temps = [NSMutableOrderedSet orderedSet];
    NSString *tmp = NSTemporaryDirectory();
    if (tmp.length) [temps addObject:tmp];
    const char *env = getenv("TMPDIR");
    NSString *alternate = env ? [NSString stringWithUTF8String:env] : nil;
    if (alternate.length) [temps addObject:alternate];
    return gk_air_pick(roots.array, temps.array, [NSBundle mainBundle].bundleIdentifier, sub, metalNaming);
}
