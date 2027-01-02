// SPDX-License-Identifier: LGPL-2.1-or-later
#include "gaokun_store.h"
#include <CommonCrypto/CommonCryptor.h>
#include <CommonCrypto/CommonHMAC.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {
constexpr const char *names[] = {"key", "1.gkt", "2.gkt", "3.gkt", "4.gkt", "5.gkt"};
static_assert(sizeof names / sizeof *names == GK_SLOTS + 1);
static_assert(GK_BYTES % kCCBlockSizeAES128 == 0);

// Independent AES-256 and HMAC-SHA256 keys. The protected header binds
// the fixed-length record to this UID and slot. Keys are software-only.
struct Record {
    uint8_t iv[16], ciphertext[GK_BYTES], tag[32];
};
template<size_t N> struct Secret {
    uint8_t bytes[N];
    ~Secret() { gk_erase(bytes, N); }
};

bool checked(int fd, mode_t mode, size_t size = 0) {
    struct stat st;
    if (fstat(fd, &st) || st.st_uid || st.st_gid || (st.st_mode & 07777) != mode)
        return false;
    if (!size) return S_ISDIR(st.st_mode);
    return S_ISREG(st.st_mode) && st.st_nlink == 1 && st.st_size == (off_t)size;
}

int directory(int parent, const char *name, bool create) {
    if (create && mkdirat(parent, name, 0700) && errno != EEXIST) return -1;
    int fd = openat(parent, name, O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC | O_RDONLY);
    if (fd >= 0 && !checked(fd, 0700)) {
        close(fd);
        return -1;
    }
    return fd;
}

enum class Read { Missing, Ok, Failed };

Read get(int dir, const char *name, void *out, size_t n) {
    int fd = openat(dir, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (fd < 0) return errno == ENOENT ? Read::Missing : Read::Failed;
    bool ok = checked(fd, 0600, n) && read(fd, out, n) == (ssize_t)n;
    close(fd);
    return ok ? Read::Ok : Read::Failed;
}

bool publish(int dir, const char *name, const void *data, size_t n) {
    char temp[40];
    snprintf(temp, sizeof temp, ".new-%08x%08x", arc4random(), arc4random());
    int fd = openat(dir, temp, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd < 0) return false;
    bool ok = write(fd, data, n) == (ssize_t)n && checked(fd, 0600, n) && !fsync(fd);
    if (close(fd)) ok = false;
    if (!ok || renameatx_np(dir, temp, dir, name, RENAME_EXCL)) {
        unlinkat(dir, temp, 0);
        return false;
    }
    return true;
}

void mac(const uint8_t *keys, const Record &r, uint8_t out[32]) {
    CCHmac(kCCHmacAlgSHA256, keys + 32, 32, &r, offsetof(Record, tag), out);
}

bool cryptRecord(CCOperation op, const uint8_t *key, const uint8_t *iv,
                 const uint8_t *in, uint8_t *out) {
    size_t written = 0;
    return CCCrypt(op, kCCAlgorithmAES, 0, key, 32, iv, in, GK_BYTES, out,
                   GK_BYTES, &written) == kCCSuccess && written == GK_BYTES;
}
} // namespace

GkStore::~GkStore() {
    gk_erase(keys, sizeof keys);
    if (dir >= 0) close(dir);
}

bool GkStore::start(uint32_t user, bool create) {
    if (dir >= 0 || geteuid() || !user) return false;
    char name[16];
    snprintf(name, sizeof name, "%u", user);
    int root = open("/private/var/ngpu/fingerprint",
                    O_RDONLY | O_CLOEXEC | O_DIRECTORY | O_NOFOLLOW_ANY);
    if (root < 0) return false;
    int templates = checked(root, 0700) ? directory(root, "templates", create) : -1;
    close(root);
    if (templates < 0) return false;
    dir = directory(templates, name, create);
    close(templates);
    if (dir < 0 || flock(dir, LOCK_EX | LOCK_NB)) return false;
    uid = user;
    Read result = get(dir, names[0], keys, sizeof keys);
    if (result != Read::Missing || !create) return result == Read::Ok;
    // Don't replace a missing key if any records are still present.
    for (unsigned i = 1; i <= GK_SLOTS; ++i) {
        struct stat st;
        if (!fstatat(dir, names[i], &st, AT_SYMLINK_NOFOLLOW) || errno != ENOENT)
            return false;
    }
    arc4random_buf(keys, sizeof keys);
    return publish(dir, names[0], keys, sizeof keys);
}

bool GkStore::load(GkTemplate slots[GK_SLOTS]) {
    Secret<GK_BYTES> plain;
    for (unsigned i = 1; i <= GK_SLOTS; ++i) {
        Record r;
        uint8_t tag[32];
        Read result = get(dir, names[i], &r, sizeof r);
        slots[i-1].count = 0;
        if (result == Read::Missing) continue;
        if (result != Read::Ok) return false;
        mac(keys, r, tag);
        if (timingsafe_bcmp(tag, r.tag, sizeof tag) ||
            !cryptRecord(kCCDecrypt, keys, r.iv, r.ciphertext, plain.bytes) ||
            !gk_unpack(&slots[i-1], uid, i, plain.bytes, sizeof plain.bytes))
            return false;
    }
    return true;
}

bool GkStore::add(unsigned slot, const GkTemplate &t) {
    Secret<GK_BYTES> plain;
    if (!gk_pack(&t, uid, slot, plain.bytes, sizeof plain.bytes)) return false;
    Record r;
    arc4random_buf(r.iv, sizeof r.iv);
    if (!cryptRecord(kCCEncrypt, keys, r.iv, plain.bytes, r.ciphertext)) return false;
    mac(keys, r, r.tag);
    return publish(dir, names[slot], &r, sizeof r);
}

bool GkStore::remove(unsigned slot) {
    return slot && slot <= GK_SLOTS && !unlinkat(dir, names[slot], 0);
}
